//===- LiftWasm.cpp - WebAssembly stack-to-SSA MLIR lifter ----------------===//

#include "kraftwerk/Target/Wasm/LiftWasm.h"
#include "kraftwerk/Dialect/VM/VMDialect.h"
#include "kraftwerk/Dialect/Wasm/WasmDialect.h"
#include "kraftwerk/Dialect/Wasm/WasmOps.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/Math/IR/Math.h"
#include "mlir/Dialect/Vector/IR/VectorOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Transforms/Passes.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/FormatVariadic.h"

#include <cctype>
#include <cstring>

using namespace mlir;
using namespace kraftwerk::wasm;
using namespace kraftwerk::wasmir;

void kraftwerk::wasm::registerWasmDialects(MLIRContext &ctx) {
  ctx.getOrLoadDialect<WasmDialect>();
  ctx.getOrLoadDialect<kraftwerk::vm::VMDialect>();
  ctx.getOrLoadDialect<func::FuncDialect>();
  ctx.getOrLoadDialect<arith::ArithDialect>();
  ctx.getOrLoadDialect<math::MathDialect>();
  ctx.getOrLoadDialect<vector::VectorDialect>();
  ctx.getOrLoadDialect<cf::ControlFlowDialect>();
  ctx.getOrLoadDialect<LLVM::LLVMDialect>();
}

std::string kraftwerk::wasm::sanitizeWasmSymbol(llvm::StringRef name,
                                                uint32_t funcIdx) {
  if (name.empty())
    return "func_" + std::to_string(funcIdx);
  std::string out;
  out.reserve(name.size() + 4);
  if (std::isdigit(static_cast<unsigned char>(name[0])))
    out += "f_";
  for (char c : name) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_')
      out += c;
    else
      out += '_';
  }
  return out;
}

namespace {

Type toMLIRType(OpBuilder &b, ValType vt) {
  switch (vt) {
  case ValType::I32:
    return b.getI32Type();
  case ValType::I64:
    return b.getI64Type();
  case ValType::F32:
    return b.getF32Type();
  case ValType::F64:
    return b.getF64Type();
  case ValType::V128:
    return VectorType::get({16}, b.getI8Type());
  case ValType::FuncRef:
  case ValType::NoFunc:
    return FuncRefType::get(b.getContext());
  case ValType::ExternRef:
  case ValType::NoExtern:
  case ValType::AnyRef:
  case ValType::EqRef:
  case ValType::I31Ref:
  case ValType::StructRef:
  case ValType::ArrayRef:
  case ValType::ExnRef:
  case ValType::NoExn:
    return ExternRefType::get(b.getContext());
  case ValType::Empty:
    return Type();
  }
  return Type();
}

Value zeroValue(OpBuilder &b, Location loc, Type ty) {
  if (auto it = dyn_cast<IntegerType>(ty))
    return arith::ConstantOp::create(b, loc, b.getIntegerAttr(it, 0));
  if (auto ft = dyn_cast<FloatType>(ty))
    return arith::ConstantOp::create(b, loc, b.getFloatAttr(ft, 0.0));
  if (auto vt = dyn_cast<VectorType>(ty))
    return arith::ConstantOp::create(b, loc, b.getZeroAttr(vt));
  return RefNullOp::create(b, loc, ty);
}

Value maskShiftCount(OpBuilder &b, Location loc, Value amt, Type ty) {
  unsigned bits = cast<IntegerType>(ty).getWidth();
  Value mask = arith::ConstantOp::create(b, loc, b.getIntegerAttr(ty, bits - 1));
  return arith::AndIOp::create(b, loc, amt, mask);
}

enum class FrameKind { Func, Block, Loop, If };

struct ControlFrame {
  FrameKind kind = FrameKind::Block;
  SmallVector<Type> paramTypes;
  SmallVector<Type> resultTypes;
  size_t stackHeight = 0;
  Block *branchBlock = nullptr; // Loop: header; Block/If/Func: exit
  Block *exitBlock = nullptr;   // Continuation after `end`
  Block *elseBlock = nullptr;   // If only
  bool hasElse = false;
  bool unreachable = false;     // Current branch is unreachable (polymorphic stack)
  bool branchReachable = false; // At least one live edge targets exitBlock
  SmallVector<Value> savedLocals; // Entry locals for If's Else arm
  Value savedMem;                 // Entry mem for If's Else arm
  SmallVector<Value> savedParams; // Block params for If's Else arm
};

struct FuncLifter {
  const Module &mod;
  uint32_t funcIdx;
  const FuncBody &fn;
  const FuncType &ft;
  OpBuilder &b;
  func::FuncOp funcOp;
  Type memTy;

  SmallVector<Type> localTypes;
  SmallVector<Value> locals;
  Value curMem;
  SmallVector<Value> stack;
  std::vector<ControlFrame> frames;

  FuncLifter(const Module &m, uint32_t fidx, const FuncBody &body,
             const FuncType &type, OpBuilder &builder, func::FuncOp fop)
      : mod(m), funcIdx(fidx), fn(body), ft(type), b(builder), funcOp(fop),
        memTy(MemType::get(builder.getContext())) {}

  Location locOf(const Insn &ins) {
    return NameLoc::get(b.getStringAttr(llvm::formatv("0x{0:x-}", ins.offset).str()));
  }

  /// Appends (all locals, !wasm.mem, extraTypes...) as arguments of `blk`.
  void populateStateBlockArgs(Block *blk, ArrayRef<Type> extraTypes, Location loc) {
    for (Type lt : localTypes)
      blk->addArgument(lt, loc);
    blk->addArgument(memTy, loc);
    for (Type et : extraTypes)
      blk->addArgument(et, loc);
  }

  /// Packs (current locals, curMem, extraVals...) to branch to a state block.
  SmallVector<Value> packStateArgs(ArrayRef<Value> extraVals) {
    SmallVector<Value> out;
    out.reserve(locals.size() + 1 + extraVals.size());
    out.append(locals.begin(), locals.end());
    out.push_back(curMem);
    out.append(extraVals.begin(), extraVals.end());
    return out;
  }

  /// Unpacks (locals, curMem, extraVals...) from a state block's arguments.
  SmallVector<Value> unpackStateArgs(Block *blk) {
    size_t nLoc = localTypes.size();
    locals.clear();
    for (size_t i = 0; i < nLoc; ++i)
      locals.push_back(blk->getArgument(i));
    curMem = blk->getArgument(nLoc);
    SmallVector<Value> extra;
    for (size_t i = nLoc + 1; i < blk->getNumArguments(); ++i)
      extra.push_back(blk->getArgument(i));
    return extra;
  }

  Value popVal(Type expected, Location loc) {
    size_t floor = frames.empty() ? 0 : frames.back().stackHeight;
    if (!stack.empty() && stack.size() > floor) {
      Value v = stack.back();
      stack.pop_back();
      return v;
    }
    return zeroValue(b, loc, expected ? expected : b.getI32Type());
  }

  Value popAny(Location loc) { return popVal(b.getI32Type(), loc); }

  void pushVal(Value v) { stack.push_back(v); }

  SmallVector<Value> popN(ArrayRef<Type> types, Location loc) {
    SmallVector<Value> vals(types.size());
    for (int i = static_cast<int>(types.size()) - 1; i >= 0; --i)
      vals[i] = popVal(types[i], loc);
    return vals;
  }

  SmallVector<Value> peekN(ArrayRef<Type> types, Location loc) {
    SmallVector<Value> vals(types.size());
    size_t n = types.size();
    size_t base = frames.back().stackHeight;
    size_t avail = stack.size() > base ? stack.size() - base : 0;
    for (size_t i = 0; i < n; ++i) {
      if (i < avail)
        vals[i] = stack[stack.size() - n + i];
      else
        vals[i] = zeroValue(b, loc, types[i]);
    }
    return vals;
  }

  void decodeBlockType(int64_t bt, SmallVector<Type> &params,
                       SmallVector<Type> &results) {
    if (bt == -64)
      return;
    if (bt < 0) {
      results.push_back(toMLIRType(b, static_cast<ValType>(bt & 0x7F)));
      return;
    }
    uint32_t tidx = static_cast<uint32_t>(bt);
    if (tidx < mod.types.size()) {
      for (ValType p : mod.types[tidx].params)
        params.push_back(toMLIRType(b, p));
      for (ValType r : mod.types[tidx].results)
        results.push_back(toMLIRType(b, r));
    }
  }

  ControlFrame &targetFrame(uint32_t depth) {
    if (depth >= frames.size())
      return frames.front();
    return frames[frames.size() - 1 - depth];
  }

  ArrayRef<Type> branchArity(const ControlFrame &f) {
    return f.kind == FrameKind::Loop ? ArrayRef<Type>(f.paramTypes)
                                     : ArrayRef<Type>(f.resultTypes);
  }

  Value castVec(Value v, VectorType target, Location loc) {
    if (v.getType() == target)
      return v;
    return vector::BitCastOp::create(b, loc, target, v);
  }

  const FuncType *tagFuncType(uint32_t tagIdx) const {
    uint32_t tidx = UINT32_MAX;
    if (tagIdx < mod.importedTagCount)
      tidx = mod.imports[mod.importTagIndices[tagIdx]].typeIdx;
    else if (tagIdx - mod.importedTagCount < mod.tags.size())
      tidx = mod.tags[tagIdx - mod.importedTagCount].typeIdx;
    return tidx < mod.types.size() ? &mod.types[tidx] : nullptr;
  }

  /// Lifts all 0xFE Threads / Atomic instructions.
  bool liftAtomic(const Insn &ins, Location loc) {
    uint8_t sub = static_cast<uint8_t>(ins.opcode & 0xFFu);
    if (sub == 0x03) { // atomic.fence
      curMem = AtomicFenceOp::create(b, loc, memTy, curMem);
      return true;
    }
    if (sub == 0x00) { // memory.atomic.notify
      Value count = popVal(b.getI32Type(), loc);
      Value addr = popVal(b.getI32Type(), loc);
      auto op = AtomicNotifyOp::create(b, loc, b.getI32Type(), memTy, curMem,
                                       addr, count,
                                       b.getI32IntegerAttr(ins.memIdx()),
                                       b.getI64IntegerAttr(ins.imm));
      curMem = op.getNewMem();
      pushVal(op.getWoken());
      return true;
    }
    if (sub == 0x01 || sub == 0x02) { // memory.atomic.wait32 / wait64
      Value timeout = popVal(b.getI64Type(), loc);
      Type expTy = sub == 0x01 ? b.getI32Type() : b.getI64Type();
      Value expected = popVal(expTy, loc);
      Value addr = popVal(b.getI32Type(), loc);
      auto op = AtomicWaitOp::create(b, loc, b.getI32Type(), memTy, curMem,
                                     addr, expected, timeout,
                                     b.getI32IntegerAttr(ins.memIdx()),
                                     b.getI64IntegerAttr(ins.imm));
      curMem = op.getNewMem();
      pushVal(op.getStatus());
      return true;
    }
    if (sub >= 0x10 && sub <= 0x16) { // atomic.load*
      static const bool kIs64[7] = {false, true, false, false, true, true, true};
      static const int32_t kWidth[7] = {32, 64, 8, 16, 8, 16, 32};
      unsigned idx = sub - 0x10;
      Type resTy = kIs64[idx] ? b.getI64Type() : b.getI32Type();
      Value addr = popVal(b.getI32Type(), loc);
      auto op = AtomicLoadOp::create(b, loc, resTy, memTy, curMem, addr,
                                     b.getI32IntegerAttr(ins.memIdx()),
                                     b.getI64IntegerAttr(ins.imm),
                                     b.getI32IntegerAttr(kWidth[idx]));
      curMem = op.getNewMem();
      pushVal(op.getResult());
      return true;
    }
    if (sub >= 0x17 && sub <= 0x1D) { // atomic.store*
      static const bool kIs64[7] = {false, true, false, false, true, true, true};
      static const int32_t kWidth[7] = {32, 64, 8, 16, 8, 16, 32};
      unsigned idx = sub - 0x17;
      Type valTy = kIs64[idx] ? b.getI64Type() : b.getI32Type();
      Value val = popVal(valTy, loc);
      Value addr = popVal(b.getI32Type(), loc);
      curMem = AtomicStoreOp::create(b, loc, memTy, curMem, addr, val,
                                     b.getI32IntegerAttr(ins.memIdx()),
                                     b.getI64IntegerAttr(ins.imm),
                                     b.getI32IntegerAttr(kWidth[idx]));
      return true;
    }
    if (sub >= 0x1E && sub <= 0x4E) {
      static const bool kIs64[7] = {false, true, false, false, true, true, true};
      static const int32_t kWidth[7] = {32, 64, 8, 16, 8, 16, 32};
      static const char *kOps[6] = {"add", "sub", "and", "or", "xor", "xchg"};
      unsigned group = (sub - 0x1E) / 7;
      unsigned lane = (sub - 0x1E) % 7;
      Type valTy = kIs64[lane] ? b.getI64Type() : b.getI32Type();
      if (group < 6) {
        Value val = popVal(valTy, loc);
        Value addr = popVal(b.getI32Type(), loc);
        auto op = AtomicRmwOp::create(b, loc, valTy, memTy, curMem, addr, val,
                                      b.getI32IntegerAttr(ins.memIdx()),
                                      b.getI64IntegerAttr(ins.imm),
                                      b.getI32IntegerAttr(kWidth[lane]),
                                      b.getStringAttr(kOps[group]));
        curMem = op.getNewMem();
        pushVal(op.getOldVal());
        return true;
      }
      // group == 6: cmpxchg
      Value repl = popVal(valTy, loc);
      Value expected = popVal(valTy, loc);
      Value addr = popVal(b.getI32Type(), loc);
      auto op = AtomicCmpxchgOp::create(b, loc, valTy, memTy, curMem, addr,
                                        expected, repl,
                                        b.getI32IntegerAttr(ins.memIdx()),
                                        b.getI64IntegerAttr(ins.imm),
                                        b.getI32IntegerAttr(kWidth[lane]));
      curMem = op.getNewMem();
      pushVal(op.getOldVal());
      return true;
    }
    return false;
  }

