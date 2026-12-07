//===- Lifter.cpp - eBPF (RFC 9669) front end -----------------------------===//

#include "kraftwerk/Target/BPF/Lifter.h"
#include "kraftwerk/Target/BPF/Decoder.h"
#include "kraftwerk/Target/BPF/Helpers.h"

#include "kraftwerk/Dialect/Mach/MachOps.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"

#include <limits>
#include <map>

using namespace mlir;
using namespace kraftwerk;
using namespace kraftwerk::bpf;
using common::Terminator;

namespace {

class BpfFrontEnd : public common::FrontEnd {
public:
  explicit BpfFrontEnd(const BinaryImage &image) : img(image) {}

  const common::ArchInfo &arch() const override {
    return common::archInfo(common::Arch::BPF);
  }
  Decoded decode(uint64_t addr, common::InsnInfo &info, bool keep) override;
  Status lift(common::LiftContext &ctx, const common::InsnInfo &info,
              SmallVectorImpl<Value> &state, Terminator &term,
              std::string &err) override;
  void emitStateWrapper(ModuleOp module, func::FuncOp fn) override;

private:
  const BinaryImage &img;
  std::map<uint64_t, DecodedInsn> insts;
};

common::FrontEnd::Decoded BpfFrontEnd::decode(uint64_t addr,
                                              common::InsnInfo &info,
                                              bool keep) {
  DecodedInsn d = bpf::decode(img.bytesAt(addr), img.isBigEndian());
  if (!d.valid)
    return Decoded::Undecodable;
  using Flow = common::InsnInfo::Flow;
  info.length = d.length;
  if (d.isExit()) {
    info.flow = Flow::Return;
  } else if (d.isUncondJump()) {
    info.flow = Flow::Jump;
    info.target = d.branchTarget(addr);
  } else if (d.isCondJump()) {
    info.flow = Flow::CondJump;
    info.target = d.branchTarget(addr);
  } else if (d.isCall()) {
    info.isCall = true;
    if (d.isSubprogCall())
      info.target = d.branchTarget(addr);
  }
  if (!keep)
    return Decoded::Ok;
  std::string mn;
  info.text = bpf::format(d, addr, &mn);
  info.mnemonic = std::move(mn);
  insts.insert_or_assign(addr, d);
  return Decoded::Ok;
}

common::FrontEnd::Status BpfFrontEnd::lift(common::LiftContext &ctx,
                                           const common::InsnInfo &info,
                                           SmallVectorImpl<Value> &state,
                                           Terminator &term,
                                           std::string &err) {
  auto it = insts.find(info.addr);
  if (it == insts.end()) {
    err = "instruction not decoded";
    return Status::Failed;
  }
  const DecodedInsn &d = it->second;
  OpBuilder &b = ctx.builder();
  Location loc = ctx.locFor(info.addr);
  Type i64 = b.getI64Type();
  Type i32 = b.getI32Type();
  auto c64 = [&](uint64_t v) -> Value {
    return arith::ConstantIntOp::create(b, loc, i64, int64_t(v));
  };
  auto c32 = [&](uint32_t v) -> Value {
    return arith::ConstantIntOp::create(b, loc, i32, int32_t(v));
  };
  auto zext = [&](Value v) -> Value {
    return v.getType() == i64 ? v : arith::ExtUIOp::create(b, loc, i64, v);
  };
  auto sext = [&](Value v, Type dstTy) -> Value {
    return v.getType() == dstTy ? v : arith::ExtSIOp::create(b, loc, dstTy, v);
  };
  auto trunc = [&](Value v, unsigned bits) -> Value {
    Type ty = b.getIntegerType(bits);
    return v.getType() == ty ? v : arith::TruncIOp::create(b, loc, ty, v);
  };
  auto bswap = [&](Value v, unsigned bits) -> Value {
    Value x = trunc(v, bits);
    Value s = LLVM::ByteSwapOp::create(b, loc, x);
    return zext(s);
  };
  // RFC 9669 safe division/modulo: div-by-zero yields 0; signed INT_MIN / -1
  // wraps to INT_MIN and INT_MIN % -1 yields 0.
  auto safeDivMod = [&](Value lhs, Value rhs, bool isSigned, bool isMod,
                        bool is64) -> Value {
    Type ty = is64 ? i64 : i32;
    Value zero = arith::ConstantIntOp::create(b, loc, ty, 0);
    Value one = arith::ConstantIntOp::create(b, loc, ty, 1);
    Value isZero =
        arith::CmpIOp::create(b, loc, arith::CmpIPredicate::eq, rhs, zero);
    Value safeRhs = arith::SelectOp::create(b, loc, isZero, one, rhs);
    if (!isSigned) {
      Value q = isMod ? Value(arith::RemUIOp::create(b, loc, lhs, safeRhs))
                      : Value(arith::DivUIOp::create(b, loc, lhs, safeRhs));
      return arith::SelectOp::create(b, loc, isZero, zero, q);
    }
    int64_t minVal = is64 ? std::numeric_limits<int64_t>::min()
                          : int64_t(std::numeric_limits<int32_t>::min());
    Value minC = arith::ConstantIntOp::create(b, loc, ty, minVal);
    Value neg1 = arith::ConstantIntOp::create(b, loc, ty, -1);
    Value isMin =
        arith::CmpIOp::create(b, loc, arith::CmpIPredicate::eq, lhs, minC);
    Value isNeg1 =
        arith::CmpIOp::create(b, loc, arith::CmpIPredicate::eq, rhs, neg1);
    Value isOv = arith::AndIOp::create(b, loc, isMin, isNeg1);
    Value bad = arith::OrIOp::create(b, loc, isZero, isOv);
    Value safeRhs2 = arith::SelectOp::create(b, loc, bad, one, rhs);
    Value q = isMod ? Value(arith::RemSIOp::create(b, loc, lhs, safeRhs2))
                    : Value(arith::DivSIOp::create(b, loc, lhs, safeRhs2));
    Value ovResult = isMod ? zero : minC;
    Value res = arith::SelectOp::create(b, loc, isOv, ovResult, q);
    return arith::SelectOp::create(b, loc, isZero, zero, res);
  };

  if (d.isLddw()) {
    state[d.dst] = c64(d.imm64);
    return Status::Ok;
  }

  uint8_t c = d.cls();
  switch (c) {
  case ALU:
  case ALU64: {
    bool is64 = (c == ALU64);
    uint8_t o = d.op();
    if (o == END) {
      unsigned bits = unsigned(d.imm);
      bool wantSwap =
          is64 ? true : ((d.srcKind() == X) != img.isBigEndian());
      if (wantSwap)
        state[d.dst] = bswap(state[d.dst], bits);
      else
        state[d.dst] = zext(trunc(state[d.dst], bits));
      return Status::Ok;
    }
    if (o == NEG) {
      if (is64) {
        state[d.dst] = arith::SubIOp::create(b, loc, c64(0), state[d.dst]);
      } else {
        Value v = trunc(state[d.dst], 32);
        state[d.dst] = zext(arith::SubIOp::create(b, loc, c32(0), v));
      }
      return Status::Ok;
    }
    Value lhs = is64 ? state[d.dst] : trunc(state[d.dst], 32);
    Value rhs = d.srcKind() == X
                    ? (is64 ? state[d.src] : trunc(state[d.src], 32))
                    : (is64 ? c64(uint64_t(int64_t(d.imm)))
                            : c32(uint32_t(d.imm)));
    Value res;
    switch (o) {
    case ADD: res = arith::AddIOp::create(b, loc, lhs, rhs); break;
    case SUB: res = arith::SubIOp::create(b, loc, lhs, rhs); break;
    case MUL: res = arith::MulIOp::create(b, loc, lhs, rhs); break;
    case DIV:
      res = safeDivMod(lhs, rhs, d.offset == 1, /*isMod=*/false, is64);
      break;
    case MOD:
      res = safeDivMod(lhs, rhs, d.offset == 1, /*isMod=*/true, is64);
      break;
    case OR: res = arith::OrIOp::create(b, loc, lhs, rhs); break;
    case AND: res = arith::AndIOp::create(b, loc, lhs, rhs); break;
    case XOR: res = arith::XOrIOp::create(b, loc, lhs, rhs); break;
    case LSH: {
      Value mask = is64 ? c64(63) : c32(31);
      Value sh = arith::AndIOp::create(b, loc, rhs, mask);
      res = arith::ShLIOp::create(b, loc, lhs, sh);
      break;
    }
    case RSH: {
      Value mask = is64 ? c64(63) : c32(31);
      Value sh = arith::AndIOp::create(b, loc, rhs, mask);
      res = arith::ShRUIOp::create(b, loc, lhs, sh);
      break;
    }
    case ARSH: {
      Value mask = is64 ? c64(63) : c32(31);
      Value sh = arith::AndIOp::create(b, loc, rhs, mask);
      res = arith::ShRSIOp::create(b, loc, lhs, sh);
      break;
    }
    case MOV:
      if (d.offset == 8 || d.offset == 16 || d.offset == 32) {
        Value srcVal = d.srcKind() == X ? state[d.src]
                                        : c64(uint64_t(int64_t(d.imm)));
        Value narrow = trunc(srcVal, unsigned(d.offset));
        res = sext(narrow, is64 ? i64 : i32);
      } else {
        res = rhs;
      }
      break;
    default:
      return Status::NoSemantics;
    }
    state[d.dst] = is64 ? res : zext(res);
    return Status::Ok;
  }

  case LDX: {
    unsigned bits = d.memBytes() * 8;
    Value ea =
        d.offset == 0
            ? state[d.src]
            : Value(arith::AddIOp::create(
                  b, loc, state[d.src], c64(uint64_t(int64_t(d.offset)))));
    Value ld = mach::LoadOp::create(b, loc, b.getIntegerType(bits),
                                    state[kMem], ea);
    state[d.dst] = (d.mode() == MEMSX) ? sext(ld, i64) : zext(ld);
    return Status::Ok;
  }

  case ST:
  case STX: {
    Value ea =
        d.offset == 0
            ? state[d.dst]
            : Value(arith::AddIOp::create(
                  b, loc, state[d.dst], c64(uint64_t(int64_t(d.offset)))));
    unsigned bits = d.memBytes() * 8;
    if (c == ST || d.mode() == MEM) {
      Value val = c == ST ? trunc(c64(uint64_t(int64_t(d.imm))), bits)
                          : trunc(state[d.src], bits);
      state[kMem] =
          mach::StoreOp::create(b, loc, state[kMem].getType(), val, state[kMem], ea);
      return Status::Ok;
    }
    // STX | ATOMIC (32-bit or 64-bit)
    Type ty = b.getIntegerType(bits);
    Value oldVal = mach::LoadOp::create(b, loc, ty, state[kMem], ea);
    Value srcVal = trunc(state[d.src], bits);
    Value newVal;
    if (d.imm == ATOMIC_CMPXCHG) {
      Value cmpVal = trunc(state[0], bits);
      Value eq = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::eq,
                                       oldVal, cmpVal);
      newVal = arith::SelectOp::create(b, loc, eq, srcVal, oldVal);
      state[kMem] = mach::StoreOp::create(b, loc, state[kMem].getType(),
                                          newVal, state[kMem], ea);
      state[0] = zext(oldVal);
      return Status::Ok;
    }
    if (d.imm == ATOMIC_XCHG) {
      newVal = srcVal;
    } else {
      switch (d.imm & ~ATOMIC_FETCH) {
      case ATOMIC_ADD: newVal = arith::AddIOp::create(b, loc, oldVal, srcVal); break;
      case ATOMIC_OR: newVal = arith::OrIOp::create(b, loc, oldVal, srcVal); break;
      case ATOMIC_AND: newVal = arith::AndIOp::create(b, loc, oldVal, srcVal); break;
      case ATOMIC_XOR: newVal = arith::XOrIOp::create(b, loc, oldVal, srcVal); break;
      default: return Status::NoSemantics;
      }
    }
    state[kMem] = mach::StoreOp::create(b, loc, state[kMem].getType(), newVal,
                                        state[kMem], ea);
    if (d.imm & ATOMIC_FETCH)
      state[d.src] = zext(oldVal);
    return Status::Ok;
  }

  case LD: {
    // Legacy packet loads LD_ABS / LD_IND: r0 = be_load(r6 + off).
    unsigned bits = d.memBytes() * 8;
    Value off = c64(uint64_t(int64_t(d.imm)));
    if (d.mode() == IND)
      off = arith::AddIOp::create(b, loc, state[d.src], off);
    Value ea = arith::AddIOp::create(b, loc, state[6], off);
    Value ld = mach::LoadOp::create(b, loc, b.getIntegerType(bits),
                                    state[kMem], ea);
    state[0] = (bits > 8 && !img.isBigEndian()) ? bswap(ld, bits) : zext(ld);
    return Status::Ok;
  }

  case JMP:
  case JMP32: {
    if (d.isExit()) {
      term.kind = Terminator::Return;
      return Status::Ok;
    }
    if (d.isUncondJump()) {
      term.kind = Terminator::Jump;
      term.target = c64(*d.branchTarget(info.addr));
      return Status::Ok;
    }
    if (d.isCall()) {
      uint64_t target = 0;
      if (d.isSubprogCall())
        target = *d.branchTarget(info.addr);
      else if (d.isHelperCall())
        target = kHelperCallBase | (uint64_t(uint32_t(d.imm)) & 0x0fff'ffffULL);
      else
        target = kKfuncCallBase | (info.addr & 0x0fff'ffffULL);
      auto types = arch().types(b.getContext());
      auto call = mach::CallOp::create(b, loc, types, c64(target), state);
      for (unsigned i = 0; i < state.size(); ++i)
        state[i] = call.getResult(i);
      return Status::Ok;
    }
    // Conditional branch.
    bool is64 = (c == JMP);
    Value lhs = is64 ? state[d.dst] : trunc(state[d.dst], 32);
    Value rhs = d.srcKind() == X
                    ? (is64 ? state[d.src] : trunc(state[d.src], 32))
                    : (is64 ? c64(uint64_t(int64_t(d.imm)))
                            : c32(uint32_t(d.imm)));
    Value cond;
    uint8_t o = d.op();
    if (o == JSET) {
      Value masked = arith::AndIOp::create(b, loc, lhs, rhs);
      Value zero = is64 ? c64(0) : c32(0);
      cond = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::ne, masked,
                                   zero);
    } else {
      arith::CmpIPredicate pred;
      switch (o) {
      case JEQ: pred = arith::CmpIPredicate::eq; break;
      case JNE: pred = arith::CmpIPredicate::ne; break;
      case JGT: pred = arith::CmpIPredicate::ugt; break;
      case JGE: pred = arith::CmpIPredicate::uge; break;
      case JLT: pred = arith::CmpIPredicate::ult; break;
      case JLE: pred = arith::CmpIPredicate::ule; break;
      case JSGT: pred = arith::CmpIPredicate::sgt; break;
      case JSGE: pred = arith::CmpIPredicate::sge; break;
      case JSLT: pred = arith::CmpIPredicate::slt; break;
      case JSLE: pred = arith::CmpIPredicate::sle; break;
      default: return Status::NoSemantics;
      }
      cond = arith::CmpIOp::create(b, loc, pred, lhs, rhs);
    }
    term.kind = Terminator::Branch;
    term.cond = cond;
    term.target = c64(*d.branchTarget(info.addr));
    return Status::Ok;
  }
  }
  return Status::NoSemantics;
}

/// `@name.state(%p: !llvm.ptr)`: load r0..r10, call, store back.
void BpfFrontEnd::emitStateWrapper(ModuleOp module, func::FuncOp fn) {
  MLIRContext *ctx = module.getContext();
  OpBuilder b(ctx);
  b.setInsertionPointAfter(fn);
  Location loc = fn.getLoc();
  auto ptrTy = LLVM::LLVMPointerType::get(ctx);
  auto wrapper = func::FuncOp::create(
      b, loc, (fn.getName() + ".state").str(), b.getFunctionType({ptrTy}, {}));
  Block *blk = wrapper.addEntryBlock();
  b.setInsertionPointToStart(blk);
  Value base = blk->getArgument(0);
  auto at = [&](unsigned off) -> Value {
    return LLVM::GEPOp::create(b, loc, ptrTy, b.getI8Type(), base,
                               ArrayRef<LLVM::GEPArg>{int32_t(off)});
  };
  Type i64 = b.getI64Type();
  SmallVector<Value> args;
  for (unsigned i = 0; i < kNumGPRs; ++i)
    args.push_back(LLVM::LoadOp::create(b, loc, i64, at(StateLayout::r(i))));
  args.push_back(mach::UndefOp::create(b, loc, mach::MemType::get(ctx)));
  auto call = func::CallOp::create(b, loc, fn, args);
  for (unsigned i = 0; i < kNumGPRs; ++i)
    LLVM::StoreOp::create(b, loc, call.getResult(i), at(StateLayout::r(i)));
  func::ReturnOp::create(b, loc);
}

} // namespace

std::unique_ptr<common::FrontEnd>
kraftwerk::bpf::createFrontEnd(const BinaryImage &image) {
  return std::make_unique<BpfFrontEnd>(image);
}

FailureOr<func::FuncOp> kraftwerk::bpf::liftFunction(ModuleOp module,
                                                     const BinaryImage &image,
                                                     uint64_t entry,
                                                     StringRef name,
                                                     const LiftOptions &options) {
  BpfFrontEnd fe(image);
  return common::liftFunction(fe, module, image, entry, name, options);
}