  /// Lifts all 0xFD Fixed-Width SIMD (0xFD00..0xFDFF) and Relaxed SIMD
  /// (0x1FD00..0x1FD13) instructions into MLIR vector/arith/math/wasm ops.
  bool liftSimd(const Insn &ins, Location loc) {
    auto vb = VectorType::get({16}, b.getI8Type());
    auto v16i8 = vb;
    auto v8i16 = VectorType::get({8}, b.getI16Type());
    auto v4i32 = VectorType::get({4}, b.getI32Type());
    auto v2i64 = VectorType::get({2}, b.getI64Type());
    auto v4f32 = VectorType::get({4}, b.getF32Type());
    auto v2f64 = VectorType::get({2}, b.getF64Type());

    auto popV = [&](VectorType ty) -> Value { return castVec(popVal(vb, loc), ty, loc); };
    auto pushV = [&](Value v) { pushVal(castVec(v, vb, loc)); };

    auto emitIntCmp = [&](VectorType ty, arith::CmpIPredicate pred) {
      Value r = popV(ty), l = popV(ty);
      Value c = arith::CmpIOp::create(b, loc, pred, l, r);
      pushV(arith::ExtSIOp::create(b, loc, ty, c));
    };
    auto emitFltCmp = [&](VectorType fty, VectorType ity, arith::CmpFPredicate pred) {
      Value r = popV(fty), l = popV(fty);
      Value c = arith::CmpFOp::create(b, loc, pred, l, r);
      pushV(arith::ExtSIOp::create(b, loc, ity, c));
    };
    auto emitAllTrue = [&](VectorType ty, int64_t n) {
      Value v = popV(ty);
      Value z = arith::ConstantOp::create(b, loc, b.getZeroAttr(ty));
      Value nz = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::ne, v, z);
      Value acc = vector::ExtractOp::create(b, loc, nz, ArrayRef<int64_t>{0});
      for (int64_t i = 1; i < n; ++i)
        acc = arith::AndIOp::create(b, loc, acc,
                                    vector::ExtractOp::create(b, loc, nz, ArrayRef<int64_t>{i}));
      pushVal(arith::ExtUIOp::create(b, loc, b.getI32Type(), acc));
    };
    auto emitBitmask = [&](VectorType ty, int64_t n) {
      Value v = popV(ty);
      Value z = arith::ConstantOp::create(b, loc, b.getZeroAttr(ty));
      Value neg = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::slt, v, z);
      Value res = arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(0));
      for (int64_t i = 0; i < n; ++i) {
        Value bit = arith::ExtUIOp::create(
            b, loc, b.getI32Type(),
            vector::ExtractOp::create(b, loc, neg, ArrayRef<int64_t>{i}));
        if (i > 0)
          bit = arith::ShLIOp::create(
              b, loc, bit, arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(i)));
        res = arith::OrIOp::create(b, loc, res, bit);
      }
      pushVal(res);
    };
    auto emitShift = [&](VectorType ty, unsigned elemBits, int kind) {
      // kind: 0 = shl, 1 = shr_s, 2 = shr_u
      Value cnt32 = popVal(b.getI32Type(), loc);
      Value masked = arith::AndIOp::create(
          b, loc, cnt32,
          arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(elemBits - 1)));
      Type elemTy = ty.getElementType();
      Value s = elemBits < 32 ? Value(arith::TruncIOp::create(b, loc, elemTy, masked))
                : elemBits > 32 ? Value(arith::ExtUIOp::create(b, loc, elemTy, masked))
                                : masked;
      Value sv = vector::BroadcastOp::create(b, loc, ty, s);
      Value v = popV(ty);
      Value r = kind == 0   ? Value(arith::ShLIOp::create(b, loc, v, sv))
                : kind == 1 ? Value(arith::ShRSIOp::create(b, loc, v, sv))
                            : Value(arith::ShRUIOp::create(b, loc, v, sv));
      pushV(r);
    };
    auto emitSatBin = [&](VectorType ty, bool isSub, bool isSigned) {
      int64_t n = ty.getNumElements();
      unsigned bits = cast<IntegerType>(ty.getElementType()).getWidth();
      auto wideTy = VectorType::get({n}, b.getI32Type());
      Value r = popV(ty), l = popV(ty);
      Value lw = isSigned ? Value(arith::ExtSIOp::create(b, loc, wideTy, l))
                          : Value(arith::ExtUIOp::create(b, loc, wideTy, l));
      Value rw = isSigned ? Value(arith::ExtSIOp::create(b, loc, wideTy, r))
                          : Value(arith::ExtUIOp::create(b, loc, wideTy, r));
      Value sum = isSub ? Value(arith::SubIOp::create(b, loc, lw, rw))
                        : Value(arith::AddIOp::create(b, loc, lw, rw));
      int32_t lo = isSigned ? -(1 << (bits - 1)) : 0;
      int32_t hi = isSigned ? ((1 << (bits - 1)) - 1) : ((1 << bits) - 1);
      Value vLo = vector::BroadcastOp::create(
          b, loc, wideTy, arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(lo)));
      Value vHi = vector::BroadcastOp::create(
          b, loc, wideTy, arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(hi)));
      Value clamped = arith::MinSIOp::create(b, loc, arith::MaxSIOp::create(b, loc, sum, vLo), vHi);
      pushV(arith::TruncIOp::create(b, loc, ty, clamped));
    };
    auto emitNarrow = [&](VectorType srcTy, VectorType dstTy, bool isSigned) {
      int64_t n = srcTy.getNumElements();
      unsigned dstBits = cast<IntegerType>(dstTy.getElementType()).getWidth();
      int64_t lo = isSigned ? -(1ll << (dstBits - 1)) : 0;
      int64_t hi = isSigned ? ((1ll << (dstBits - 1)) - 1) : ((1ll << dstBits) - 1);
      Type sElem = srcTy.getElementType();
      Value vLo = vector::BroadcastOp::create(
          b, loc, srcTy, arith::ConstantOp::create(b, loc, b.getIntegerAttr(sElem, lo)));
      Value vHi = vector::BroadcastOp::create(
          b, loc, srcTy, arith::ConstantOp::create(b, loc, b.getIntegerAttr(sElem, hi)));
      auto halfDstTy = VectorType::get({n}, dstTy.getElementType());
      auto clampTrunc = [&](Value v) {
        Value cl = arith::MinSIOp::create(b, loc, arith::MaxSIOp::create(b, loc, v, vLo), vHi);
        return arith::TruncIOp::create(b, loc, halfDstTy, cl);
      };
      Value b2 = clampTrunc(popV(srcTy));
      Value a2 = clampTrunc(popV(srcTy));
      SmallVector<int64_t> mask;
      for (int64_t i = 0; i < 2 * n; ++i) mask.push_back(i);
      pushV(vector::ShuffleOp::create(b, loc, a2, b2, mask));
    };
    auto emitExtendHalf = [&](VectorType srcTy, VectorType dstTy, bool high, bool isSigned) {
      int64_t half = srcTy.getNumElements() / 2;
      Value v = popV(srcTy);
      SmallVector<int64_t> mask;
      for (int64_t i = 0; i < half; ++i) mask.push_back(high ? half + i : i);
      Value sub = vector::ShuffleOp::create(b, loc, v, v, mask);
      pushV(isSigned ? Value(arith::ExtSIOp::create(b, loc, dstTy, sub))
                     : Value(arith::ExtUIOp::create(b, loc, dstTy, sub)));
    };
    auto emitExtMul = [&](VectorType srcTy, VectorType dstTy, bool high, bool isSigned) {
      int64_t half = srcTy.getNumElements() / 2;
      Value r = popV(srcTy), l = popV(srcTy);
      SmallVector<int64_t> mask;
      for (int64_t i = 0; i < half; ++i) mask.push_back(high ? half + i : i);
      Value ls = vector::ShuffleOp::create(b, loc, l, l, mask);
      Value rs = vector::ShuffleOp::create(b, loc, r, r, mask);
      Value lw = isSigned ? Value(arith::ExtSIOp::create(b, loc, dstTy, ls))
                          : Value(arith::ExtUIOp::create(b, loc, dstTy, ls));
      Value rw = isSigned ? Value(arith::ExtSIOp::create(b, loc, dstTy, rs))
                          : Value(arith::ExtUIOp::create(b, loc, dstTy, rs));
      pushV(arith::MulIOp::create(b, loc, lw, rw));
    };
    auto emitExtAddPairwise = [&](VectorType srcTy, VectorType dstTy, bool isSigned) {
      int64_t pairs = dstTy.getNumElements();
      Value v = popV(srcTy);
      SmallVector<int64_t> evenMask, oddMask;
      for (int64_t i = 0; i < pairs; ++i) {
        evenMask.push_back(2 * i);
        oddMask.push_back(2 * i + 1);
      }
      Value ev = vector::ShuffleOp::create(b, loc, v, v, evenMask);
      Value od = vector::ShuffleOp::create(b, loc, v, v, oddMask);
      Value ew = isSigned ? Value(arith::ExtSIOp::create(b, loc, dstTy, ev))
                          : Value(arith::ExtUIOp::create(b, loc, dstTy, ev));
      Value ow = isSigned ? Value(arith::ExtSIOp::create(b, loc, dstTy, od))
                          : Value(arith::ExtUIOp::create(b, loc, dstTy, od));
      pushV(arith::AddIOp::create(b, loc, ew, ow));
    };
    auto emitAvgrU = [&](VectorType ty) {
      int64_t n = ty.getNumElements();
      auto wideTy = VectorType::get({n}, b.getI32Type());
      Value r = arith::ExtUIOp::create(b, loc, wideTy, popV(ty));
      Value l = arith::ExtUIOp::create(b, loc, wideTy, popV(ty));
      Value one = vector::BroadcastOp::create(
          b, loc, wideTy, arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(1)));
      Value sum = arith::AddIOp::create(b, loc, arith::AddIOp::create(b, loc, l, r), one);
      Value avg = arith::ShRUIOp::create(b, loc, sum, one);
      pushV(arith::TruncIOp::create(b, loc, ty, avg));
    };
    auto emitSwizzle = [&]() {
      Value idx = popV(v16i8);
      Value src = popV(v16i8);
      Value res = arith::ConstantOp::create(b, loc, b.getZeroAttr(v16i8));
      Value c16 = arith::ConstantOp::create(b, loc, b.getI8IntegerAttr(16));
      Value z8 = arith::ConstantOp::create(b, loc, b.getI8IntegerAttr(0));
      for (int64_t i = 0; i < 16; ++i) {
        Value ix = vector::ExtractOp::create(b, loc, idx, ArrayRef<int64_t>{i});
        Value inB = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::ult, ix, c16);
        Value safeIx = arith::SelectOp::create(b, loc, inB, ix, z8);
        Value safeIdx = arith::IndexCastUIOp::create(b, loc, b.getIndexType(), safeIx);
        Value elem = vector::ExtractOp::create(b, loc, src, OpFoldResult(safeIdx));
        Value outElem = arith::SelectOp::create(b, loc, inB, elem, z8);
        res = vector::InsertOp::create(b, loc, outElem, res, ArrayRef<int64_t>{i});
      }
      pushV(res);
    };
    auto emitQ15MulrSatS = [&]() {
      auto v8i32 = VectorType::get({8}, b.getI32Type());
      Value r = arith::ExtSIOp::create(b, loc, v8i32, popV(v8i16));
      Value l = arith::ExtSIOp::create(b, loc, v8i32, popV(v8i16));
      Value prod = arith::MulIOp::create(b, loc, l, r);
      Value bias = vector::BroadcastOp::create(
          b, loc, v8i32, arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(0x4000)));
      Value sh = vector::BroadcastOp::create(
          b, loc, v8i32, arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(15)));
      Value res = arith::ShRSIOp::create(b, loc, arith::AddIOp::create(b, loc, prod, bias), sh);
      Value lo = vector::BroadcastOp::create(
          b, loc, v8i32, arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(-32768)));
      Value hi = vector::BroadcastOp::create(
          b, loc, v8i32, arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(32767)));
      res = arith::MinSIOp::create(b, loc, arith::MaxSIOp::create(b, loc, res, lo), hi);
      pushV(arith::TruncIOp::create(b, loc, v8i16, res));
    };
    auto emitTruncSatF32x4 = [&](bool isSigned) {
      Value v = popV(v4f32);
      Value res = arith::ConstantOp::create(b, loc, b.getZeroAttr(v4i32));
      for (int64_t i = 0; i < 4; ++i) {
        Value f = vector::ExtractOp::create(b, loc, v, ArrayRef<int64_t>{i});
        Value cv = TruncOp::create(b, loc, b.getI32Type(), f,
                                   b.getBoolAttr(isSigned), b.getBoolAttr(true));
        res = vector::InsertOp::create(b, loc, cv, res, ArrayRef<int64_t>{i});
      }
      pushV(res);
    };
    auto emitTruncSatF64x2Zero = [&](bool isSigned) {
      Value v = popV(v2f64);
      Value res = arith::ConstantOp::create(b, loc, b.getZeroAttr(v4i32));
      for (int64_t i = 0; i < 2; ++i) {
        Value f = vector::ExtractOp::create(b, loc, v, ArrayRef<int64_t>{i});
        Value cv = TruncOp::create(b, loc, b.getI32Type(), f,
                                   b.getBoolAttr(isSigned), b.getBoolAttr(true));
        res = vector::InsertOp::create(b, loc, cv, res, ArrayRef<int64_t>{i});
      }
      pushV(res);
    };
    auto emitBitselect = [&]() {
      Value c = popV(vb), v2 = popV(vb), v1 = popV(vb);
      Value ones = arith::ConstantOp::create(
          b, loc, DenseElementsAttr::get(vb, static_cast<int8_t>(-1)));
      Value notC = arith::XOrIOp::create(b, loc, c, ones);
      pushV(arith::OrIOp::create(b, loc, arith::AndIOp::create(b, loc, v1, c),
                                 arith::AndIOp::create(b, loc, v2, notC)));
    };

    // Relaxed SIMD (0x1FD00..0x1FD13)
    if ((ins.opcode & 0xFFFF00u) == op::PrefixFDRelaxed) {
      uint8_t rsub = static_cast<uint8_t>(ins.opcode & 0xFFu);
      switch (rsub) {
      case 0x00: emitSwizzle(); return true;
      case 0x01: emitTruncSatF32x4(true); return true;
      case 0x02: emitTruncSatF32x4(false); return true;
      case 0x03: emitTruncSatF64x2Zero(true); return true;
      case 0x04: emitTruncSatF64x2Zero(false); return true;
      case 0x05: { // f32x4.relaxed_madd: a * b + c
        Value c = popV(v4f32), b2 = popV(v4f32), a = popV(v4f32);
        pushV(arith::AddFOp::create(b, loc, arith::MulFOp::create(b, loc, a, b2), c));
        return true;
      }
      case 0x06: { // f32x4.relaxed_nmadd: -(a * b) + c
        Value c = popV(v4f32), b2 = popV(v4f32), a = popV(v4f32);
        pushV(arith::SubFOp::create(b, loc, c, arith::MulFOp::create(b, loc, a, b2)));
        return true;
      }
      case 0x07: { // f64x2.relaxed_madd
        Value c = popV(v2f64), b2 = popV(v2f64), a = popV(v2f64);
        pushV(arith::AddFOp::create(b, loc, arith::MulFOp::create(b, loc, a, b2), c));
        return true;
      }
      case 0x08: { // f64x2.relaxed_nmadd
        Value c = popV(v2f64), b2 = popV(v2f64), a = popV(v2f64);
        pushV(arith::SubFOp::create(b, loc, c, arith::MulFOp::create(b, loc, a, b2)));
        return true;
      }
      case 0x09: case 0x0A: case 0x0B: case 0x0C:
        emitBitselect();
        return true;
      case 0x0D: { // f32x4.relaxed_min
        Value r = popV(v4f32), l = popV(v4f32);
        Value lt = arith::CmpFOp::create(b, loc, arith::CmpFPredicate::OLT, l, r);
        pushV(arith::SelectOp::create(b, loc, lt, l, r));
        return true;
      }
      case 0x0E: { // f32x4.relaxed_max
        Value r = popV(v4f32), l = popV(v4f32);
        Value gt = arith::CmpFOp::create(b, loc, arith::CmpFPredicate::OGT, l, r);
        pushV(arith::SelectOp::create(b, loc, gt, l, r));
        return true;
      }
      case 0x0F: { // f64x2.relaxed_min
        Value r = popV(v2f64), l = popV(v2f64);
        Value lt = arith::CmpFOp::create(b, loc, arith::CmpFPredicate::OLT, l, r);
        pushV(arith::SelectOp::create(b, loc, lt, l, r));
        return true;
      }
      case 0x10: { // f64x2.relaxed_max
        Value r = popV(v2f64), l = popV(v2f64);
        Value gt = arith::CmpFOp::create(b, loc, arith::CmpFPredicate::OGT, l, r);
        pushV(arith::SelectOp::create(b, loc, gt, l, r));
        return true;
      }
      case 0x11: emitQ15MulrSatS(); return true;
      case 0x12: { // i16x8.relaxed_dot_i8x16_i7x16_s
        auto v16i16 = VectorType::get({16}, b.getI16Type());
        Value r = arith::ExtSIOp::create(b, loc, v16i16, popV(v16i8));
        Value l = arith::ExtSIOp::create(b, loc, v16i16, popV(v16i8));
        Value p = arith::MulIOp::create(b, loc, l, r);
        SmallVector<int64_t> ev{0, 2, 4, 6, 8, 10, 12, 14}, od{1, 3, 5, 7, 9, 11, 13, 15};
        pushV(arith::AddIOp::create(b, loc,
                                    vector::ShuffleOp::create(b, loc, p, p, ev),
                                    vector::ShuffleOp::create(b, loc, p, p, od)));
        return true;
      }
      case 0x13: { // i32x4.relaxed_dot_i8x16_i7x16_add_s
        auto v16i32 = VectorType::get({16}, b.getI32Type());
        Value acc = popV(v4i32);
        Value r = arith::ExtSIOp::create(b, loc, v16i32, popV(v16i8));
        Value l = arith::ExtSIOp::create(b, loc, v16i32, popV(v16i8));
        Value p = arith::MulIOp::create(b, loc, l, r);
        Value s0 = vector::ShuffleOp::create(b, loc, p, p, ArrayRef<int64_t>{0, 4, 8, 12});
        Value s1 = vector::ShuffleOp::create(b, loc, p, p, ArrayRef<int64_t>{1, 5, 9, 13});
        Value s2 = vector::ShuffleOp::create(b, loc, p, p, ArrayRef<int64_t>{2, 6, 10, 14});
        Value s3 = vector::ShuffleOp::create(b, loc, p, p, ArrayRef<int64_t>{3, 7, 11, 15});
        Value sum = arith::AddIOp::create(
            b, loc, arith::AddIOp::create(b, loc, s0, s1),
            arith::AddIOp::create(b, loc, s2, s3));
        pushV(arith::AddIOp::create(b, loc, sum, acc));
        return true;
      }
      default:
        return false;
      }
    }

    // Fixed-width SIMD (0xFD00..0xFDFF)
    uint8_t sub = static_cast<uint8_t>(ins.opcode & 0xFFu);
    switch (sub) {
    case 0x00: { // v128.load
      Value addr = popVal(b.getI32Type(), loc);
      pushVal(LoadOp::create(b, loc, vb, curMem, addr,
                             b.getI32IntegerAttr(ins.memIdx()),
                             b.getI64IntegerAttr(ins.imm),
                             b.getI32IntegerAttr(128), b.getBoolAttr(false)));
      return true;
    }
    case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: {
      // v128.load{8x8,16x4,32x2}_{s,u}
      Value addr = popVal(b.getI32Type(), loc);
      Value raw = LoadOp::create(b, loc, b.getI64Type(), curMem, addr,
                                 b.getI32IntegerAttr(ins.memIdx()),
                                 b.getI64IntegerAttr(ins.imm),
                                 b.getI32IntegerAttr(64), b.getBoolAttr(false));
      Value v1 = vector::BroadcastOp::create(b, loc, VectorType::get({1}, b.getI64Type()), raw);
      bool isS = (sub & 1) == 1;
      VectorType srcTy = (sub <= 2) ? VectorType::get({8}, b.getI8Type())
                         : (sub <= 4) ? VectorType::get({4}, b.getI16Type())
                                      : VectorType::get({2}, b.getI32Type());
      VectorType dstTy = (sub <= 2) ? v8i16 : (sub <= 4) ? v4i32 : v2i64;
      Value bits = vector::BitCastOp::create(b, loc, srcTy, v1);
      pushV(isS ? Value(arith::ExtSIOp::create(b, loc, dstTy, bits))
                : Value(arith::ExtUIOp::create(b, loc, dstTy, bits)));
      return true;
    }
    case 0x07: case 0x08: case 0x09: case 0x0A: { // v128.load{8,16,32,64}_splat
      Value addr = popVal(b.getI32Type(), loc);
      int32_t w = sub == 7 ? 8 : sub == 8 ? 16 : sub == 9 ? 32 : 64;
      VectorType ty = sub == 7 ? v16i8 : sub == 8 ? v8i16 : sub == 9 ? v4i32 : v2i64;
      Value s = LoadOp::create(b, loc, ty.getElementType(), curMem, addr,
                               b.getI32IntegerAttr(ins.memIdx()),
                               b.getI64IntegerAttr(ins.imm),
                               b.getI32IntegerAttr(w), b.getBoolAttr(false));
      pushV(vector::BroadcastOp::create(b, loc, ty, s));
      return true;
    }
    case 0x0B: { // v128.store
      Value v = popVal(vb, loc);
      Value addr = popVal(b.getI32Type(), loc);
      curMem = StoreOp::create(b, loc, memTy, curMem, addr, v,
                               b.getI32IntegerAttr(ins.memIdx()),
                               b.getI64IntegerAttr(ins.imm),
                               b.getI32IntegerAttr(128));
      return true;
    }
    case 0x0C: { // v128.const
      SmallVector<int8_t, 16> bytes;
      if (static_cast<size_t>(ins.imm) < fn.v128Imms.size()) {
        for (uint8_t x : fn.v128Imms[ins.imm])
          bytes.push_back(static_cast<int8_t>(x));
      } else {
        bytes.assign(16, 0);
      }
      pushVal(arith::ConstantOp::create(
          b, loc, DenseElementsAttr::get(vb, ArrayRef<int8_t>(bytes))));
      return true;
    }
    case 0x0D: { // i8x16.shuffle
      Value v2 = popV(v16i8), v1 = popV(v16i8);
      SmallVector<int64_t, 16> mask;
      if (static_cast<size_t>(ins.imm) < fn.v128Imms.size()) {
        for (uint8_t x : fn.v128Imms[ins.imm])
          mask.push_back(x & 31);
      } else {
        for (int64_t i = 0; i < 16; ++i) mask.push_back(i);
      }
      pushV(vector::ShuffleOp::create(b, loc, v1, v2, mask));
      return true;
    }
    case 0x0E: emitSwizzle(); return true;
    case 0x0F: { // i8x16.splat
      Value s = arith::TruncIOp::create(b, loc, b.getI8Type(), popVal(b.getI32Type(), loc));
      pushV(vector::BroadcastOp::create(b, loc, v16i8, s));
      return true;
    }
    case 0x10: { // i16x8.splat
      Value s = arith::TruncIOp::create(b, loc, b.getI16Type(), popVal(b.getI32Type(), loc));
      pushV(vector::BroadcastOp::create(b, loc, v8i16, s));
      return true;
    }
    case 0x11: { // i32x4.splat
      pushV(vector::BroadcastOp::create(b, loc, v4i32, popVal(b.getI32Type(), loc)));
      return true;
    }
    case 0x12: { // i64x2.splat
      pushV(vector::BroadcastOp::create(b, loc, v2i64, popVal(b.getI64Type(), loc)));
      return true;
    }
    case 0x13: { // f32x4.splat
      pushV(vector::BroadcastOp::create(b, loc, v4f32, popVal(b.getF32Type(), loc)));
      return true;
    }
    case 0x14: { // f64x2.splat
      pushV(vector::BroadcastOp::create(b, loc, v2f64, popVal(b.getF64Type(), loc)));
      return true;
    }
    case 0x15: case 0x16: { // i8x16.extract_lane_s/u
      Value e = vector::ExtractOp::create(b, loc, popV(v16i8), ArrayRef<int64_t>{ins.imm & 15});
      pushVal(sub == 0x15 ? Value(arith::ExtSIOp::create(b, loc, b.getI32Type(), e))
                          : Value(arith::ExtUIOp::create(b, loc, b.getI32Type(), e)));
      return true;
    }
    case 0x17: { // i8x16.replace_lane
      Value s = arith::TruncIOp::create(b, loc, b.getI8Type(), popVal(b.getI32Type(), loc));
      pushV(vector::InsertOp::create(b, loc, s, popV(v16i8), ArrayRef<int64_t>{ins.imm & 15}));
      return true;
    }
    case 0x18: case 0x19: { // i16x8.extract_lane_s/u
      Value e = vector::ExtractOp::create(b, loc, popV(v8i16), ArrayRef<int64_t>{ins.imm & 7});
      pushVal(sub == 0x18 ? Value(arith::ExtSIOp::create(b, loc, b.getI32Type(), e))
                          : Value(arith::ExtUIOp::create(b, loc, b.getI32Type(), e)));
      return true;
    }
    case 0x1A: { // i16x8.replace_lane
      Value s = arith::TruncIOp::create(b, loc, b.getI16Type(), popVal(b.getI32Type(), loc));
      pushV(vector::InsertOp::create(b, loc, s, popV(v8i16), ArrayRef<int64_t>{ins.imm & 7}));
      return true;
    }
    case 0x1B: { // i32x4.extract_lane
      pushVal(vector::ExtractOp::create(b, loc, popV(v4i32), ArrayRef<int64_t>{ins.imm & 3}));
      return true;
    }
    case 0x1C: { // i32x4.replace_lane
      Value s = popVal(b.getI32Type(), loc);
      pushV(vector::InsertOp::create(b, loc, s, popV(v4i32), ArrayRef<int64_t>{ins.imm & 3}));
      return true;
    }
    case 0x1D: { // i64x2.extract_lane
      pushVal(vector::ExtractOp::create(b, loc, popV(v2i64), ArrayRef<int64_t>{ins.imm & 1}));
      return true;
    }
    case 0x1E: { // i64x2.replace_lane
      Value s = popVal(b.getI64Type(), loc);
      pushV(vector::InsertOp::create(b, loc, s, popV(v2i64), ArrayRef<int64_t>{ins.imm & 1}));
      return true;
    }
    case 0x1F: { // f32x4.extract_lane
      pushVal(vector::ExtractOp::create(b, loc, popV(v4f32), ArrayRef<int64_t>{ins.imm & 3}));
      return true;
    }
    case 0x20: { // f32x4.replace_lane
      Value s = popVal(b.getF32Type(), loc);
      pushV(vector::InsertOp::create(b, loc, s, popV(v4f32), ArrayRef<int64_t>{ins.imm & 3}));
      return true;
    }
    case 0x21: { // f64x2.extract_lane
      pushVal(vector::ExtractOp::create(b, loc, popV(v2f64), ArrayRef<int64_t>{ins.imm & 1}));
      return true;
    }
    case 0x22: { // f64x2.replace_lane
      Value s = popVal(b.getF64Type(), loc);
      pushV(vector::InsertOp::create(b, loc, s, popV(v2f64), ArrayRef<int64_t>{ins.imm & 1}));
      return true;
    }
    // Integer comparisons: i8x16 (0x23..0x2C), i16x8 (0x2D..0x36), i32x4 (0x37..0x40)
    case 0x23: case 0x24: case 0x25: case 0x26: case 0x27:
    case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2C:
    case 0x2D: case 0x2E: case 0x2F: case 0x30: case 0x31:
    case 0x32: case 0x33: case 0x34: case 0x35: case 0x36:
    case 0x37: case 0x38: case 0x39: case 0x3A: case 0x3B:
    case 0x3C: case 0x3D: case 0x3E: case 0x3F: case 0x40: {
      static const arith::CmpIPredicate preds[10] = {
          arith::CmpIPredicate::eq,  arith::CmpIPredicate::ne,
          arith::CmpIPredicate::slt, arith::CmpIPredicate::ult,
          arith::CmpIPredicate::sgt, arith::CmpIPredicate::ugt,
          arith::CmpIPredicate::sle, arith::CmpIPredicate::ule,
          arith::CmpIPredicate::sge, arith::CmpIPredicate::uge,
      };
      unsigned grp = (sub - 0x23) / 10;
      unsigned rel = (sub - 0x23) % 10;
      emitIntCmp(grp == 0 ? v16i8 : grp == 1 ? v8i16 : v4i32, preds[rel]);
      return true;
    }
    // Float comparisons: f32x4 (0x41..0x46), f64x2 (0x47..0x4C)
    case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46:
    case 0x47: case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: {
      static const arith::CmpFPredicate preds[6] = {
          arith::CmpFPredicate::OEQ, arith::CmpFPredicate::UNE,
          arith::CmpFPredicate::OLT, arith::CmpFPredicate::OGT,
          arith::CmpFPredicate::OLE, arith::CmpFPredicate::OGE,
      };
      bool is64 = sub >= 0x47;
      unsigned rel = (sub - 0x41) % 6;
      emitFltCmp(is64 ? v2f64 : v4f32, is64 ? v2i64 : v4i32, preds[rel]);
      return true;
    }
    // Bitwise
    case 0x4D: { // v128.not
      Value v = popV(vb);
      Value ones = arith::ConstantOp::create(
          b, loc, DenseElementsAttr::get(vb, static_cast<int8_t>(-1)));
      pushV(arith::XOrIOp::create(b, loc, v, ones));
      return true;
    }
    case 0x4E: { Value r = popV(vb), l = popV(vb); pushV(arith::AndIOp::create(b, loc, l, r)); return true; }
    case 0x4F: { // v128.andnot
      Value r = popV(vb), l = popV(vb);
      Value ones = arith::ConstantOp::create(
          b, loc, DenseElementsAttr::get(vb, static_cast<int8_t>(-1)));
      pushV(arith::AndIOp::create(b, loc, l, arith::XOrIOp::create(b, loc, r, ones)));
      return true;
    }
    case 0x50: { Value r = popV(vb), l = popV(vb); pushV(arith::OrIOp::create(b, loc, l, r)); return true; }
    case 0x51: { Value r = popV(vb), l = popV(vb); pushV(arith::XOrIOp::create(b, loc, l, r)); return true; }
    case 0x52: emitBitselect(); return true;
    case 0x53: { // v128.any_true
      Value v = popV(v2i64);
      Value l0 = vector::ExtractOp::create(b, loc, v, ArrayRef<int64_t>{0});
      Value l1 = vector::ExtractOp::create(b, loc, v, ArrayRef<int64_t>{1});
      Value any = arith::CmpIOp::create(
          b, loc, arith::CmpIPredicate::ne, arith::OrIOp::create(b, loc, l0, l1),
          arith::ConstantOp::create(b, loc, b.getI64IntegerAttr(0)));
      pushVal(arith::ExtUIOp::create(b, loc, b.getI32Type(), any));
      return true;
    }
    case 0x54: case 0x55: case 0x56: case 0x57: { // v128.load{8,16,32,64}_lane
      int32_t w = sub == 0x54 ? 8 : sub == 0x55 ? 16 : sub == 0x56 ? 32 : 64;
      VectorType ty = sub == 0x54 ? v16i8 : sub == 0x55 ? v8i16 : sub == 0x56 ? v4i32 : v2i64;
      int64_t lane = ins.laneIdx() & (ty.getNumElements() - 1);
      Value v = popV(ty);
      Value addr = popVal(b.getI32Type(), loc);
      Value s = LoadOp::create(b, loc, ty.getElementType(), curMem, addr,
                               b.getI32IntegerAttr(ins.memIdx()),
                               b.getI64IntegerAttr(ins.imm),
                               b.getI32IntegerAttr(w), b.getBoolAttr(false));
      pushV(vector::InsertOp::create(b, loc, s, v, ArrayRef<int64_t>{lane}));
      return true;
    }
    case 0x58: case 0x59: case 0x5A: case 0x5B: { // v128.store{8,16,32,64}_lane
      int32_t w = sub == 0x58 ? 8 : sub == 0x59 ? 16 : sub == 0x5A ? 32 : 64;
      VectorType ty = sub == 0x58 ? v16i8 : sub == 0x59 ? v8i16 : sub == 0x5A ? v4i32 : v2i64;
      int64_t lane = ins.laneIdx() & (ty.getNumElements() - 1);
      Value v = popV(ty);
      Value addr = popVal(b.getI32Type(), loc);
      Value s = vector::ExtractOp::create(b, loc, v, ArrayRef<int64_t>{lane});
      curMem = StoreOp::create(b, loc, memTy, curMem, addr, s,
                               b.getI32IntegerAttr(ins.memIdx()),
                               b.getI64IntegerAttr(ins.imm),
                               b.getI32IntegerAttr(w));
      return true;
    }
    case 0x5C: { // v128.load32_zero
      Value addr = popVal(b.getI32Type(), loc);
      Value s = LoadOp::create(b, loc, b.getI32Type(), curMem, addr,
                               b.getI32IntegerAttr(ins.memIdx()),
                               b.getI64IntegerAttr(ins.imm),
                               b.getI32IntegerAttr(32), b.getBoolAttr(false));
      Value z = arith::ConstantOp::create(b, loc, b.getZeroAttr(v4i32));
      pushV(vector::InsertOp::create(b, loc, s, z, ArrayRef<int64_t>{0}));
      return true;
    }
    case 0x5D: { // v128.load64_zero
      Value addr = popVal(b.getI32Type(), loc);
      Value s = LoadOp::create(b, loc, b.getI64Type(), curMem, addr,
                               b.getI32IntegerAttr(ins.memIdx()),
                               b.getI64IntegerAttr(ins.imm),
                               b.getI32IntegerAttr(64), b.getBoolAttr(false));
      Value z = arith::ConstantOp::create(b, loc, b.getZeroAttr(v2i64));
      pushV(vector::InsertOp::create(b, loc, s, z, ArrayRef<int64_t>{0}));
      return true;
    }
    case 0x5E: { // f32x4.demote_f64x2_zero
      Value v = popV(v2f64);
      Value d = arith::TruncFOp::create(b, loc, VectorType::get({2}, b.getF32Type()), v);
      Value z = arith::ConstantOp::create(b, loc, b.getZeroAttr(v4f32));
      z = vector::InsertOp::create(b, loc, vector::ExtractOp::create(b, loc, d, ArrayRef<int64_t>{0}),
                                   z, ArrayRef<int64_t>{0});
      z = vector::InsertOp::create(b, loc, vector::ExtractOp::create(b, loc, d, ArrayRef<int64_t>{1}),
                                   z, ArrayRef<int64_t>{1});
      pushV(z);
      return true;
    }
    case 0x5F: { // f64x2.promote_low_f32x4
      Value v = popV(v4f32);
      Value lo = vector::ShuffleOp::create(b, loc, v, v, ArrayRef<int64_t>{0, 1});
      pushV(arith::ExtFOp::create(b, loc, v2f64, lo));
      return true;
    }
    // i8x16 ops
    case 0x60: pushV(math::AbsIOp::create(b, loc, popV(v16i8))); return true;
    case 0x61: { Value z = arith::ConstantOp::create(b, loc, b.getZeroAttr(v16i8)); pushV(arith::SubIOp::create(b, loc, z, popV(v16i8))); return true; }
    case 0x62: pushV(math::CtPopOp::create(b, loc, popV(v16i8))); return true;
    case 0x63: emitAllTrue(v16i8, 16); return true;
    case 0x64: emitBitmask(v16i8, 16); return true;
    case 0x65: emitNarrow(v8i16, v16i8, true); return true;
    case 0x66: emitNarrow(v8i16, v16i8, false); return true;
    case 0x67: pushV(math::CeilOp::create(b, loc, popV(v4f32))); return true;
    case 0x68: pushV(math::FloorOp::create(b, loc, popV(v4f32))); return true;
    case 0x69: pushV(math::TruncOp::create(b, loc, popV(v4f32))); return true;
    case 0x6A: pushV(math::RoundEvenOp::create(b, loc, popV(v4f32))); return true;
    case 0x6B: emitShift(v16i8, 8, 0); return true;
    case 0x6C: emitShift(v16i8, 8, 1); return true;
    case 0x6D: emitShift(v16i8, 8, 2); return true;
    case 0x6E: { Value r = popV(v16i8), l = popV(v16i8); pushV(arith::AddIOp::create(b, loc, l, r)); return true; }
    case 0x6F: emitSatBin(v16i8, false, true); return true;
    case 0x70: emitSatBin(v16i8, false, false); return true;
    case 0x71: { Value r = popV(v16i8), l = popV(v16i8); pushV(arith::SubIOp::create(b, loc, l, r)); return true; }
    case 0x72: emitSatBin(v16i8, true, true); return true;
    case 0x73: emitSatBin(v16i8, true, false); return true;
    case 0x74: pushV(math::CeilOp::create(b, loc, popV(v2f64))); return true;
    case 0x75: pushV(math::FloorOp::create(b, loc, popV(v2f64))); return true;
    case 0x76: { Value r = popV(v16i8), l = popV(v16i8); pushV(arith::MinSIOp::create(b, loc, l, r)); return true; }
    case 0x77: { Value r = popV(v16i8), l = popV(v16i8); pushV(arith::MinUIOp::create(b, loc, l, r)); return true; }
    case 0x78: { Value r = popV(v16i8), l = popV(v16i8); pushV(arith::MaxSIOp::create(b, loc, l, r)); return true; }
    case 0x79: { Value r = popV(v16i8), l = popV(v16i8); pushV(arith::MaxUIOp::create(b, loc, l, r)); return true; }
    case 0x7A: pushV(math::TruncOp::create(b, loc, popV(v2f64))); return true;
    case 0x7B: emitAvgrU(v16i8); return true;
    case 0x7C: emitExtAddPairwise(v16i8, v8i16, true); return true;
    case 0x7D: emitExtAddPairwise(v16i8, v8i16, false); return true;
    case 0x7E: emitExtAddPairwise(v8i16, v4i32, true); return true;
    case 0x7F: emitExtAddPairwise(v8i16, v4i32, false); return true;
    // i16x8 ops
    case 0x80: pushV(math::AbsIOp::create(b, loc, popV(v8i16))); return true;
    case 0x81: { Value z = arith::ConstantOp::create(b, loc, b.getZeroAttr(v8i16)); pushV(arith::SubIOp::create(b, loc, z, popV(v8i16))); return true; }
    case 0x82: emitQ15MulrSatS(); return true;
    case 0x83: emitAllTrue(v8i16, 8); return true;
    case 0x84: emitBitmask(v8i16, 8); return true;
    case 0x85: emitNarrow(v4i32, v8i16, true); return true;
    case 0x86: emitNarrow(v4i32, v8i16, false); return true;
    case 0x87: emitExtendHalf(v16i8, v8i16, false, true); return true;
    case 0x88: emitExtendHalf(v16i8, v8i16, true, true); return true;
    case 0x89: emitExtendHalf(v16i8, v8i16, false, false); return true;
    case 0x8A: emitExtendHalf(v16i8, v8i16, true, false); return true;
    case 0x8B: emitShift(v8i16, 16, 0); return true;
    case 0x8C: emitShift(v8i16, 16, 1); return true;
    case 0x8D: emitShift(v8i16, 16, 2); return true;
    case 0x8E: { Value r = popV(v8i16), l = popV(v8i16); pushV(arith::AddIOp::create(b, loc, l, r)); return true; }
    case 0x8F: emitSatBin(v8i16, false, true); return true;
    case 0x90: emitSatBin(v8i16, false, false); return true;
    case 0x91: { Value r = popV(v8i16), l = popV(v8i16); pushV(arith::SubIOp::create(b, loc, l, r)); return true; }
    case 0x92: emitSatBin(v8i16, true, true); return true;
    case 0x93: emitSatBin(v8i16, true, false); return true;
    case 0x94: pushV(math::RoundEvenOp::create(b, loc, popV(v2f64))); return true;
    case 0x95: { Value r = popV(v8i16), l = popV(v8i16); pushV(arith::MulIOp::create(b, loc, l, r)); return true; }
    case 0x96: { Value r = popV(v8i16), l = popV(v8i16); pushV(arith::MinSIOp::create(b, loc, l, r)); return true; }
    case 0x97: { Value r = popV(v8i16), l = popV(v8i16); pushV(arith::MinUIOp::create(b, loc, l, r)); return true; }
    case 0x98: { Value r = popV(v8i16), l = popV(v8i16); pushV(arith::MaxSIOp::create(b, loc, l, r)); return true; }
    case 0x99: { Value r = popV(v8i16), l = popV(v8i16); pushV(arith::MaxUIOp::create(b, loc, l, r)); return true; }
    case 0x9B: emitAvgrU(v8i16); return true;
    case 0x9C: emitExtMul(v16i8, v8i16, false, true); return true;
    case 0x9D: emitExtMul(v16i8, v8i16, true, true); return true;
    case 0x9E: emitExtMul(v16i8, v8i16, false, false); return true;
    case 0x9F: emitExtMul(v16i8, v8i16, true, false); return true;
    // i32x4 ops
    case 0xA0: pushV(math::AbsIOp::create(b, loc, popV(v4i32))); return true;
    case 0xA1: { Value z = arith::ConstantOp::create(b, loc, b.getZeroAttr(v4i32)); pushV(arith::SubIOp::create(b, loc, z, popV(v4i32))); return true; }
    case 0xA3: emitAllTrue(v4i32, 4); return true;
    case 0xA4: emitBitmask(v4i32, 4); return true;
    case 0xA7: emitExtendHalf(v8i16, v4i32, false, true); return true;
    case 0xA8: emitExtendHalf(v8i16, v4i32, true, true); return true;
    case 0xA9: emitExtendHalf(v8i16, v4i32, false, false); return true;
    case 0xAA: emitExtendHalf(v8i16, v4i32, true, false); return true;
    case 0xAB: emitShift(v4i32, 32, 0); return true;
    case 0xAC: emitShift(v4i32, 32, 1); return true;
    case 0xAD: emitShift(v4i32, 32, 2); return true;
    case 0xAE: { Value r = popV(v4i32), l = popV(v4i32); pushV(arith::AddIOp::create(b, loc, l, r)); return true; }
    case 0xB1: { Value r = popV(v4i32), l = popV(v4i32); pushV(arith::SubIOp::create(b, loc, l, r)); return true; }
    case 0xB5: { Value r = popV(v4i32), l = popV(v4i32); pushV(arith::MulIOp::create(b, loc, l, r)); return true; }
    case 0xB6: { Value r = popV(v4i32), l = popV(v4i32); pushV(arith::MinSIOp::create(b, loc, l, r)); return true; }
    case 0xB7: { Value r = popV(v4i32), l = popV(v4i32); pushV(arith::MinUIOp::create(b, loc, l, r)); return true; }
    case 0xB8: { Value r = popV(v4i32), l = popV(v4i32); pushV(arith::MaxSIOp::create(b, loc, l, r)); return true; }
    case 0xB9: { Value r = popV(v4i32), l = popV(v4i32); pushV(arith::MaxUIOp::create(b, loc, l, r)); return true; }
    case 0xBA: { // i32x4.dot_i16x8_s
      auto v8i32 = VectorType::get({8}, b.getI32Type());
      Value r = arith::ExtSIOp::create(b, loc, v8i32, popV(v8i16));
      Value l = arith::ExtSIOp::create(b, loc, v8i32, popV(v8i16));
      Value p = arith::MulIOp::create(b, loc, l, r);
      pushV(arith::AddIOp::create(b, loc,
                                  vector::ShuffleOp::create(b, loc, p, p, ArrayRef<int64_t>{0, 2, 4, 6}),
                                  vector::ShuffleOp::create(b, loc, p, p, ArrayRef<int64_t>{1, 3, 5, 7})));
      return true;
    }
    case 0xBC: emitExtMul(v8i16, v4i32, false, true); return true;
    case 0xBD: emitExtMul(v8i16, v4i32, true, true); return true;
    case 0xBE: emitExtMul(v8i16, v4i32, false, false); return true;
    case 0xBF: emitExtMul(v8i16, v4i32, true, false); return true;
    // i64x2 ops
    case 0xC0: pushV(math::AbsIOp::create(b, loc, popV(v2i64))); return true;
    case 0xC1: { Value z = arith::ConstantOp::create(b, loc, b.getZeroAttr(v2i64)); pushV(arith::SubIOp::create(b, loc, z, popV(v2i64))); return true; }
    case 0xC3: emitAllTrue(v2i64, 2); return true;
    case 0xC4: emitBitmask(v2i64, 2); return true;
    case 0xC7: emitExtendHalf(v4i32, v2i64, false, true); return true;
    case 0xC8: emitExtendHalf(v4i32, v2i64, true, true); return true;
    case 0xC9: emitExtendHalf(v4i32, v2i64, false, false); return true;
    case 0xCA: emitExtendHalf(v4i32, v2i64, true, false); return true;
    case 0xCB: emitShift(v2i64, 64, 0); return true;
    case 0xCC: emitShift(v2i64, 64, 1); return true;
    case 0xCD: emitShift(v2i64, 64, 2); return true;
    case 0xCE: { Value r = popV(v2i64), l = popV(v2i64); pushV(arith::AddIOp::create(b, loc, l, r)); return true; }
    case 0xD1: { Value r = popV(v2i64), l = popV(v2i64); pushV(arith::SubIOp::create(b, loc, l, r)); return true; }
    case 0xD5: { Value r = popV(v2i64), l = popV(v2i64); pushV(arith::MulIOp::create(b, loc, l, r)); return true; }
    case 0xD6: emitIntCmp(v2i64, arith::CmpIPredicate::eq); return true;
    case 0xD7: emitIntCmp(v2i64, arith::CmpIPredicate::ne); return true;
    case 0xD8: emitIntCmp(v2i64, arith::CmpIPredicate::slt); return true;
    case 0xD9: emitIntCmp(v2i64, arith::CmpIPredicate::sgt); return true;
    case 0xDA: emitIntCmp(v2i64, arith::CmpIPredicate::sle); return true;
    case 0xDB: emitIntCmp(v2i64, arith::CmpIPredicate::sge); return true;
    case 0xDC: emitExtMul(v4i32, v2i64, false, true); return true;
    case 0xDD: emitExtMul(v4i32, v2i64, true, true); return true;
    case 0xDE: emitExtMul(v4i32, v2i64, false, false); return true;
    case 0xDF: emitExtMul(v4i32, v2i64, true, false); return true;
    // f32x4 ops
    case 0xE0: pushV(math::AbsFOp::create(b, loc, popV(v4f32))); return true;
    case 0xE1: pushV(arith::NegFOp::create(b, loc, popV(v4f32))); return true;
    case 0xE3: pushV(math::SqrtOp::create(b, loc, popV(v4f32))); return true;
    case 0xE4: { Value r = popV(v4f32), l = popV(v4f32); pushV(arith::AddFOp::create(b, loc, l, r)); return true; }
    case 0xE5: { Value r = popV(v4f32), l = popV(v4f32); pushV(arith::SubFOp::create(b, loc, l, r)); return true; }
    case 0xE6: { Value r = popV(v4f32), l = popV(v4f32); pushV(arith::MulFOp::create(b, loc, l, r)); return true; }
    case 0xE7: { Value r = popV(v4f32), l = popV(v4f32); pushV(arith::DivFOp::create(b, loc, l, r)); return true; }
    case 0xE8: { Value r = popV(v4f32), l = popV(v4f32); pushV(arith::MinimumFOp::create(b, loc, l, r)); return true; }
    case 0xE9: { Value r = popV(v4f32), l = popV(v4f32); pushV(arith::MaximumFOp::create(b, loc, l, r)); return true; }
    case 0xEA: { Value r = popV(v4f32), l = popV(v4f32); Value c = arith::CmpFOp::create(b, loc, arith::CmpFPredicate::OLT, r, l); pushV(arith::SelectOp::create(b, loc, c, r, l)); return true; }
    case 0xEB: { Value r = popV(v4f32), l = popV(v4f32); Value c = arith::CmpFOp::create(b, loc, arith::CmpFPredicate::OLT, l, r); pushV(arith::SelectOp::create(b, loc, c, r, l)); return true; }
    // f64x2 ops
    case 0xEC: pushV(math::AbsFOp::create(b, loc, popV(v2f64))); return true;
    case 0xED: pushV(arith::NegFOp::create(b, loc, popV(v2f64))); return true;
    case 0xEF: pushV(math::SqrtOp::create(b, loc, popV(v2f64))); return true;
    case 0xF0: { Value r = popV(v2f64), l = popV(v2f64); pushV(arith::AddFOp::create(b, loc, l, r)); return true; }
    case 0xF1: { Value r = popV(v2f64), l = popV(v2f64); pushV(arith::SubFOp::create(b, loc, l, r)); return true; }
    case 0xF2: { Value r = popV(v2f64), l = popV(v2f64); pushV(arith::MulFOp::create(b, loc, l, r)); return true; }
    case 0xF3: { Value r = popV(v2f64), l = popV(v2f64); pushV(arith::DivFOp::create(b, loc, l, r)); return true; }
    case 0xF4: { Value r = popV(v2f64), l = popV(v2f64); pushV(arith::MinimumFOp::create(b, loc, l, r)); return true; }
    case 0xF5: { Value r = popV(v2f64), l = popV(v2f64); pushV(arith::MaximumFOp::create(b, loc, l, r)); return true; }
    case 0xF6: { Value r = popV(v2f64), l = popV(v2f64); Value c = arith::CmpFOp::create(b, loc, arith::CmpFPredicate::OLT, r, l); pushV(arith::SelectOp::create(b, loc, c, r, l)); return true; }
    case 0xF7: { Value r = popV(v2f64), l = popV(v2f64); Value c = arith::CmpFOp::create(b, loc, arith::CmpFPredicate::OLT, l, r); pushV(arith::SelectOp::create(b, loc, c, r, l)); return true; }
    // Float/Int SIMD conversions
    case 0xF8: emitTruncSatF32x4(true); return true;
    case 0xF9: emitTruncSatF32x4(false); return true;
    case 0xFA: pushV(arith::SIToFPOp::create(b, loc, v4f32, popV(v4i32))); return true;
    case 0xFB: pushV(arith::UIToFPOp::create(b, loc, v4f32, popV(v4i32))); return true;
    case 0xFC: emitTruncSatF64x2Zero(true); return true;
    case 0xFD: emitTruncSatF64x2Zero(false); return true;
    case 0xFE: {
      Value v = popV(v4i32);
      Value lo = vector::ShuffleOp::create(b, loc, v, v, ArrayRef<int64_t>{0, 1});
      pushV(arith::SIToFPOp::create(b, loc, v2f64, lo));
      return true;
    }
    case 0xFF: {
      Value v = popV(v4i32);
      Value lo = vector::ShuffleOp::create(b, loc, v, v, ArrayRef<int64_t>{0, 1});
      pushV(arith::UIToFPOp::create(b, loc, v2f64, lo));
      return true;
    }
    default:
      return false;
    }
  }

  llvm::Error lift() {
    Location fLoc = NameLoc::get(b.getStringAttr(llvm::formatv("0x{0:x}", fn.fileOffset).str()));
    Block *entry = funcOp.addEntryBlock();
    b.setInsertionPointToStart(entry);

    curMem = entry->getArgument(0);
    for (size_t i = 0; i < ft.params.size(); ++i) {
      Type ty = toMLIRType(b, ft.params[i]);
      localTypes.push_back(ty);
      locals.push_back(entry->getArgument(i + 1));
    }
    for (ValType lt : fn.locals) {
      Type ty = toMLIRType(b, lt);
      localTypes.push_back(ty);
      locals.push_back(zeroValue(b, fLoc, ty));
    }

    // Root function frame
    ControlFrame root;
    root.kind = FrameKind::Func;
    for (ValType r : ft.results)
      root.resultTypes.push_back(toMLIRType(b, r));
    root.stackHeight = 0;
    root.exitBlock = new Block();
    populateStateBlockArgs(root.exitBlock, root.resultTypes, fLoc);
    root.branchBlock = root.exitBlock;
    frames.push_back(std::move(root));

    for (const Insn &ins : fn.insns) {
      Location loc = locOf(ins);
      bool unreach = frames.back().unreachable;

      // Control structure opcodes must always be processed to keep frame balance.
      if (ins.opcode == op::Block || ins.opcode == op::Loop ||
          ins.opcode == op::If || ins.opcode == op::Try ||
          ins.opcode == op::TryTable) {
        SmallVector<Type> pTys, rTys;
        decodeBlockType(ins.imm, pTys, rTys);

        ControlFrame cf;
        cf.kind = ins.opcode == op::Loop ? FrameKind::Loop
                  : ins.opcode == op::If ? FrameKind::If
                                         : FrameKind::Block;
        cf.paramTypes = pTys;
        cf.resultTypes = rTys;

        Value cond;
        if (ins.opcode == op::If && !unreach)
          cond = popVal(b.getI32Type(), loc);
        SmallVector<Value> params;
        if (!unreach)
          params = popN(pTys, loc);

        cf.stackHeight = stack.size();
        cf.exitBlock = new Block();
        populateStateBlockArgs(cf.exitBlock, rTys, loc);

        if (unreach) {
          cf.unreachable = true;
          cf.branchBlock = cf.exitBlock;
          frames.push_back(std::move(cf));
          continue;
        }

        if (ins.opcode == op::Block || ins.opcode == op::Try ||
            ins.opcode == op::TryTable) {
          cf.branchBlock = cf.exitBlock;
          for (Value v : params) pushVal(v);
        } else if (ins.opcode == op::Loop) {
          Block *header = new Block();
          funcOp.getBody().push_back(header);
          populateStateBlockArgs(header, pTys, loc);
          auto args = packStateArgs(params);
          cf::BranchOp::create(b, loc, header, args);
          b.setInsertionPointToStart(header);
          auto unpacked = unpackStateArgs(header);
          for (Value v : unpacked) pushVal(v);
          cf.branchBlock = header;
        } else { // If
          cf.branchBlock = cf.exitBlock;
          Block *thenBlk = new Block();
          Block *elseBlk = new Block();
          funcOp.getBody().push_back(thenBlk);
          funcOp.getBody().push_back(elseBlk);
          populateStateBlockArgs(thenBlk, pTys, loc);
          populateStateBlockArgs(elseBlk, pTys, loc);
          Value zero = arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(0));
          Value isTrue = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::ne, cond, zero);
          auto args = packStateArgs(params);
          cf::CondBranchOp::create(b, loc, isTrue, thenBlk, args, elseBlk, args);
          b.setInsertionPointToStart(thenBlk);
          auto unpacked = unpackStateArgs(thenBlk);
          for (Value v : unpacked) pushVal(v);
          cf.elseBlock = elseBlk;
        }
        frames.push_back(std::move(cf));
        continue;
      }

      if (ins.opcode == op::Else) {
        if (frames.size() <= 1 || frames.back().kind != FrameKind::If)
          return llvm::createStringError(llvm::inconvertibleErrorCode(), "unmatched else");
        ControlFrame &cf = frames.back();
        if (!cf.unreachable) {
          auto res = popN(cf.resultTypes, loc);
          cf::BranchOp::create(b, loc, cf.exitBlock, packStateArgs(res));
          cf.branchReachable = true;
        }
        stack.truncate(cf.stackHeight);
        cf.hasElse = true;
        if (cf.elseBlock) {
          b.setInsertionPointToStart(cf.elseBlock);
          auto unpacked = unpackStateArgs(cf.elseBlock);
          for (Value v : unpacked) pushVal(v);
          cf.unreachable = false;
        } else {
          cf.unreachable = true;
        }
        continue;
      }

      if (ins.opcode == op::Catch || ins.opcode == op::CatchAll) {
        if (frames.size() <= 1)
          return llvm::createStringError(llvm::inconvertibleErrorCode(), "unmatched catch");
        ControlFrame &cf = frames.back();
        if (!cf.unreachable) {
          auto res = popN(cf.resultTypes, loc);
          cf::BranchOp::create(b, loc, cf.exitBlock, packStateArgs(res));
          cf.branchReachable = true;
        }
        stack.truncate(cf.stackHeight);
        // Catch body: start an unreachable handler block so SSA stays valid.
        Block *catchBlk = new Block();
        funcOp.getBody().push_back(catchBlk);
        populateStateBlockArgs(catchBlk, {}, loc);
        b.setInsertionPointToStart(catchBlk);
        (void)unpackStateArgs(catchBlk);
        if (ins.opcode == op::Catch) {
          if (const FuncType *tft = tagFuncType(static_cast<uint32_t>(ins.imm)))
            for (ValType pt : tft->params)
              pushVal(zeroValue(b, loc, toMLIRType(b, pt)));
        }
        cf.unreachable = false;
        continue;
      }

      if (ins.opcode == op::End || ins.opcode == op::Delegate) {
        if (frames.empty())
          return llvm::createStringError(llvm::inconvertibleErrorCode(), "unmatched end");
        SmallVector<Value> fallthroughRes;
        if (!frames.back().unreachable)
          fallthroughRes = popN(frames.back().resultTypes, loc);
        ControlFrame cf = std::move(frames.back());
        frames.pop_back();

        if (!cf.unreachable) {
          cf::BranchOp::create(b, loc, cf.exitBlock, packStateArgs(fallthroughRes));
          cf.branchReachable = true;
        }
        if (cf.kind == FrameKind::If && !cf.hasElse && cf.elseBlock) {
          // Implicit empty else passes params straight to exitBlock
          b.setInsertionPointToStart(cf.elseBlock);
          auto unpacked = unpackStateArgs(cf.elseBlock);
          cf::BranchOp::create(b, loc, cf.exitBlock, packStateArgs(unpacked));
          cf.branchReachable = true;
        }

        stack.truncate(cf.stackHeight);

        if (frames.empty()) {
          // End of function
          if (cf.branchReachable) {
            funcOp.getBody().push_back(cf.exitBlock);
            b.setInsertionPointToStart(cf.exitBlock);
            auto res = unpackStateArgs(cf.exitBlock);
            SmallVector<Value> retVals;
            retVals.push_back(curMem);
            retVals.append(res.begin(), res.end());
            func::ReturnOp::create(b, loc, retVals);
          } else {
            delete cf.exitBlock;
          }
          break;
        }

        if (cf.branchReachable) {
          funcOp.getBody().push_back(cf.exitBlock);
          b.setInsertionPointToStart(cf.exitBlock);
          auto unpacked = unpackStateArgs(cf.exitBlock);
          for (Value v : unpacked) pushVal(v);
          frames.back().unreachable = false;
        } else {
          delete cf.exitBlock;
          frames.back().unreachable = true;
        }
        continue;
      }

      if (unreach)
        continue;

      // Live instruction lifting
      switch (ins.opcode) {
      case op::Nop:
        break;
      case op::Unreachable:
        TrapOp::create(b, loc);
        frames.back().unreachable = true;
        break;
      case op::Throw: {
        uint32_t tagIdx = static_cast<uint32_t>(ins.imm);
        SmallVector<Type> pTys;
        if (const FuncType *tft = tagFuncType(tagIdx))
          for (ValType p : tft->params)
            pTys.push_back(toMLIRType(b, p));
        auto args = popN(pTys, loc);
        ThrowOp::create(b, loc, curMem, b.getI32IntegerAttr(tagIdx), args);
        frames.back().unreachable = true;
        break;
      }
      case op::ThrowRef: {
        Value exn = popVal(ExternRefType::get(b.getContext()), loc);
        ThrowOp::create(b, loc, curMem, b.getI32IntegerAttr(-1), ValueRange{exn});
        frames.back().unreachable = true;
        break;
      }
      case op::Rethrow:
        RethrowOp::create(b, loc, curMem, b.getI32IntegerAttr(static_cast<int32_t>(ins.imm)));
        frames.back().unreachable = true;
        break;
      case op::BrOnNull:
      case op::BrOnNonNull: {
        Value ref = popAny(loc);
        Value isNull = RefIsNullOp::create(b, loc, b.getI32Type(), ref);
        Value zero = arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(0));
        Value cond = arith::CmpIOp::create(
            b, loc,
            ins.opcode == op::BrOnNull ? arith::CmpIPredicate::ne
                                       : arith::CmpIPredicate::eq,
            isNull, zero);
        ControlFrame &tf = targetFrame(static_cast<uint32_t>(ins.imm));
        if (ins.opcode == op::BrOnNonNull)
          pushVal(ref);
        auto vals = peekN(branchArity(tf), loc);
        if (ins.opcode == op::BrOnNonNull && !stack.empty())
          stack.pop_back();
        Block *cont = new Block();
        funcOp.getBody().push_back(cont);
        cf::CondBranchOp::create(b, loc, cond, tf.branchBlock, packStateArgs(vals),
                                 cont, ValueRange{});
        if (tf.kind != FrameKind::Loop)
          tf.branchReachable = true;
        b.setInsertionPointToStart(cont);
        if (ins.opcode == op::BrOnNull)
          pushVal(ref);
        break;
      }
      case op::CallRef:
      case op::ReturnCallRef: {
        uint32_t tidx = static_cast<uint32_t>(ins.imm);
        if (tidx >= mod.types.size())
          return llvm::createStringError(llvm::inconvertibleErrorCode(), "invalid call_ref type");
        const FuncType &cft = mod.types[tidx];
        (void)popVal(FuncRefType::get(b.getContext()), loc);
        SmallVector<Type> pTys, rTys;
        for (ValType p : cft.params) pTys.push_back(toMLIRType(b, p));
        for (ValType r : cft.results) rTys.push_back(toMLIRType(b, r));
        auto args = popN(pTys, loc);
        Value zeroIdx = arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(0));
        auto call = kraftwerk::wasmir::CallIndirectOp::create(
            b, loc, memTy, rTys, curMem, zeroIdx,
            b.getI32IntegerAttr(tidx), b.getI32IntegerAttr(0), args);
        curMem = call.getNewMem();
        if (ins.opcode == op::ReturnCallRef) {
          ControlFrame &rf = frames.front();
          SmallVector<Value> rvals(call.getResults().begin(), call.getResults().end());
          cf::BranchOp::create(b, loc, rf.exitBlock, packStateArgs(rvals));
          rf.branchReachable = true;
          frames.back().unreachable = true;
        } else {
          for (Value r : call.getResults()) pushVal(r);
        }
        break;
      }
      case op::Br: {
        ControlFrame &tf = targetFrame(static_cast<uint32_t>(ins.imm));
        auto vals = popN(branchArity(tf), loc);
        cf::BranchOp::create(b, loc, tf.branchBlock, packStateArgs(vals));
        if (tf.kind != FrameKind::Loop)
          tf.branchReachable = true;
        frames.back().unreachable = true;
        break;
      }
      case op::BrIf: {
        Value cond = popVal(b.getI32Type(), loc);
        ControlFrame &tf = targetFrame(static_cast<uint32_t>(ins.imm));
        auto vals = peekN(branchArity(tf), loc);
        Block *cont = new Block();
        funcOp.getBody().push_back(cont);
        Value zero = arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(0));
        Value isTrue = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::ne, cond, zero);
        cf::CondBranchOp::create(b, loc, isTrue, tf.branchBlock, packStateArgs(vals),
                                 cont, ValueRange{});
        if (tf.kind != FrameKind::Loop)
          tf.branchReachable = true;
        b.setInsertionPointToStart(cont);
        break;
      }
      case op::BrTable: {
        Value idx = popVal(b.getI32Type(), loc);
        const auto &tbl = fn.brTables[static_cast<size_t>(ins.imm)];
        ControlFrame &defFrame = targetFrame(tbl.defaultTarget);
        auto arity = branchArity(defFrame);
        auto vals = popN(arity, loc);
        auto stateArgs = packStateArgs(vals);

        SmallVector<int32_t> caseVals;
        SmallVector<Block *> caseDests;
        SmallVector<ValueRange> caseOperands;
        for (size_t i = 0; i < tbl.targets.size(); ++i) {
          ControlFrame &tf = targetFrame(tbl.targets[i]);
          if (tf.kind != FrameKind::Loop)
            tf.branchReachable = true;
          caseVals.push_back(static_cast<int32_t>(i));
          caseDests.push_back(tf.branchBlock);
          caseOperands.push_back(stateArgs);
        }
        if (defFrame.kind != FrameKind::Loop)
          defFrame.branchReachable = true;
        cf::SwitchOp::create(b, loc, idx, defFrame.branchBlock, stateArgs,
                             caseVals, caseDests, caseOperands);
        frames.back().unreachable = true;
        break;
      }
      case op::Return: {
        ControlFrame &rf = frames.front();
        auto vals = popN(rf.resultTypes, loc);
        cf::BranchOp::create(b, loc, rf.exitBlock, packStateArgs(vals));
        rf.branchReachable = true;
        frames.back().unreachable = true;
        break;
      }
      case op::Call:
      case op::ReturnCall: {
        uint32_t calleeIdx = static_cast<uint32_t>(ins.imm);
        const FuncType *cft = mod.funcType(calleeIdx);
        if (!cft)
          return llvm::createStringError(llvm::inconvertibleErrorCode(), "invalid call target");
        SmallVector<Type> pTys, rTys;
        for (ValType p : cft->params) pTys.push_back(toMLIRType(b, p));
        for (ValType r : cft->results) rTys.push_back(toMLIRType(b, r));
        auto args = popN(pTys, loc);
        std::string cname = sanitizeWasmSymbol(mod.funcDisplayName(calleeIdx), calleeIdx);
        auto call = kraftwerk::wasmir::CallOp::create(
            b, loc, memTy, rTys, curMem, b.getStringAttr(cname),
            b.getI32IntegerAttr(calleeIdx), args);
        curMem = call.getNewMem();
        if (ins.opcode == op::ReturnCall) {
          ControlFrame &rf = frames.front();
          SmallVector<Value> rvals(call.getResults().begin(), call.getResults().end());
          cf::BranchOp::create(b, loc, rf.exitBlock, packStateArgs(rvals));
          rf.branchReachable = true;
          frames.back().unreachable = true;
        } else {
          for (Value r : call.getResults()) pushVal(r);
        }
        break;
      }
      case op::CallIndirect:
      case op::ReturnCallIndirect: {
        uint32_t tidx = static_cast<uint32_t>(ins.imm);
        uint32_t tblIdx = static_cast<uint32_t>(ins.imm2);
        if (tidx >= mod.types.size())
          return llvm::createStringError(llvm::inconvertibleErrorCode(), "invalid call_indirect type");
        const FuncType &cft = mod.types[tidx];
        Value elemIdx = popVal(b.getI32Type(), loc);
        SmallVector<Type> pTys, rTys;
        for (ValType p : cft.params) pTys.push_back(toMLIRType(b, p));
        for (ValType r : cft.results) rTys.push_back(toMLIRType(b, r));
        auto args = popN(pTys, loc);
        auto call = kraftwerk::wasmir::CallIndirectOp::create(
            b, loc, memTy, rTys, curMem, elemIdx,
            b.getI32IntegerAttr(tidx), b.getI32IntegerAttr(tblIdx), args);
        curMem = call.getNewMem();
        if (ins.opcode == op::ReturnCallIndirect) {
          ControlFrame &rf = frames.front();
          SmallVector<Value> rvals(call.getResults().begin(), call.getResults().end());
          cf::BranchOp::create(b, loc, rf.exitBlock, packStateArgs(rvals));
          rf.branchReachable = true;
          frames.back().unreachable = true;
        } else {
          for (Value r : call.getResults()) pushVal(r);
        }
        break;
      }
      case op::Drop:
        (void)popAny(loc);
        break;
      case op::Select:
      case op::SelectT: {
        Value cond = popVal(b.getI32Type(), loc);
        Value v2 = popAny(loc);
        Value v1 = popVal(v2.getType(), loc);
        Value zero = arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(0));
        Value isTrue = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::ne, cond, zero);
        pushVal(arith::SelectOp::create(b, loc, isTrue, v1, v2));
        break;
      }
      case op::LocalGet: {
        uint32_t idx = static_cast<uint32_t>(ins.imm);
        pushVal(idx < locals.size() ? locals[idx] : zeroValue(b, loc, b.getI32Type()));
        break;
      }
      case op::LocalSet: {
        uint32_t idx = static_cast<uint32_t>(ins.imm);
        Type ty = idx < localTypes.size() ? localTypes[idx] : b.getI32Type();
        Value v = popVal(ty, loc);
        if (idx < locals.size())
          locals[idx] = v;
        break;
      }
      case op::LocalTee: {
        uint32_t idx = static_cast<uint32_t>(ins.imm);
        Type ty = idx < localTypes.size() ? localTypes[idx] : b.getI32Type();
        Value v = popVal(ty, loc);
        if (idx < locals.size())
          locals[idx] = v;
        pushVal(v);
        break;
      }
      case op::GlobalGet: {
        uint32_t gidx = static_cast<uint32_t>(ins.imm);
        ValType vt = mod.globalValType(gidx).value_or(ValType::I32);
        pushVal(GlobalGetOp::create(b, loc, toMLIRType(b, vt), curMem,
                                    b.getI32IntegerAttr(gidx)));
        break;
      }
      case op::GlobalSet: {
        uint32_t gidx = static_cast<uint32_t>(ins.imm);
        ValType vt = mod.globalValType(gidx).value_or(ValType::I32);
        Value v = popVal(toMLIRType(b, vt), loc);
        curMem = GlobalSetOp::create(b, loc, memTy, curMem,
                                     b.getI32IntegerAttr(gidx), v);
        break;
      }
      case op::TableGet: {
        Value idx = popVal(b.getI32Type(), loc);
        pushVal(TableGetOp::create(b, loc, FuncRefType::get(b.getContext()),
                                   curMem, idx, b.getI32IntegerAttr(ins.imm)));
        break;
      }
      case op::TableSet: {
        Value v = popAny(loc);
        Value idx = popVal(b.getI32Type(), loc);
        curMem = TableSetOp::create(b, loc, memTy, curMem, idx, v,
                                    b.getI32IntegerAttr(ins.imm));
        break;
      }
      case op::RefNull:
        pushVal(RefNullOp::create(b, loc, toMLIRType(b, static_cast<ValType>(ins.imm))));
        break;
      case op::RefFunc:
        pushVal(RefFuncOp::create(b, loc, FuncRefType::get(b.getContext()),
                                  b.getI32IntegerAttr(ins.imm)));
        break;
      case op::RefIsNull: {
        Value v = popAny(loc);
        pushVal(RefIsNullOp::create(b, loc, b.getI32Type(), v));
        break;
      }
      case op::RefEq: {
        Value r = popAny(loc);
        Value l = popVal(r.getType(), loc);
        pushVal(RefEqOp::create(b, loc, b.getI32Type(), l, r));
        break;
      }
      case op::RefAsNonNull: {
        Value v = popAny(loc);
        pushVal(v);
        break;
      }

      // Loads
      case op::I32Load: case op::I64Load: case op::F32Load: case op::F64Load:
      case op::I32Load8S: case op::I32Load8U: case op::I32Load16S: case op::I32Load16U:
      case op::I64Load8S: case op::I64Load8U: case op::I64Load16S: case op::I64Load16U:
      case op::I64Load32S: case op::I64Load32U: {
        Value addr = popVal(b.getI32Type(), loc);
        Type resTy = b.getI32Type();
        int32_t width = 32;
        bool isSigned = false;
        switch (ins.opcode) {
        case op::I32Load: resTy = b.getI32Type(); width = 32; break;
        case op::I64Load: resTy = b.getI64Type(); width = 64; break;
        case op::F32Load: resTy = b.getF32Type(); width = 32; break;
        case op::F64Load: resTy = b.getF64Type(); width = 64; break;
        case op::I32Load8S: resTy = b.getI32Type(); width = 8; isSigned = true; break;
        case op::I32Load8U: resTy = b.getI32Type(); width = 8; isSigned = false; break;
        case op::I32Load16S: resTy = b.getI32Type(); width = 16; isSigned = true; break;
        case op::I32Load16U: resTy = b.getI32Type(); width = 16; isSigned = false; break;
        case op::I64Load8S: resTy = b.getI64Type(); width = 8; isSigned = true; break;
        case op::I64Load8U: resTy = b.getI64Type(); width = 8; isSigned = false; break;
        case op::I64Load16S: resTy = b.getI64Type(); width = 16; isSigned = true; break;
        case op::I64Load16U: resTy = b.getI64Type(); width = 16; isSigned = false; break;
        case op::I64Load32S: resTy = b.getI64Type(); width = 32; isSigned = true; break;
        case op::I64Load32U: resTy = b.getI64Type(); width = 32; isSigned = false; break;
        }
        pushVal(LoadOp::create(b, loc, resTy, curMem, addr,
                               b.getI32IntegerAttr(ins.memIdx()),
                               b.getI64IntegerAttr(ins.imm),
                               b.getI32IntegerAttr(width),
                               b.getBoolAttr(isSigned)));
        break;
      }

      // Stores
      case op::I32Store: case op::I64Store: case op::F32Store: case op::F64Store:
      case op::I32Store8: case op::I32Store16:
      case op::I64Store8: case op::I64Store16: case op::I64Store32: {
        Type valTy = b.getI32Type();
        int32_t width = 32;
        switch (ins.opcode) {
        case op::I32Store: valTy = b.getI32Type(); width = 32; break;
        case op::I64Store: valTy = b.getI64Type(); width = 64; break;
        case op::F32Store: valTy = b.getF32Type(); width = 32; break;
        case op::F64Store: valTy = b.getF64Type(); width = 64; break;
        case op::I32Store8: valTy = b.getI32Type(); width = 8; break;
        case op::I32Store16: valTy = b.getI32Type(); width = 16; break;
        case op::I64Store8: valTy = b.getI64Type(); width = 8; break;
        case op::I64Store16: valTy = b.getI64Type(); width = 16; break;
        case op::I64Store32: valTy = b.getI64Type(); width = 32; break;
        }
        Value val = popVal(valTy, loc);
        Value addr = popVal(b.getI32Type(), loc);
        curMem = StoreOp::create(b, loc, memTy, curMem, addr, val,
                                 b.getI32IntegerAttr(ins.memIdx()),
                                 b.getI64IntegerAttr(ins.imm),
                                 b.getI32IntegerAttr(width));
        break;
      }

      case op::MemorySize:
        pushVal(MemorySizeOp::create(b, loc, b.getI32Type(), curMem,
                                     b.getI32IntegerAttr(ins.imm)));
        break;
      case op::MemoryGrow: {
        Value delta = popVal(b.getI32Type(), loc);
        auto mg = MemoryGrowOp::create(b, loc, b.getI32Type(), memTy, curMem,
                                       delta, b.getI32IntegerAttr(ins.imm));
        curMem = mg.getNewMem();
        pushVal(mg.getOldPages());
        break;
      }
      case op::MemoryCopy: {
        Value len = popVal(b.getI32Type(), loc);
        Value src = popVal(b.getI32Type(), loc);
        Value dst = popVal(b.getI32Type(), loc);
        curMem = MemoryCopyOp::create(b, loc, memTy, curMem, dst, src, len,
                                      b.getI32IntegerAttr(ins.imm),
                                      b.getI32IntegerAttr(ins.imm2));
        break;
      }
      case op::MemoryFill: {
        Value len = popVal(b.getI32Type(), loc);
        Value val = popVal(b.getI32Type(), loc);
        Value dst = popVal(b.getI32Type(), loc);
        curMem = MemoryFillOp::create(b, loc, memTy, curMem, dst, val, len,
                                      b.getI32IntegerAttr(ins.imm));
        break;
      }
      case op::MemoryInit: {
        Value len = popVal(b.getI32Type(), loc);
        Value src = popVal(b.getI32Type(), loc);
        Value dst = popVal(b.getI32Type(), loc);
        curMem = MemoryInitOp::create(b, loc, memTy, curMem, dst, src, len,
                                      b.getI32IntegerAttr(ins.imm),
                                      b.getI32IntegerAttr(ins.imm2));
        break;
      }
      case op::DataDrop:
        curMem = DataDropOp::create(b, loc, memTy, curMem,
                                    b.getI32IntegerAttr(ins.imm));
        break;
      case op::TableInit: {
        Value len = popVal(b.getI32Type(), loc);
        Value src = popVal(b.getI32Type(), loc);
        Value dst = popVal(b.getI32Type(), loc);
        curMem = TableInitOp::create(b, loc, memTy, curMem, dst, src, len,
                                     b.getI32IntegerAttr(ins.imm),
                                     b.getI32IntegerAttr(ins.imm2));
        break;
      }
      case op::ElemDrop:
        curMem = ElemDropOp::create(b, loc, memTy, curMem,
                                    b.getI32IntegerAttr(ins.imm));
        break;
      case op::TableCopy: {
        Value len = popVal(b.getI32Type(), loc);
        Value src = popVal(b.getI32Type(), loc);
        Value dst = popVal(b.getI32Type(), loc);
        curMem = TableCopyOp::create(b, loc, memTy, curMem, dst, src, len,
                                     b.getI32IntegerAttr(ins.imm),
                                     b.getI32IntegerAttr(ins.imm2));
        break;
      }
      case op::TableGrow: {
        Value delta = popVal(b.getI32Type(), loc);
        Value initVal = popAny(loc);
        auto tg = TableGrowOp::create(b, loc, b.getI32Type(), memTy, curMem,
                                      initVal, delta,
                                      b.getI32IntegerAttr(ins.imm));
        curMem = tg.getNewMem();
        pushVal(tg.getOldSize());
        break;
      }
      case op::TableSize:
        pushVal(TableSizeOp::create(b, loc, b.getI32Type(), curMem,
                                    b.getI32IntegerAttr(ins.imm)));
        break;
      case op::TableFill: {
        Value len = popVal(b.getI32Type(), loc);
        Value val = popAny(loc);
        Value dst = popVal(b.getI32Type(), loc);
        curMem = TableFillOp::create(b, loc, memTy, curMem, dst, val, len,
                                     b.getI32IntegerAttr(ins.imm));
        break;
      }

      // Constants
      case op::I32Const:
        pushVal(arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(static_cast<int32_t>(ins.imm))));
        break;
      case op::I64Const:
        pushVal(arith::ConstantOp::create(b, loc, b.getI64IntegerAttr(ins.imm)));
        break;
      case op::F32Const: {
        llvm::APFloat af(llvm::APFloat::IEEEsingle(), llvm::APInt(32, static_cast<uint32_t>(ins.imm)));
        pushVal(arith::ConstantOp::create(b, loc, b.getFloatAttr(b.getF32Type(), af)));
        break;
      }
      case op::F64Const: {
        llvm::APFloat af(llvm::APFloat::IEEEdouble(), llvm::APInt(64, static_cast<uint64_t>(ins.imm)));
        pushVal(arith::ConstantOp::create(b, loc, b.getFloatAttr(b.getF64Type(), af)));
        break;
      }

      // Integer comparisons (result is i32 0/1)
      case op::I32Eqz: case op::I64Eqz: {
        Type ty = ins.opcode == op::I32Eqz ? b.getI32Type() : b.getI64Type();
        Value a = popVal(ty, loc);
        Value z = arith::ConstantOp::create(b, loc, b.getIntegerAttr(ty, 0));
        Value c = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::eq, a, z);
        pushVal(arith::ExtUIOp::create(b, loc, b.getI32Type(), c));
        break;
      }
      case op::I32Eq: case op::I32Ne: case op::I32LtS: case op::I32LtU:
      case op::I32GtS: case op::I32GtU: case op::I32LeS: case op::I32LeU:
      case op::I32GeS: case op::I32GeU:
      case op::I64Eq: case op::I64Ne: case op::I64LtS: case op::I64LtU:
      case op::I64GtS: case op::I64GtU: case op::I64LeS: case op::I64LeU:
      case op::I64GeS: case op::I64GeU: {
        bool is64 = ins.opcode >= op::I64Eq;
        Type ty = is64 ? b.getI64Type() : b.getI32Type();
        uint16_t rel = ins.opcode - (is64 ? op::I64Eq : op::I32Eq);
        static const arith::CmpIPredicate preds[] = {
            arith::CmpIPredicate::eq,  arith::CmpIPredicate::ne,
            arith::CmpIPredicate::slt, arith::CmpIPredicate::ult,
            arith::CmpIPredicate::sgt, arith::CmpIPredicate::ugt,
            arith::CmpIPredicate::sle, arith::CmpIPredicate::ule,
            arith::CmpIPredicate::sge, arith::CmpIPredicate::uge,
        };
        Value rhs = popVal(ty, loc), lhs = popVal(ty, loc);
        Value c = arith::CmpIOp::create(b, loc, preds[rel], lhs, rhs);
        pushVal(arith::ExtUIOp::create(b, loc, b.getI32Type(), c));
        break;
      }

      // Float comparisons (ordered, except ne which is unordered-or-ne)
      case op::F32Eq: case op::F32Ne: case op::F32Lt: case op::F32Gt: case op::F32Le: case op::F32Ge:
      case op::F64Eq: case op::F64Ne: case op::F64Lt: case op::F64Gt: case op::F64Le: case op::F64Ge: {
        bool is64 = ins.opcode >= op::F64Eq;
        Type ty = is64 ? b.getF64Type() : b.getF32Type();
        uint16_t rel = ins.opcode - (is64 ? op::F64Eq : op::F32Eq);
        static const arith::CmpFPredicate preds[] = {
            arith::CmpFPredicate::OEQ, arith::CmpFPredicate::UNE,
            arith::CmpFPredicate::OLT, arith::CmpFPredicate::OGT,
            arith::CmpFPredicate::OLE, arith::CmpFPredicate::OGE,
        };
        Value rhs = popVal(ty, loc), lhs = popVal(ty, loc);
        Value c = arith::CmpFOp::create(b, loc, preds[rel], lhs, rhs);
        pushVal(arith::ExtUIOp::create(b, loc, b.getI32Type(), c));
        break;
      }

      // Integer unary & binary ops
      case op::I32Clz: case op::I64Clz: {
        Type ty = ins.opcode == op::I32Clz ? b.getI32Type() : b.getI64Type();
        pushVal(math::CountLeadingZerosOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::I32Ctz: case op::I64Ctz: {
        Type ty = ins.opcode == op::I32Ctz ? b.getI32Type() : b.getI64Type();
        pushVal(math::CountTrailingZerosOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::I32Popcnt: case op::I64Popcnt: {
        Type ty = ins.opcode == op::I32Popcnt ? b.getI32Type() : b.getI64Type();
        pushVal(math::CtPopOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::I32Add: case op::I64Add: {
        Type ty = ins.opcode == op::I32Add ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::AddIOp::create(b, loc, l, r));
        break;
      }
      case op::I32Sub: case op::I64Sub: {
        Type ty = ins.opcode == op::I32Sub ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::SubIOp::create(b, loc, l, r));
        break;
      }
      case op::I32Mul: case op::I64Mul: {
        Type ty = ins.opcode == op::I32Mul ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::MulIOp::create(b, loc, l, r));
        break;
      }
      case op::I32DivS: case op::I64DivS: {
        Type ty = ins.opcode == op::I32DivS ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(DivSOp::create(b, loc, ty, l, r));
        break;
      }
      case op::I32DivU: case op::I64DivU: {
        Type ty = ins.opcode == op::I32DivU ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(DivUOp::create(b, loc, ty, l, r));
        break;
      }
      case op::I32RemS: case op::I64RemS: {
        Type ty = ins.opcode == op::I32RemS ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(RemSOp::create(b, loc, ty, l, r));
        break;
      }
      case op::I32RemU: case op::I64RemU: {
        Type ty = ins.opcode == op::I32RemU ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(RemUOp::create(b, loc, ty, l, r));
        break;
      }
      case op::I32And: case op::I64And: {
        Type ty = ins.opcode == op::I32And ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::AndIOp::create(b, loc, l, r));
        break;
      }
      case op::I32Or: case op::I64Or: {
        Type ty = ins.opcode == op::I32Or ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::OrIOp::create(b, loc, l, r));
        break;
      }
      case op::I32Xor: case op::I64Xor: {
        Type ty = ins.opcode == op::I32Xor ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::XOrIOp::create(b, loc, l, r));
        break;
      }
      case op::I32Shl: case op::I64Shl: {
        Type ty = ins.opcode == op::I32Shl ? b.getI32Type() : b.getI64Type();
        Value r = maskShiftCount(b, loc, popVal(ty, loc), ty);
        Value l = popVal(ty, loc);
        pushVal(arith::ShLIOp::create(b, loc, l, r));
        break;
      }
      case op::I32ShrS: case op::I64ShrS: {
        Type ty = ins.opcode == op::I32ShrS ? b.getI32Type() : b.getI64Type();
        Value r = maskShiftCount(b, loc, popVal(ty, loc), ty);
        Value l = popVal(ty, loc);
        pushVal(arith::ShRSIOp::create(b, loc, l, r));
        break;
      }
      case op::I32ShrU: case op::I64ShrU: {
        Type ty = ins.opcode == op::I32ShrU ? b.getI32Type() : b.getI64Type();
        Value r = maskShiftCount(b, loc, popVal(ty, loc), ty);
        Value l = popVal(ty, loc);
        pushVal(arith::ShRUIOp::create(b, loc, l, r));
        break;
      }
      case op::I32Rotl: case op::I64Rotl: {
        Type ty = ins.opcode == op::I32Rotl ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(RotlOp::create(b, loc, ty, l, r));
        break;
      }
      case op::I32Rotr: case op::I64Rotr: {
        Type ty = ins.opcode == op::I32Rotr ? b.getI32Type() : b.getI64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(RotrOp::create(b, loc, ty, l, r));
        break;
      }

      // Float unary & binary ops
      case op::F32Abs: case op::F64Abs: {
        Type ty = ins.opcode == op::F32Abs ? b.getF32Type() : b.getF64Type();
        pushVal(math::AbsFOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::F32Neg: case op::F64Neg: {
        Type ty = ins.opcode == op::F32Neg ? b.getF32Type() : b.getF64Type();
        pushVal(arith::NegFOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::F32Ceil: case op::F64Ceil: {
        Type ty = ins.opcode == op::F32Ceil ? b.getF32Type() : b.getF64Type();
        pushVal(math::CeilOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::F32Floor: case op::F64Floor: {
        Type ty = ins.opcode == op::F32Floor ? b.getF32Type() : b.getF64Type();
        pushVal(math::FloorOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::F32Trunc: case op::F64Trunc: {
        Type ty = ins.opcode == op::F32Trunc ? b.getF32Type() : b.getF64Type();
        pushVal(math::TruncOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::F32Nearest: case op::F64Nearest: {
        Type ty = ins.opcode == op::F32Nearest ? b.getF32Type() : b.getF64Type();
        pushVal(math::RoundEvenOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::F32Sqrt: case op::F64Sqrt: {
        Type ty = ins.opcode == op::F32Sqrt ? b.getF32Type() : b.getF64Type();
        pushVal(math::SqrtOp::create(b, loc, popVal(ty, loc)));
        break;
      }
      case op::F32Add: case op::F64Add: {
        Type ty = ins.opcode == op::F32Add ? b.getF32Type() : b.getF64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::AddFOp::create(b, loc, l, r));
        break;
      }
      case op::F32Sub: case op::F64Sub: {
        Type ty = ins.opcode == op::F32Sub ? b.getF32Type() : b.getF64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::SubFOp::create(b, loc, l, r));
        break;
      }
      case op::F32Mul: case op::F64Mul: {
        Type ty = ins.opcode == op::F32Mul ? b.getF32Type() : b.getF64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::MulFOp::create(b, loc, l, r));
        break;
      }
      case op::F32Div: case op::F64Div: {
        Type ty = ins.opcode == op::F32Div ? b.getF32Type() : b.getF64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(arith::DivFOp::create(b, loc, l, r));
        break;
      }
      case op::F32Min: case op::F64Min: {
        Type ty = ins.opcode == op::F32Min ? b.getF32Type() : b.getF64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(FMinOp::create(b, loc, ty, l, r));
        break;
      }
      case op::F32Max: case op::F64Max: {
        Type ty = ins.opcode == op::F32Max ? b.getF32Type() : b.getF64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(FMaxOp::create(b, loc, ty, l, r));
        break;
      }
      case op::F32Copysign: case op::F64Copysign: {
        Type ty = ins.opcode == op::F32Copysign ? b.getF32Type() : b.getF64Type();
        Value r = popVal(ty, loc), l = popVal(ty, loc);
        pushVal(math::CopySignOp::create(b, loc, l, r));
        break;
      }

      // Conversions & sign extensions
      case op::I32WrapI64:
        pushVal(arith::TruncIOp::create(b, loc, b.getI32Type(), popVal(b.getI64Type(), loc)));
        break;
      case op::I64ExtendI32S:
        pushVal(arith::ExtSIOp::create(b, loc, b.getI64Type(), popVal(b.getI32Type(), loc)));
        break;
      case op::I64ExtendI32U:
        pushVal(arith::ExtUIOp::create(b, loc, b.getI64Type(), popVal(b.getI32Type(), loc)));
        break;
      case op::I32Extend8S: {
        Value t = arith::TruncIOp::create(b, loc, b.getI8Type(), popVal(b.getI32Type(), loc));
        pushVal(arith::ExtSIOp::create(b, loc, b.getI32Type(), t));
        break;
      }
      case op::I32Extend16S: {
        Value t = arith::TruncIOp::create(b, loc, b.getI16Type(), popVal(b.getI32Type(), loc));
        pushVal(arith::ExtSIOp::create(b, loc, b.getI32Type(), t));
        break;
      }
      case op::I64Extend8S: {
        Value t = arith::TruncIOp::create(b, loc, b.getI8Type(), popVal(b.getI64Type(), loc));
        pushVal(arith::ExtSIOp::create(b, loc, b.getI64Type(), t));
        break;
      }
      case op::I64Extend16S: {
        Value t = arith::TruncIOp::create(b, loc, b.getI16Type(), popVal(b.getI64Type(), loc));
        pushVal(arith::ExtSIOp::create(b, loc, b.getI64Type(), t));
        break;
      }
      case op::I64Extend32S: {
        Value t = arith::TruncIOp::create(b, loc, b.getI32Type(), popVal(b.getI64Type(), loc));
        pushVal(arith::ExtSIOp::create(b, loc, b.getI64Type(), t));
        break;
      }
      case op::I32TruncF32S: case op::I32TruncF32U:
      case op::I32TruncF64S: case op::I32TruncF64U:
      case op::I64TruncF32S: case op::I64TruncF32U:
      case op::I64TruncF64S: case op::I64TruncF64U:
      case op::I32TruncSatF32S: case op::I32TruncSatF32U:
      case op::I32TruncSatF64S: case op::I32TruncSatF64U:
      case op::I64TruncSatF32S: case op::I64TruncSatF32U:
      case op::I64TruncSatF64S: case op::I64TruncSatF64U: {
        bool sat = (ins.opcode & 0xFF00) == op::PrefixFC;
        uint16_t k = sat ? (ins.opcode & 0xFF) : (ins.opcode - op::I32TruncF32S);
        // Core order: I32F32S(0), I32F32U(1), I32F64S(2), I32F64U(3),
        //             [skip I64ExtendI32S(4), I64ExtendI32U(5)],
        //             I64F32S(6), I64F32U(7), I64F64S(8), I64F64U(9)
        if (!sat && k >= 6) k -= 2;
        bool dst64 = k >= 4;
        bool src64 = (k % 4) >= 2;
        bool isSigned = (k % 2) == 0;
        Type srcTy = src64 ? b.getF64Type() : b.getF32Type();
        Type dstTy = dst64 ? b.getI64Type() : b.getI32Type();
        pushVal(TruncOp::create(b, loc, dstTy, popVal(srcTy, loc),
                                b.getBoolAttr(isSigned), b.getBoolAttr(sat)));
        break;
      }
      case op::F32ConvertI32S:
        pushVal(arith::SIToFPOp::create(b, loc, b.getF32Type(), popVal(b.getI32Type(), loc)));
        break;
      case op::F32ConvertI32U:
        pushVal(arith::UIToFPOp::create(b, loc, b.getF32Type(), popVal(b.getI32Type(), loc)));
        break;
      case op::F32ConvertI64S:
        pushVal(arith::SIToFPOp::create(b, loc, b.getF32Type(), popVal(b.getI64Type(), loc)));
        break;
      case op::F32ConvertI64U:
        pushVal(arith::UIToFPOp::create(b, loc, b.getF32Type(), popVal(b.getI64Type(), loc)));
        break;
      case op::F32DemoteF64:
        pushVal(arith::TruncFOp::create(b, loc, b.getF32Type(), popVal(b.getF64Type(), loc)));
        break;
      case op::F64ConvertI32S:
        pushVal(arith::SIToFPOp::create(b, loc, b.getF64Type(), popVal(b.getI32Type(), loc)));
        break;
      case op::F64ConvertI32U:
        pushVal(arith::UIToFPOp::create(b, loc, b.getF64Type(), popVal(b.getI32Type(), loc)));
        break;
      case op::F64ConvertI64S:
        pushVal(arith::SIToFPOp::create(b, loc, b.getF64Type(), popVal(b.getI64Type(), loc)));
        break;
      case op::F64ConvertI64U:
        pushVal(arith::UIToFPOp::create(b, loc, b.getF64Type(), popVal(b.getI64Type(), loc)));
        break;
      case op::F64PromoteF32:
        pushVal(arith::ExtFOp::create(b, loc, b.getF64Type(), popVal(b.getF32Type(), loc)));
        break;
      case op::I32ReinterpretF32:
        pushVal(arith::BitcastOp::create(b, loc, b.getI32Type(), popVal(b.getF32Type(), loc)));
        break;
      case op::I64ReinterpretF64:
        pushVal(arith::BitcastOp::create(b, loc, b.getI64Type(), popVal(b.getF64Type(), loc)));
        break;
      case op::F32ReinterpretI32:
        pushVal(arith::BitcastOp::create(b, loc, b.getF32Type(), popVal(b.getI32Type(), loc)));
        break;
      case op::F64ReinterpretI64:
        pushVal(arith::BitcastOp::create(b, loc, b.getF64Type(), popVal(b.getI64Type(), loc)));
        break;

      default:
        if ((ins.opcode & 0xFF00u) == op::PrefixFD ||
            (ins.opcode & 0xFFFF00u) == op::PrefixFDRelaxed) {
          if (liftSimd(ins, loc))
            break;
        } else if ((ins.opcode & 0xFF00u) == op::PrefixFE) {
          if (liftAtomic(ins, loc))
            break;
        }
        return llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            llvm::formatv("unsupported opcode 0x{0:x} during lifting at 0x{1:x}",
                          ins.opcode, ins.offset)
                .str());
      }
    }
    return llvm::Error::success();
  }
};

/// Removes dead/redundant block arguments and folds trivial single-predecessor
/// arguments across a lifted function.
void pruneBlockArgs(func::FuncOp f) {
  bool changed = true;
  while (changed) {
    changed = false;
    for (Block &blk : llvm::drop_begin(f.getBlocks())) {
      // Remove arguments that have no uses (or only feed themselves back on a
      // loop backedge).
      for (int i = static_cast<int>(blk.getNumArguments()) - 1; i >= 0; --i) {
        BlockArgument arg = blk.getArgument(i);
        bool dead = arg.use_empty();
        // Also check if all incoming operands on every predecessor are identical
        // (ignoring self-loops).
        Value sameVal;
        bool allSame = !blk.hasNoPredecessors();
        if (!dead && allSame) {
          for (auto it = blk.pred_begin(); it != blk.pred_end(); ++it) {
            auto br = dyn_cast<BranchOpInterface>((*it)->getTerminator());
            if (!br) { allSame = false; break; }
            for (unsigned si = 0; si < br->getNumSuccessors(); ++si) {
              if (br->getSuccessor(si) != &blk) continue;
              auto ops = br.getSuccessorOperands(si);
              Value v = ops[i];
              if (v == arg) continue;
              if (!sameVal) sameVal = v;
              else if (sameVal != v) { allSame = false; break; }
            }
            if (!allSame) break;
          }
        }
        if (!dead && allSame && sameVal) {
          arg.replaceAllUsesWith(sameVal);
          dead = true;
        }
        if (dead) {
          SmallPtrSet<Block *, 8> seenPreds;
          for (auto it = blk.pred_begin(); it != blk.pred_end(); ++it) {
            if (!seenPreds.insert(*it).second)
              continue;
            if (auto br = dyn_cast<BranchOpInterface>((*it)->getTerminator())) {
              for (unsigned si = 0; si < br->getNumSuccessors(); ++si) {
                if (br->getSuccessor(si) == &blk)
                  br.getSuccessorOperands(si).erase(i);
              }
            }
          }
          blk.eraseArgument(i);
          changed = true;
        }
      }
    }
  }
}

llvm::Error liftOneInto(ModuleOp mlirMod, const Module &mod, uint32_t funcIdx) {
  const FuncBody *fn = mod.funcBody(funcIdx);
  const FuncType *ft = mod.funcType(funcIdx);
  if (!fn || !ft)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot lift imported or invalid function");
  OpBuilder b = OpBuilder::atBlockEnd(mlirMod.getBody());
  Type memTy = MemType::get(mlirMod.getContext());
  SmallVector<Type> inputs{memTy}, results{memTy};
  for (ValType p : ft->params) inputs.push_back(toMLIRType(b, p));
  for (ValType r : ft->results) results.push_back(toMLIRType(b, r));

  std::string sym = sanitizeWasmSymbol(mod.funcDisplayName(funcIdx), funcIdx);
  auto fop = func::FuncOp::create(
      b, NameLoc::get(b.getStringAttr(llvm::formatv("0x{0:x}", fn->fileOffset).str())),
      sym, b.getFunctionType(inputs, results));
  fop->setAttr("wasm.func_idx", b.getI32IntegerAttr(funcIdx));

  FuncLifter lifter(mod, funcIdx, *fn, *ft, b, fop);
  if (auto err = lifter.lift())
    return err;
  return llvm::Error::success();
}

} // namespace

void kraftwerk::wasm::simplifyWasmIR(ModuleOp mlirMod) {
  for (auto f : mlirMod.getOps<func::FuncOp>())
    if (!f.isDeclaration())
      pruneBlockArgs(f);
  PassManager pm(mlirMod.getContext());
  pm.addPass(createCanonicalizerPass());
  pm.addPass(createCSEPass());
  (void)pm.run(mlirMod);
  for (auto f : mlirMod.getOps<func::FuncOp>())
    if (!f.isDeclaration())
      pruneBlockArgs(f);
  PassManager pm2(mlirMod.getContext());
  pm2.addPass(createCanonicalizerPass());
  pm2.addPass(createCSEPass());
  (void)pm2.run(mlirMod);
}

llvm::Expected<OwningOpRef<ModuleOp>>
kraftwerk::wasm::liftFunction(MLIRContext &ctx, const Module &mod,
                              uint32_t funcIdx, const LiftOptions &opts) {
  registerWasmDialects(ctx);
  OwningOpRef<ModuleOp> mlirMod = ModuleOp::create(UnknownLoc::get(&ctx));
  if (auto err = liftOneInto(*mlirMod, mod, funcIdx))
    return std::move(err);
  if (failed(verify(*mlirMod)))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "lifted Wasm MLIR failed verification");
  if (opts.cleanup)
    simplifyWasmIR(*mlirMod);
  return mlirMod;
}

llvm::Expected<OwningOpRef<ModuleOp>>
kraftwerk::wasm::liftModule(MLIRContext &ctx, const Module &mod,
                            const LiftOptions &opts) {
  registerWasmDialects(ctx);
  OwningOpRef<ModuleOp> mlirMod = ModuleOp::create(UnknownLoc::get(&ctx));
  for (const FuncBody &fn : mod.functions) {
    if (auto err = liftOneInto(*mlirMod, mod, fn.funcIdx))
      return std::move(err);
  }
  if (failed(verify(*mlirMod)))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "lifted Wasm module MLIR failed verification");
  if (opts.cleanup)
    simplifyWasmIR(*mlirMod);
  return mlirMod;
}
