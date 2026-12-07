//===- LiftJvm.cpp - JVM bytecode to `jir` SSA lifter ---------------------===//

#include "kraftwerk/Target/Jvm/LiftJvm.h"
#include "kraftwerk/Dialect/JIR/JIROps.h"
#include "kraftwerk/Jvm/Bytecode.h"
#include "kraftwerk/Target/Dalvik/LiftJIR.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Builders.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/FormatVariadic.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

using namespace mlir;
using namespace kraftwerk::jvm;
using namespace kraftwerk::jir;

namespace {

enum class SlotKind : uint8_t { None = 0, I32, I64, F32, F64, Ref, Conflict };

bool isConcrete(SlotKind k) {
  return k == SlotKind::I32 || k == SlotKind::I64 || k == SlotKind::F32 ||
         k == SlotKind::F64 || k == SlotKind::Ref;
}

bool isWide(SlotKind k) { return k == SlotKind::I64 || k == SlotKind::F64; }

SlotKind kindOfDesc(llvm::StringRef d) {
  if (d.empty())
    return SlotKind::None;
  switch (d[0]) {
  case 'Z': case 'B': case 'C': case 'S': case 'I': return SlotKind::I32;
  case 'J': return SlotKind::I64;
  case 'F': return SlotKind::F32;
  case 'D': return SlotKind::F64;
  case 'L': case '[': return SlotKind::Ref;
  default: return SlotKind::None;
  }
}

Type mlirTypeOf(OpBuilder &b, SlotKind k) {
  switch (k) {
  case SlotKind::I32: return b.getI32Type();
  case SlotKind::I64: return b.getI64Type();
  case SlotKind::F32: return b.getF32Type();
  case SlotKind::F64: return b.getF64Type();
  case SlotKind::Ref: return RefType::get(b.getContext());
  default: return b.getI32Type();
  }
}

SlotKind kindOfType(Type t) {
  if (!t) return SlotKind::None;
  if (t.isInteger(32)) return SlotKind::I32;
  if (t.isInteger(64)) return SlotKind::I64;
  if (t.isF32()) return SlotKind::F32;
  if (t.isF64()) return SlotKind::F64;
  if (isa<RefType>(t)) return SlotKind::Ref;
  return SlotKind::I32;
}

Value defaultValueOf(OpBuilder &b, Location loc, Type t) {
  if (auto it = dyn_cast<IntegerType>(t))
    return arith::ConstantOp::create(b, loc, b.getIntegerAttr(it, 0));
  if (auto ft = dyn_cast<FloatType>(t))
    return arith::ConstantOp::create(b, loc, b.getFloatAttr(ft, 0.0));
  return NullOp::create(b, loc, RefType::get(b.getContext()));
}

const char *primArrayDesc(int32_t atype) {
  switch (atype) {
  case 4: return "[Z";
  case 5: return "[C";
  case 6: return "[F";
  case 7: return "[D";
  case 8: return "[B";
  case 9: return "[S";
  case 10: return "[I";
  case 11: return "[J";
  default: return "[I";
  }
}

bool isTerminatorOp(uint8_t op) {
  return (op >= 0x99 && op <= 0xAB) || (op >= 0xAC && op <= 0xB1) ||
         op == 0xBF || op == 0xC6 || op == 0xC7 || op == 0xC8 || op == 0xC9;
}

bool isUnconditionalTerm(uint8_t op) {
  return op == 0xA7 || op == 0xA8 || op == 0xA9 || op == 0xAA || op == 0xAB ||
         (op >= 0xAC && op <= 0xB1) || op == 0xBF || op == 0xC8 || op == 0xC9;
}

bool isConditionalBranch(uint8_t op) {
  return (op >= 0x99 && op <= 0xA6) || op == 0xC6 || op == 0xC7;
}

struct JvmBlock {
  uint32_t startPc = 0;
  size_t firstIdx = 0;
  size_t endIdx = 0; // exclusive index into insns
  bool isHandler = false;
  bool visited = false;
  std::vector<SlotKind> entryLocals;
  std::vector<SlotKind> entryStack;
  std::vector<uint32_t> liveLocals; // local indices materialized as block args
  Block *mlirBlock = nullptr;
};

struct AbstractState {
  std::vector<SlotKind> locals;
  std::vector<SlotKind> stack;

  void push(SlotKind k) {
    if (k != SlotKind::None)
      stack.push_back(k);
  }
  SlotKind pop() {
    if (stack.empty())
      return SlotKind::I32;
    SlotKind k = stack.back();
    stack.pop_back();
    return k;
  }
  void setLocal(uint32_t slot, SlotKind k) {
    if (slot >= locals.size())
      return;
    if (slot > 0 && isWide(locals[slot - 1]))
      locals[slot - 1] = SlotKind::None;
    locals[slot] = k;
    if (isWide(k) && slot + 1 < locals.size())
      locals[slot + 1] = SlotKind::None;
  }
};

SlotKind ldcKind(const ClassFile &cls, uint16_t idx) {
  const CpEntry *e = cls.cpAt(idx);
  if (!e) return SlotKind::I32;
  switch (e->tag) {
  case CpTag::Integer: return SlotKind::I32;
  case CpTag::Float: return SlotKind::F32;
  case CpTag::Long: return SlotKind::I64;
  case CpTag::Double: return SlotKind::F64;
  case CpTag::Dynamic: {
    std::string nm, desc;
    if (cls.cpNameAndType(e->idx2, nm, desc))
      return kindOfDesc(desc);
    return SlotKind::Ref;
  }
  default: return SlotKind::Ref;
  }
}

void stepAbstract(const ClassFile &cls, const JvmInsn &ins, AbstractState &st) {
  uint8_t op = ins.opcode;
  switch (op) {
  case 0x00: break; // nop
  case 0x01: st.push(SlotKind::Ref); break; // aconst_null
  case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
  case 0x10: case 0x11: st.push(SlotKind::I32); break;
  case 0x09: case 0x0A: st.push(SlotKind::I64); break;
  case 0x0B: case 0x0C: case 0x0D: st.push(SlotKind::F32); break;
  case 0x0E: case 0x0F: st.push(SlotKind::F64); break;
  case 0x12: case 0x13: case 0x14: st.push(ldcKind(cls, static_cast<uint16_t>(ins.imm))); break;
  case 0x15: case 0x1A: case 0x1B: case 0x1C: case 0x1D: st.push(SlotKind::I32); break;
  case 0x16: case 0x1E: case 0x1F: case 0x20: case 0x21: st.push(SlotKind::I64); break;
  case 0x17: case 0x22: case 0x23: case 0x24: case 0x25: st.push(SlotKind::F32); break;
  case 0x18: case 0x26: case 0x27: case 0x28: case 0x29: st.push(SlotKind::F64); break;
  case 0x19: case 0x2A: case 0x2B: case 0x2C: case 0x2D: st.push(SlotKind::Ref); break;
  case 0x2E: case 0x33: case 0x34: case 0x35: st.pop(); st.pop(); st.push(SlotKind::I32); break;
  case 0x2F: st.pop(); st.pop(); st.push(SlotKind::I64); break;
  case 0x30: st.pop(); st.pop(); st.push(SlotKind::F32); break;
  case 0x31: st.pop(); st.pop(); st.push(SlotKind::F64); break;
  case 0x32: st.pop(); st.pop(); st.push(SlotKind::Ref); break;
  case 0x36: st.pop(); st.setLocal(ins.imm, SlotKind::I32); break;
  case 0x37: st.pop(); st.setLocal(ins.imm, SlotKind::I64); break;
  case 0x38: st.pop(); st.setLocal(ins.imm, SlotKind::F32); break;
  case 0x39: st.pop(); st.setLocal(ins.imm, SlotKind::F64); break;
  case 0x3A: st.pop(); st.setLocal(ins.imm, SlotKind::Ref); break;
  case 0x3B: case 0x3C: case 0x3D: case 0x3E: st.pop(); st.setLocal(op - 0x3B, SlotKind::I32); break;
  case 0x3F: case 0x40: case 0x41: case 0x42: st.pop(); st.setLocal(op - 0x3F, SlotKind::I64); break;
  case 0x43: case 0x44: case 0x45: case 0x46: st.pop(); st.setLocal(op - 0x43, SlotKind::F32); break;
  case 0x47: case 0x48: case 0x49: case 0x4A: st.pop(); st.setLocal(op - 0x47, SlotKind::F64); break;
  case 0x4B: case 0x4C: case 0x4D: case 0x4E: st.pop(); st.setLocal(op - 0x4B, SlotKind::Ref); break;
  case 0x4F: case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56:
    st.pop(); st.pop(); st.pop(); break;
  case 0x57: st.pop(); break; // pop
  case 0x58: { // pop2
    SlotKind v1 = st.pop();
    if (!isWide(v1)) st.pop();
    break;
  }
  case 0x59: { // dup
    SlotKind v1 = st.pop();
    st.push(v1); st.push(v1);
    break;
  }
  case 0x5A: { // dup_x1
    SlotKind v1 = st.pop(), v2 = st.pop();
    st.push(v1); st.push(v2); st.push(v1);
    break;
  }
  case 0x5B: { // dup_x2
    SlotKind v1 = st.pop(), v2 = st.pop();
    if (isWide(v2)) {
      st.push(v1); st.push(v2); st.push(v1);
    } else {
      SlotKind v3 = st.pop();
      st.push(v1); st.push(v3); st.push(v2); st.push(v1);
    }
    break;
  }
  case 0x5C: { // dup2
    SlotKind v1 = st.pop();
    if (isWide(v1)) {
      st.push(v1); st.push(v1);
    } else {
      SlotKind v2 = st.pop();
      st.push(v2); st.push(v1); st.push(v2); st.push(v1);
    }
    break;
  }
  case 0x5D: { // dup2_x1
    SlotKind v1 = st.pop();
    if (isWide(v1)) {
      SlotKind v2 = st.pop();
      st.push(v1); st.push(v2); st.push(v1);
    } else {
      SlotKind v2 = st.pop(), v3 = st.pop();
      st.push(v2); st.push(v1); st.push(v3); st.push(v2); st.push(v1);
    }
    break;
  }
  case 0x5E: { // dup2_x2
    SlotKind v1 = st.pop();
    if (isWide(v1)) {
      SlotKind v2 = st.pop();
      if (isWide(v2)) {
        st.push(v1); st.push(v2); st.push(v1);
      } else {
        SlotKind v3 = st.pop();
        st.push(v1); st.push(v3); st.push(v2); st.push(v1);
      }
    } else {
      SlotKind v2 = st.pop(), v3 = st.pop();
      if (isWide(v3)) {
        st.push(v2); st.push(v1); st.push(v3); st.push(v2); st.push(v1);
      } else {
        SlotKind v4 = st.pop();
        st.push(v2); st.push(v1); st.push(v4); st.push(v3); st.push(v2); st.push(v1);
      }
    }
    break;
  }
  case 0x5F: { // swap
    SlotKind v1 = st.pop(), v2 = st.pop();
    st.push(v1); st.push(v2);
    break;
  }
  case 0x60: case 0x64: case 0x68: case 0x6C: case 0x70:
  case 0x78: case 0x7A: case 0x7C: case 0x7E: case 0x80: case 0x82:
    st.pop(); st.pop(); st.push(SlotKind::I32); break;
  case 0x61: case 0x65: case 0x69: case 0x6D: case 0x71:
  case 0x79: case 0x7B: case 0x7D: case 0x7F: case 0x81: case 0x83:
    st.pop(); st.pop(); st.push(SlotKind::I64); break;
  case 0x62: case 0x66: case 0x6A: case 0x6E: case 0x72:
    st.pop(); st.pop(); st.push(SlotKind::F32); break;
  case 0x63: case 0x67: case 0x6B: case 0x6F: case 0x73:
    st.pop(); st.pop(); st.push(SlotKind::F64); break;
  case 0x74: case 0x75: case 0x76: case 0x77: break; // neg (same type)
  case 0x84: st.setLocal(ins.imm, SlotKind::I32); break; // iinc
  case 0x85: case 0x8C: case 0x8F: st.pop(); st.push(SlotKind::I64); break; // *2l
  case 0x86: case 0x89: case 0x90: st.pop(); st.push(SlotKind::F32); break; // *2f
  case 0x87: case 0x8A: case 0x8D: st.pop(); st.push(SlotKind::F64); break; // *2d
  case 0x88: case 0x8B: case 0x8E: st.pop(); st.push(SlotKind::I32); break; // *2i
  case 0x91: case 0x92: case 0x93: break; // i2b/i2c/i2s
  case 0x94: case 0x95: case 0x96: case 0x97: case 0x98:
    st.pop(); st.pop(); st.push(SlotKind::I32); break;
  case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
  case 0xC6: case 0xC7: case 0xAA: case 0xAB:
    st.pop(); break;
  case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
  case 0xA5: case 0xA6:
    st.pop(); st.pop(); break;
  case 0xA7: case 0xC8: case 0xA9: case 0xB1: break;
  case 0xA8: case 0xC9: st.push(SlotKind::I32); break; // jsr / jsr_w returnAddress
  case 0xAC: case 0xAD: case 0xAE: case 0xAF: case 0xB0: case 0xBF:
    st.pop(); break;
  case 0xB2: { // getstatic
    std::string o, n, d;
    cls.cpMemberRef(ins.imm, o, n, d);
    st.push(kindOfDesc(d));
    break;
  }
  case 0xB3: st.pop(); break; // putstatic
  case 0xB4: { // getfield
    std::string o, n, d;
    cls.cpMemberRef(ins.imm, o, n, d);
    st.pop();
    st.push(kindOfDesc(d));
    break;
  }
  case 0xB5: st.pop(); st.pop(); break; // putfield
  case 0xB6: case 0xB7: case 0xB8: case 0xB9: { // invoke*
    std::string o, n, d;
    cls.cpMemberRef(ins.imm, o, n, d);
    std::vector<std::string> params;
    std::string ret;
    kraftwerk::dex::parseProto(d, params, ret);
    for (size_t i = 0; i < params.size(); ++i) st.pop();
    if (op != 0xB8) st.pop(); // receiver
    if (!ret.empty() && ret != "V") st.push(kindOfDesc(ret));
    break;
  }
  case 0xBA: { // invokedynamic
    const CpEntry *e = cls.cpAt(ins.imm);
    std::string n, d;
    if (e && e->tag == CpTag::InvokeDynamic)
      cls.cpNameAndType(e->idx2, n, d);
    std::vector<std::string> params;
    std::string ret;
    kraftwerk::dex::parseProto(d, params, ret);
    for (size_t i = 0; i < params.size(); ++i) st.pop();
    if (!ret.empty() && ret != "V") st.push(kindOfDesc(ret));
    break;
  }
  case 0xBB: st.push(SlotKind::Ref); break; // new
  case 0xBC: case 0xBD: st.pop(); st.push(SlotKind::Ref); break; // newarray, anewarray
  case 0xBE: st.pop(); st.push(SlotKind::I32); break; // arraylength
  case 0xC0: break; // checkcast (Ref -> Ref)
  case 0xC1: st.pop(); st.push(SlotKind::I32); break; // instanceof
  case 0xC2: case 0xC3: st.pop(); break; // monitorenter/exit
  case 0xC5: // multianewarray
    for (int32_t i = 0; i < ins.imm2; ++i) st.pop();
    st.push(SlotKind::Ref);
    break;
  default:
    break;
  }
}

/// Builds the `jir.site_args` ArrayAttr for an invokedynamic bootstrap method.
ArrayAttr buildBootstrapSiteArgs(OpBuilder &b, const ClassFile &cls,
                                 const BootstrapMethod &bsm) {
  SmallVector<Attribute> out;
  for (uint16_t ai : bsm.args) {
    const CpEntry *ae = cls.cpAt(ai);
    if (!ae) continue;
    switch (ae->tag) {
    case CpTag::String:
      out.push_back(b.getStringAttr(cls.cpUtf8(ae->idx1)));
      break;
    case CpTag::Integer:
      out.push_back(b.getI32IntegerAttr(static_cast<int32_t>(ae->bits)));
      break;
    case CpTag::Long:
      out.push_back(b.getI64IntegerAttr(static_cast<int64_t>(ae->bits)));
      break;
    case CpTag::Float: {
      llvm::APFloat af(llvm::APFloat::IEEEsingle(),
                       llvm::APInt(32, static_cast<uint32_t>(ae->bits)));
      out.push_back(b.getFloatAttr(b.getF32Type(), af));
      break;
    }
    case CpTag::Double: {
      llvm::APFloat af(llvm::APFloat::IEEEdouble(), llvm::APInt(64, ae->bits));
      out.push_back(b.getFloatAttr(b.getF64Type(), af));
      break;
    }
    case CpTag::Class:
      out.push_back(b.getStringAttr(cls.cpClassDescriptor(ai)));
      break;
    case CpTag::MethodType: {
      SmallVector<NamedAttribute> kv = {
          b.getNamedAttr("kind", b.getStringAttr("method_type")),
          b.getNamedAttr("value", b.getStringAttr(cls.cpUtf8(ae->idx1))),
      };
      out.push_back(b.getDictionaryAttr(kv));
      break;
    }
    case CpTag::MethodHandle: {
      SmallVector<NamedAttribute> kv = {
          b.getNamedAttr("kind", b.getStringAttr("method_handle")),
          b.getNamedAttr("value", b.getStringAttr(cls.formatMethodHandle(ai))),
      };
      out.push_back(b.getDictionaryAttr(kv));
      break;
    }
    default:
      break;
    }
  }
  return b.getArrayAttr(out);
}

} // namespace

FailureOr<func::FuncOp>
kraftwerk::jvm::liftMethod(const ClassFile &cls, const MethodInfo &method,
                           ModuleOp into, std::string &error) {
  if (!method.code) {
    error = "method has no Code attribute";
    return failure();
  }
  const CodeAttr &ca = *method.code;
  auto decoded = decodeBytecode(ca.code);
  if (!decoded) {
    error = llvm::toString(decoded.takeError());
    return failure();
  }
  const std::vector<JvmInsn> &insns = *decoded;
  if (insns.empty()) {
    error = "empty method bytecode";
    return failure();
  }

  std::vector<std::string> paramDescs;
  std::string retDesc;
  if (!kraftwerk::dex::parseProto(method.descriptor, paramDescs, retDesc)) {
    error = "invalid method descriptor: " + method.descriptor;
    return failure();
  }

  // Map PC -> instruction index.
  llvm::DenseMap<uint32_t, size_t> pcToIdx;
  for (size_t i = 0; i < insns.size(); ++i)
    pcToIdx[insns[i].pc] = i;

  // Discover basic block leaders and jsr return sites.
  std::set<uint32_t> leaders;
  std::set<uint32_t> handlerPcs;
  std::set<uint32_t> jsrReturnPcs;
  bool jumpToZero = false;

  leaders.insert(insns[0].pc);
  for (const ExceptionHandler &eh : ca.exceptions) {
    if (pcToIdx.count(eh.handlerPc)) {
      leaders.insert(eh.handlerPc);
      handlerPcs.insert(eh.handlerPc);
      if (eh.handlerPc == 0) jumpToZero = true;
    }
  }
  for (size_t i = 0; i < insns.size(); ++i) {
    const JvmInsn &ins = insns[i];
    uint8_t op = ins.opcode;
    if (isConditionalBranch(op) || op == 0xA7 || op == 0xC8 || op == 0xA8 || op == 0xC9) {
      uint32_t tgt = static_cast<uint32_t>(ins.imm);
      if (pcToIdx.count(tgt)) {
        leaders.insert(tgt);
        if (tgt == 0) jumpToZero = true;
      }
      if (i + 1 < insns.size()) {
        leaders.insert(insns[i + 1].pc);
        if (op == 0xA8 || op == 0xC9)
          jsrReturnPcs.insert(insns[i + 1].pc);
      }
    } else if (op == 0xAA || op == 0xAB) {
      if (pcToIdx.count(static_cast<uint32_t>(ins.imm))) {
        leaders.insert(static_cast<uint32_t>(ins.imm));
        if (ins.imm == 0) jumpToZero = true;
      }
      for (const SwitchCase &sc : ins.switchCases) {
        if (pcToIdx.count(static_cast<uint32_t>(sc.targetPc))) {
          leaders.insert(static_cast<uint32_t>(sc.targetPc));
          if (sc.targetPc == 0) jumpToZero = true;
        }
      }
      if (i + 1 < insns.size())
        leaders.insert(insns[i + 1].pc);
    } else if (isTerminatorOp(op) && i + 1 < insns.size()) {
      leaders.insert(insns[i + 1].pc);
    }
  }

  std::vector<JvmBlock> blocks;
  llvm::DenseMap<uint32_t, size_t> pcToBlock;
  std::vector<uint32_t> sortedLeaders(leaders.begin(), leaders.end());
  for (size_t bi = 0; bi < sortedLeaders.size(); ++bi) {
    uint32_t spc = sortedLeaders[bi];
    auto it = pcToIdx.find(spc);
    if (it == pcToIdx.end())
      continue;
    size_t first = it->second;
    size_t last = (bi + 1 < sortedLeaders.size() && pcToIdx.count(sortedLeaders[bi + 1]))
                      ? pcToIdx[sortedLeaders[bi + 1]]
                      : insns.size();
    JvmBlock jb;
    jb.startPc = spc;
    jb.firstIdx = first;
    jb.endIdx = last;
    jb.isHandler = handlerPcs.count(spc) > 0;
    pcToBlock[spc] = blocks.size();
    blocks.push_back(std::move(jb));
  }

  // Initial local state from method parameters.
  bool isStatic = (method.access & acc::Static) != 0;
  size_t numLocals = std::max<size_t>(ca.maxLocals, 1);
  {
    size_t slot = isStatic ? 0 : 1;
    for (const std::string &pd : paramDescs)
      slot += isWide(kindOfDesc(pd)) ? 2 : 1;
    numLocals = std::max(numLocals, slot);
  }

  std::vector<SlotKind> initLocals(numLocals, SlotKind::None);
  {
    size_t slot = 0;
    if (!isStatic)
      initLocals[slot++] = SlotKind::Ref;
    for (const std::string &pd : paramDescs) {
      SlotKind k = kindOfDesc(pd);
      initLocals[slot] = k;
      slot += isWide(k) ? 2 : 1;
    }
  }

  // Phase 1: Abstract dataflow over basic blocks to determine entry locals & stack types.
  std::vector<size_t> worklist;
  auto propagate = [&](size_t dstIdx, const std::vector<SlotKind> &inLocals,
                       const std::vector<SlotKind> &inStack) {
    JvmBlock &dst = blocks[dstIdx];
    if (!dst.visited) {
      dst.visited = true;
      dst.entryLocals = inLocals;
      dst.entryStack = inStack;
      worklist.push_back(dstIdx);
      return;
    }
    bool changed = false;
    for (size_t i = 0; i < numLocals; ++i) {
      if (dst.entryLocals[i] != inLocals[i] && dst.entryLocals[i] != SlotKind::Conflict) {
        dst.entryLocals[i] = SlotKind::Conflict;
        changed = true;
      }
    }
    if (changed)
      worklist.push_back(dstIdx);
  };

  propagate(0, initLocals, {});
  while (!worklist.empty()) {
    size_t bi = worklist.back();
    worklist.pop_back();
    const JvmBlock &jb = blocks[bi];
    AbstractState st{jb.entryLocals, jb.entryStack};
    for (size_t ii = jb.firstIdx; ii < jb.endIdx; ++ii) {
      const JvmInsn &ins = insns[ii];
      // Propagate to any exception handler covering this instruction.
      for (const ExceptionHandler &eh : ca.exceptions) {
        if (ins.pc >= eh.startPc && ins.pc < eh.endPc) {
          if (auto hit = pcToBlock.find(eh.handlerPc); hit != pcToBlock.end())
            propagate(hit->second, st.locals, {SlotKind::Ref});
        }
      }
      stepAbstract(cls, ins, st);
      uint8_t op = ins.opcode;
      if (isConditionalBranch(op) || op == 0xA7 || op == 0xC8 || op == 0xA8 || op == 0xC9) {
        if (auto tit = pcToBlock.find(static_cast<uint32_t>(ins.imm)); tit != pcToBlock.end())
          propagate(tit->second, st.locals, st.stack);
      } else if (op == 0xAA || op == 0xAB) {
        if (auto dit = pcToBlock.find(static_cast<uint32_t>(ins.imm)); dit != pcToBlock.end())
          propagate(dit->second, st.locals, st.stack);
        for (const SwitchCase &sc : ins.switchCases)
          if (auto cit = pcToBlock.find(static_cast<uint32_t>(sc.targetPc)); cit != pcToBlock.end())
            propagate(cit->second, st.locals, st.stack);
      } else if (op == 0xA9) { // ret from jsr
        for (uint32_t rpc : jsrReturnPcs)
          if (auto rit = pcToBlock.find(rpc); rit != pcToBlock.end())
            propagate(rit->second, st.locals, st.stack);
      }
    }
    if (jb.endIdx > jb.firstIdx) {
      uint8_t lastOp = insns[jb.endIdx - 1].opcode;
      if (!isUnconditionalTerm(lastOp) && bi + 1 < blocks.size())
        propagate(bi + 1, st.locals, st.stack);
    }
  }

  // Phase 2: Create MLIR func.func and blocks.
  MLIRContext *ctx = into.getContext();
  OpBuilder b = OpBuilder::atBlockEnd(into.getBody());
  Location funcLoc = UnknownLoc::get(ctx);
  if (!cls.sourceFile.empty() && !ca.lineNumbers.empty())
    funcLoc = FileLineColLoc::get(ctx, cls.sourceFile, ca.lineNumbers.front().lineNumber, 0);

  // Build slot -> local variable name lookup for parameters (startPc == 0).
  auto paramNameFor = [&](size_t paramIdx, size_t slot) -> std::string {
    if (paramIdx < method.paramNames.size() && !method.paramNames[paramIdx].empty())
      return method.paramNames[paramIdx];
    for (const LocalVarEntry &lv : ca.localVars)
      if (lv.slot == slot && lv.startPc == 0 && !lv.name.empty())
        return lv.name;
    return "";
  };

  SmallVector<Type> fnInputs, fnResults;
  if (!isStatic)
    fnInputs.push_back(RefType::get(ctx));
  for (const std::string &pd : paramDescs)
    fnInputs.push_back(kraftwerk::dex::jirTypeFor(ctx, pd));
  if (!retDesc.empty() && retDesc != "V")
    fnResults.push_back(kraftwerk::dex::jirTypeFor(ctx, retDesc));

  std::string sym = cls.descriptor() + "->" + method.name + method.descriptor;
  auto func = func::FuncOp::create(b, funcLoc, sym, b.getFunctionType(fnInputs, fnResults));
  func->setAttr("jir.access", b.getI32IntegerAttr(static_cast<int32_t>(method.access)));
  if (isStatic)
    func->setAttr("jir.static", b.getUnitAttr());

  Block *entryBlock = func.addEntryBlock();
  // Attach real parameter names from MethodParameters / LocalVariableTable as NameLocs.
  {
    size_t argI = isStatic ? 0 : 1;
    size_t slot = isStatic ? 0 : 1;
    for (size_t pi = 0; pi < paramDescs.size(); ++pi) {
      std::string pn = paramNameFor(pi, slot);
      if (!pn.empty())
        entryBlock->getArgument(argI).setLoc(NameLoc::get(b.getStringAttr(pn), funcLoc));
      ++argI;
      slot += isWide(kindOfDesc(paramDescs[pi])) ? 2 : 1;
    }
  }
  // Create MLIR blocks for every visited basic block.
  for (size_t bi = 0; bi < blocks.size(); ++bi) {
    JvmBlock &jb = blocks[bi];
    if (!jb.visited)
      continue;
    for (uint32_t li = 0; li < numLocals; ++li)
      if (isConcrete(jb.entryLocals[li]))
        jb.liveLocals.push_back(li);

    if (bi == 0 && !jumpToZero) {
      jb.mlirBlock = entryBlock;
    } else {
      Block *blk = new Block();
      func.getBody().push_back(blk);
      Location bloc = UnknownLoc::get(ctx);
      if (jb.isHandler) {
        // First arg is the caught exception (!jir.ref) per jir.dispatch contract.
        blk->addArgument(RefType::get(ctx), bloc);
      } else {
        for (SlotKind sk : jb.entryStack)
          blk->addArgument(mlirTypeOf(b, sk), bloc);
      }
      for (uint32_t li : jb.liveLocals)
        blk->addArgument(mlirTypeOf(b, jb.entryLocals[li]), bloc);
      jb.mlirBlock = blk;
    }
  }

  // Build entry locals from function arguments.
  std::vector<Value> entryVals(numLocals, Value());
  {
    size_t argI = 0, slot = 0;
    if (!isStatic)
      entryVals[slot++] = entryBlock->getArgument(argI++);
    for (const std::string &pd : paramDescs) {
      entryVals[slot] = entryBlock->getArgument(argI++);
      slot += isWide(kindOfDesc(pd)) ? 2 : 1;
    }
  }

  auto packEdgeArgs = [&](const JvmBlock &dst, const std::vector<Value> &curLocals,
                          const std::vector<Value> &curStack, Location loc,
                          bool exceptional) -> SmallVector<Value> {
    SmallVector<Value> out;
    auto coerce = [&](Value v, Type want) -> Value {
      if (v && v.getType() == want)
        return v;
      return defaultValueOf(b, loc, want);
    };
    if (!exceptional) {
      if (dst.isHandler) {
        Value top = curStack.empty() ? Value() : curStack.back();
        out.push_back(coerce(top, RefType::get(ctx)));
      } else {
        size_t need = dst.entryStack.size();
        for (size_t i = 0; i < need; ++i) {
          Value v = i < curStack.size() ? curStack[i] : Value();
          out.push_back(coerce(v, mlirTypeOf(b, dst.entryStack[i])));
        }
      }
    }
    for (uint32_t li : dst.liveLocals)
      out.push_back(coerce(curLocals[li], mlirTypeOf(b, dst.entryLocals[li])));
    return out;
  };

  if (jumpToZero) {
    b.setInsertionPointToEnd(entryBlock);
    auto args = packEdgeArgs(blocks[0], entryVals, {}, funcLoc, false);
    cf::BranchOp::create(b, funcLoc, blocks[0].mlirBlock, args);
  }

  // Lift each reachable basic block.
  for (size_t bi = 0; bi < blocks.size(); ++bi) {
    const JvmBlock &jb = blocks[bi];
    if (!jb.visited)
      continue;
    b.setInsertionPointToEnd(jb.mlirBlock);

    std::vector<Value> locals(numLocals, Value());
    std::vector<Value> stack;
    if (bi == 0 && !jumpToZero) {
      locals = entryVals;
    } else {
      unsigned argIdx = 0;
      if (jb.isHandler) {
        stack.push_back(jb.mlirBlock->getArgument(argIdx++));
      } else {
        for (size_t si = 0; si < jb.entryStack.size(); ++si)
          stack.push_back(jb.mlirBlock->getArgument(argIdx++));
      }
      for (uint32_t li : jb.liveLocals)
        locals[li] = jb.mlirBlock->getArgument(argIdx++);
    }

    auto pop = [&](Type want, Location loc) -> Value {
      if (!stack.empty()) {
        Value v = stack.back();
        stack.pop_back();
        if (!want || v.getType() == want)
          return v;
        return defaultValueOf(b, loc, want);
      }
      return defaultValueOf(b, loc, want ? want : b.getI32Type());
    };
    auto popAny = [&](Location loc) -> Value { return pop(Type(), loc); };
    auto push = [&](Value v) { if (v) stack.push_back(v); };
    auto rdLocal = [&](uint32_t slot, Type want, Location loc) -> Value {
      if (slot < locals.size() && locals[slot] && locals[slot].getType() == want)
        return locals[slot];
      return defaultValueOf(b, loc, want);
    };
    auto wrLocal = [&](uint32_t slot, Value v) {
      if (slot >= locals.size()) return;
      locals[slot] = v;
      if (isWide(kindOfType(v.getType())) && slot + 1 < locals.size())
        locals[slot + 1] = Value();
    };

    // Active exception handlers covering `pc`, deduplicated by catchType.
    auto activeHandlers = [&](uint32_t pc) -> SmallVector<std::pair<std::string, size_t>> {
      SmallVector<std::pair<std::string, size_t>> out;
      for (const ExceptionHandler &eh : ca.exceptions) {
        if (pc < eh.startPc || pc >= eh.endPc)
          continue;
        auto hit = pcToBlock.find(eh.handlerPc);
        if (hit == pcToBlock.end() || !blocks[hit->second].visited)
          continue;
        std::string td = eh.catchType.empty() ? std::string() : internalToDescriptor(eh.catchType);
        out.push_back({td, hit->second});
        if (td.empty())
          break; // catch-all swallows subsequent handlers
      }
      return out;
    };

    // Emits a throwing JIR op, attaching `in_try` + `jir.dispatch` when inside try ranges.
    auto emitThrowing = [&](StringRef opName, Type resTy, ValueRange operands,
                            ArrayRef<NamedAttribute> attrs, uint32_t pc, Location loc) -> Operation * {
      auto hs = activeHandlers(pc);
      bool inTry = !hs.empty();
      OperationState st(loc, opName);
      st.addOperands(operands);
      if (resTy)
        st.addTypes(resTy);
      if (inTry)
        st.addTypes(RefType::get(ctx));
      for (const NamedAttribute &na : attrs)
        st.addAttribute(na.getName(), na.getValue());
      if (inTry)
        st.addAttribute("in_try", b.getUnitAttr());
      Operation *created = b.create(st);
      if (!inTry)
        return created;
      Value exc = created->getResults().back();
      Block *cont = new Block();
      func.getBody().push_back(cont);
      SmallVector<Block *> hBlocks;
      SmallVector<Attribute> hTypes;
      SmallVector<SmallVector<Value>> hOps;
      for (auto &[td, hbi] : hs) {
        hBlocks.push_back(blocks[hbi].mlirBlock);
        hTypes.push_back(b.getStringAttr(td));
        hOps.push_back(packEdgeArgs(blocks[hbi], locals, stack, loc, /*exceptional=*/true));
      }
      SmallVector<ValueRange> hRanges(hOps.begin(), hOps.end());
      DispatchOp::create(b, loc, exc, ValueRange(), hRanges, b.getArrayAttr(hTypes), cont, hBlocks);
      b.setInsertionPointToEnd(cont);
      return created;
    };

    auto strA = [&](StringRef s) { return b.getStringAttr(s); };
    auto named = [&](StringRef k, Attribute v) { return b.getNamedAttr(k, v); };
    auto i32c = [&](int32_t v, Location loc) -> Value {
      return arith::ConstantOp::create(b, loc, b.getI32IntegerAttr(v));
    };
    auto i64c = [&](int64_t v, Location loc) -> Value {
      return arith::ConstantOp::create(b, loc, b.getI64IntegerAttr(v));
    };

    bool terminated = false;
    for (size_t ii = jb.firstIdx; ii < jb.endIdx && !terminated; ++ii) {
      const JvmInsn &ins = insns[ii];
      uint8_t op = ins.opcode;
      Location loc = funcLoc;

      switch (op) {
      case 0x00: break; // nop
      case 0x01: push(NullOp::create(b, loc, RefType::get(ctx))); break;
      case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
        push(i32c(static_cast<int32_t>(op) - 0x03, loc)); break;
      case 0x09: push(i64c(0, loc)); break;
      case 0x0A: push(i64c(1, loc)); break;
      case 0x0B: push(arith::ConstantOp::create(b, loc, b.getF32FloatAttr(0.0f))); break;
      case 0x0C: push(arith::ConstantOp::create(b, loc, b.getF32FloatAttr(1.0f))); break;
      case 0x0D: push(arith::ConstantOp::create(b, loc, b.getF32FloatAttr(2.0f))); break;
      case 0x0E: push(arith::ConstantOp::create(b, loc, b.getF64FloatAttr(0.0))); break;
      case 0x0F: push(arith::ConstantOp::create(b, loc, b.getF64FloatAttr(1.0))); break;
      case 0x10: case 0x11: push(i32c(ins.imm, loc)); break;
      case 0x12: case 0x13: case 0x14: { // ldc / ldc_w / ldc2_w
        const CpEntry *e = cls.cpAt(static_cast<uint16_t>(ins.imm));
        if (!e) { push(i32c(0, loc)); break; }
        switch (e->tag) {
        case CpTag::Integer:
          push(i32c(static_cast<int32_t>(e->bits), loc));
          break;
        case CpTag::Float: {
          llvm::APFloat af(llvm::APFloat::IEEEsingle(),
                           llvm::APInt(32, static_cast<uint32_t>(e->bits)));
          push(arith::ConstantOp::create(b, loc, b.getFloatAttr(b.getF32Type(), af)));
          break;
        }
        case CpTag::Long:
          push(i64c(static_cast<int64_t>(e->bits), loc));
          break;
        case CpTag::Double: {
          llvm::APFloat af(llvm::APFloat::IEEEdouble(), llvm::APInt(64, e->bits));
          push(arith::ConstantOp::create(b, loc, b.getFloatAttr(b.getF64Type(), af)));
          break;
        }
        case CpTag::String:
          push(ConstStringOp::create(b, loc, RefType::get(ctx), strA(cls.cpUtf8(e->idx1))));
          break;
        case CpTag::Class: {
          Operation *co = emitThrowing("jir.const_class", RefType::get(ctx), {},
                                       {named("type", strA(cls.cpClassDescriptor(static_cast<uint16_t>(ins.imm))))},
                                       ins.pc, loc);
          push(co->getResult(0));
          break;
        }
        case CpTag::MethodType: {
          Operation *co = emitThrowing("jir.const_opaque", RefType::get(ctx), {},
                                       {named("kind", strA("method_type")),
                                        named("value", strA(cls.cpUtf8(e->idx1)))},
                                       ins.pc, loc);
          push(co->getResult(0));
          break;
        }
        case CpTag::MethodHandle: {
          Operation *co = emitThrowing("jir.const_opaque", RefType::get(ctx), {},
                                       {named("kind", strA("method_handle")),
                                        named("value", strA(cls.formatMethodHandle(static_cast<uint16_t>(ins.imm))))},
                                       ins.pc, loc);
          push(co->getResult(0));
          break;
        }
        case CpTag::Dynamic: {
          std::string nm, desc;
          cls.cpNameAndType(e->idx2, nm, desc);
          Type rty = kraftwerk::dex::jirTypeFor(ctx, desc);
          if (!rty) rty = RefType::get(ctx);
          Operation *co = emitThrowing("jir.const_opaque", rty, {},
                                       {named("kind", strA("dynamic")),
                                        named("value", strA(nm + ":" + desc))},
                                       ins.pc, loc);
          push(co->getResult(0));
          break;
        }
        default:
          push(NullOp::create(b, loc, RefType::get(ctx)));
          break;
        }
        break;
      }

      // Local loads
      case 0x15: push(rdLocal(ins.imm, b.getI32Type(), loc)); break;
      case 0x16: push(rdLocal(ins.imm, b.getI64Type(), loc)); break;
      case 0x17: push(rdLocal(ins.imm, b.getF32Type(), loc)); break;
      case 0x18: push(rdLocal(ins.imm, b.getF64Type(), loc)); break;
      case 0x19: push(rdLocal(ins.imm, RefType::get(ctx), loc)); break;
      case 0x1A: case 0x1B: case 0x1C: case 0x1D: push(rdLocal(op - 0x1A, b.getI32Type(), loc)); break;
      case 0x1E: case 0x1F: case 0x20: case 0x21: push(rdLocal(op - 0x1E, b.getI64Type(), loc)); break;
      case 0x22: case 0x23: case 0x24: case 0x25: push(rdLocal(op - 0x22, b.getF32Type(), loc)); break;
      case 0x26: case 0x27: case 0x28: case 0x29: push(rdLocal(op - 0x26, b.getF64Type(), loc)); break;
      case 0x2A: case 0x2B: case 0x2C: case 0x2D: push(rdLocal(op - 0x2A, RefType::get(ctx), loc)); break;

      // Array loads
      case 0x2E: case 0x2F: case 0x30: case 0x31:
      case 0x32: case 0x33: case 0x34: case 0x35: {
        Value idx = pop(b.getI32Type(), loc);
        Value arr = pop(RefType::get(ctx), loc);
        Type rty = op == 0x2F ? b.getI64Type() : op == 0x30 ? b.getF32Type()
                   : op == 0x31 ? b.getF64Type() : op == 0x32 ? Type(RefType::get(ctx))
                                                              : Type(b.getI32Type());
        const char *kind = op == 0x2E || op == 0x30 ? "int"
                           : op == 0x2F || op == 0x31 ? "wide"
                           : op == 0x32 ? "object"
                           : op == 0x33 ? "byte"
                           : op == 0x34 ? "char" : "short";
        Operation *ao = emitThrowing("jir.aload", rty, {arr, idx},
                                     {named("kind", strA(kind))}, ins.pc, loc);
        push(ao->getResult(0));
        break;
      }

      // Local stores
      case 0x36: wrLocal(ins.imm, pop(b.getI32Type(), loc)); break;
      case 0x37: wrLocal(ins.imm, pop(b.getI64Type(), loc)); break;
      case 0x38: wrLocal(ins.imm, pop(b.getF32Type(), loc)); break;
      case 0x39: wrLocal(ins.imm, pop(b.getF64Type(), loc)); break;
      case 0x3A: wrLocal(ins.imm, pop(RefType::get(ctx), loc)); break;
      case 0x3B: case 0x3C: case 0x3D: case 0x3E: wrLocal(op - 0x3B, pop(b.getI32Type(), loc)); break;
      case 0x3F: case 0x40: case 0x41: case 0x42: wrLocal(op - 0x3F, pop(b.getI64Type(), loc)); break;
      case 0x43: case 0x44: case 0x45: case 0x46: wrLocal(op - 0x43, pop(b.getF32Type(), loc)); break;
      case 0x47: case 0x48: case 0x49: case 0x4A: wrLocal(op - 0x47, pop(b.getF64Type(), loc)); break;
      case 0x4B: case 0x4C: case 0x4D: case 0x4E: wrLocal(op - 0x4B, pop(RefType::get(ctx), loc)); break;

      // Array stores
      case 0x4F: case 0x50: case 0x51: case 0x52:
      case 0x53: case 0x54: case 0x55: case 0x56: {
        Type vty = op == 0x50 ? b.getI64Type() : op == 0x51 ? b.getF32Type()
                   : op == 0x52 ? b.getF64Type() : op == 0x53 ? Type(RefType::get(ctx))
                                                              : Type(b.getI32Type());
        const char *kind = op == 0x4F || op == 0x51 ? "int"
                           : op == 0x50 || op == 0x52 ? "wide"
                           : op == 0x53 ? "object"
                           : op == 0x54 ? "byte"
                           : op == 0x55 ? "char" : "short";
        Value val = pop(vty, loc);
        Value idx = pop(b.getI32Type(), loc);
        Value arr = pop(RefType::get(ctx), loc);
        (void)emitThrowing("jir.astore", Type(), {arr, idx, val},
                           {named("kind", strA(kind))}, ins.pc, loc);
        break;
      }

      // Stack manipulation (category-1 and category-2 aware)
      case 0x57: (void)popAny(loc); break;
      case 0x58: {
        Value v1 = popAny(loc);
        if (!isWide(kindOfType(v1.getType()))) (void)popAny(loc);
        break;
      }
      case 0x59: {
        Value v1 = popAny(loc);
        push(v1); push(v1);
        break;
      }
      case 0x5A: {
        Value v1 = popAny(loc), v2 = popAny(loc);
        push(v1); push(v2); push(v1);
        break;
      }
      case 0x5B: {
        Value v1 = popAny(loc), v2 = popAny(loc);
        if (isWide(kindOfType(v2.getType()))) {
          push(v1); push(v2); push(v1);
        } else {
          Value v3 = popAny(loc);
          push(v1); push(v3); push(v2); push(v1);
        }
        break;
      }
      case 0x5C: {
        Value v1 = popAny(loc);
        if (isWide(kindOfType(v1.getType()))) {
          push(v1); push(v1);
        } else {
          Value v2 = popAny(loc);
          push(v2); push(v1); push(v2); push(v1);
        }
        break;
      }
      case 0x5D: {
        Value v1 = popAny(loc);
        if (isWide(kindOfType(v1.getType()))) {
          Value v2 = popAny(loc);
          push(v1); push(v2); push(v1);
        } else {
          Value v2 = popAny(loc), v3 = popAny(loc);
          push(v2); push(v1); push(v3); push(v2); push(v1);
        }
        break;
      }
      case 0x5E: {
        Value v1 = popAny(loc);
        if (isWide(kindOfType(v1.getType()))) {
          Value v2 = popAny(loc);
          if (isWide(kindOfType(v2.getType()))) {
            push(v1); push(v2); push(v1);
          } else {
            Value v3 = popAny(loc);
            push(v1); push(v3); push(v2); push(v1);
          }
        } else {
          Value v2 = popAny(loc), v3 = popAny(loc);
          if (isWide(kindOfType(v3.getType()))) {
            push(v2); push(v1); push(v3); push(v2); push(v1);
          } else {
            Value v4 = popAny(loc);
            push(v2); push(v1); push(v4); push(v3); push(v2); push(v1);
          }
        }
        break;
      }
      case 0x5F: {
        Value v1 = popAny(loc), v2 = popAny(loc);
        push(v1); push(v2);
        break;
      }

      // Arithmetic
      case 0x60: { Value r = pop(b.getI32Type(), loc), l = pop(b.getI32Type(), loc); push(arith::AddIOp::create(b, loc, l, r)); break; }
      case 0x61: { Value r = pop(b.getI64Type(), loc), l = pop(b.getI64Type(), loc); push(arith::AddIOp::create(b, loc, l, r)); break; }
      case 0x62: { Value r = pop(b.getF32Type(), loc), l = pop(b.getF32Type(), loc); push(arith::AddFOp::create(b, loc, l, r)); break; }
      case 0x63: { Value r = pop(b.getF64Type(), loc), l = pop(b.getF64Type(), loc); push(arith::AddFOp::create(b, loc, l, r)); break; }
      case 0x64: { Value r = pop(b.getI32Type(), loc), l = pop(b.getI32Type(), loc); push(arith::SubIOp::create(b, loc, l, r)); break; }
      case 0x65: { Value r = pop(b.getI64Type(), loc), l = pop(b.getI64Type(), loc); push(arith::SubIOp::create(b, loc, l, r)); break; }
      case 0x66: { Value r = pop(b.getF32Type(), loc), l = pop(b.getF32Type(), loc); push(arith::SubFOp::create(b, loc, l, r)); break; }
      case 0x67: { Value r = pop(b.getF64Type(), loc), l = pop(b.getF64Type(), loc); push(arith::SubFOp::create(b, loc, l, r)); break; }
      case 0x68: { Value r = pop(b.getI32Type(), loc), l = pop(b.getI32Type(), loc); push(arith::MulIOp::create(b, loc, l, r)); break; }
      case 0x69: { Value r = pop(b.getI64Type(), loc), l = pop(b.getI64Type(), loc); push(arith::MulIOp::create(b, loc, l, r)); break; }
      case 0x6A: { Value r = pop(b.getF32Type(), loc), l = pop(b.getF32Type(), loc); push(arith::MulFOp::create(b, loc, l, r)); break; }
      case 0x6B: { Value r = pop(b.getF64Type(), loc), l = pop(b.getF64Type(), loc); push(arith::MulFOp::create(b, loc, l, r)); break; }
      case 0x6C: { Value r = pop(b.getI32Type(), loc), l = pop(b.getI32Type(), loc); push(emitThrowing("jir.div", b.getI32Type(), {l, r}, {}, ins.pc, loc)->getResult(0)); break; }
      case 0x6D: { Value r = pop(b.getI64Type(), loc), l = pop(b.getI64Type(), loc); push(emitThrowing("jir.div", b.getI64Type(), {l, r}, {}, ins.pc, loc)->getResult(0)); break; }
      case 0x6E: { Value r = pop(b.getF32Type(), loc), l = pop(b.getF32Type(), loc); push(arith::DivFOp::create(b, loc, l, r)); break; }
      case 0x6F: { Value r = pop(b.getF64Type(), loc), l = pop(b.getF64Type(), loc); push(arith::DivFOp::create(b, loc, l, r)); break; }
      case 0x70: { Value r = pop(b.getI32Type(), loc), l = pop(b.getI32Type(), loc); push(emitThrowing("jir.div", b.getI32Type(), {l, r}, {named("rem", b.getUnitAttr())}, ins.pc, loc)->getResult(0)); break; }
      case 0x71: { Value r = pop(b.getI64Type(), loc), l = pop(b.getI64Type(), loc); push(emitThrowing("jir.div", b.getI64Type(), {l, r}, {named("rem", b.getUnitAttr())}, ins.pc, loc)->getResult(0)); break; }
      case 0x72: { Value r = pop(b.getF32Type(), loc), l = pop(b.getF32Type(), loc); push(arith::RemFOp::create(b, loc, l, r)); break; }
      case 0x73: { Value r = pop(b.getF64Type(), loc), l = pop(b.getF64Type(), loc); push(arith::RemFOp::create(b, loc, l, r)); break; }
      case 0x74: push(arith::SubIOp::create(b, loc, i32c(0, loc), pop(b.getI32Type(), loc))); break;
      case 0x75: push(arith::SubIOp::create(b, loc, i64c(0, loc), pop(b.getI64Type(), loc))); break;
      case 0x76: push(arith::NegFOp::create(b, loc, pop(b.getF32Type(), loc))); break;
      case 0x77: push(arith::NegFOp::create(b, loc, pop(b.getF64Type(), loc))); break;
      case 0x78: { Value r = arith::AndIOp::create(b, loc, pop(b.getI32Type(), loc), i32c(31, loc)); push(arith::ShLIOp::create(b, loc, pop(b.getI32Type(), loc), r)); break; }
      case 0x79: { Value r = arith::ExtUIOp::create(b, loc, b.getI64Type(), arith::AndIOp::create(b, loc, pop(b.getI32Type(), loc), i32c(63, loc))); push(arith::ShLIOp::create(b, loc, pop(b.getI64Type(), loc), r)); break; }
      case 0x7A: { Value r = arith::AndIOp::create(b, loc, pop(b.getI32Type(), loc), i32c(31, loc)); push(arith::ShRSIOp::create(b, loc, pop(b.getI32Type(), loc), r)); break; }
      case 0x7B: { Value r = arith::ExtUIOp::create(b, loc, b.getI64Type(), arith::AndIOp::create(b, loc, pop(b.getI32Type(), loc), i32c(63, loc))); push(arith::ShRSIOp::create(b, loc, pop(b.getI64Type(), loc), r)); break; }
      case 0x7C: { Value r = arith::AndIOp::create(b, loc, pop(b.getI32Type(), loc), i32c(31, loc)); push(arith::ShRUIOp::create(b, loc, pop(b.getI32Type(), loc), r)); break; }
      case 0x7D: { Value r = arith::ExtUIOp::create(b, loc, b.getI64Type(), arith::AndIOp::create(b, loc, pop(b.getI32Type(), loc), i32c(63, loc))); push(arith::ShRUIOp::create(b, loc, pop(b.getI64Type(), loc), r)); break; }
      case 0x7E: { Value r = pop(b.getI32Type(), loc), l = pop(b.getI32Type(), loc); push(arith::AndIOp::create(b, loc, l, r)); break; }
      case 0x7F: { Value r = pop(b.getI64Type(), loc), l = pop(b.getI64Type(), loc); push(arith::AndIOp::create(b, loc, l, r)); break; }
      case 0x80: { Value r = pop(b.getI32Type(), loc), l = pop(b.getI32Type(), loc); push(arith::OrIOp::create(b, loc, l, r)); break; }
      case 0x81: { Value r = pop(b.getI64Type(), loc), l = pop(b.getI64Type(), loc); push(arith::OrIOp::create(b, loc, l, r)); break; }
      case 0x82: { Value r = pop(b.getI32Type(), loc), l = pop(b.getI32Type(), loc); push(arith::XOrIOp::create(b, loc, l, r)); break; }
      case 0x83: { Value r = pop(b.getI64Type(), loc), l = pop(b.getI64Type(), loc); push(arith::XOrIOp::create(b, loc, l, r)); break; }
      case 0x84: { // iinc
        Value cur = rdLocal(ins.imm, b.getI32Type(), loc);
        wrLocal(ins.imm, arith::AddIOp::create(b, loc, cur, i32c(ins.imm2, loc)));
        break;
      }

      // Conversions
      case 0x85: push(arith::ExtSIOp::create(b, loc, b.getI64Type(), pop(b.getI32Type(), loc))); break;
      case 0x86: push(arith::SIToFPOp::create(b, loc, b.getF32Type(), pop(b.getI32Type(), loc))); break;
      case 0x87: push(arith::SIToFPOp::create(b, loc, b.getF64Type(), pop(b.getI32Type(), loc))); break;
      case 0x88: push(arith::TruncIOp::create(b, loc, b.getI32Type(), pop(b.getI64Type(), loc))); break;
      case 0x89: push(arith::SIToFPOp::create(b, loc, b.getF32Type(), pop(b.getI64Type(), loc))); break;
      case 0x8A: push(arith::SIToFPOp::create(b, loc, b.getF64Type(), pop(b.getI64Type(), loc))); break;
      case 0x8B: push(FToIOp::create(b, loc, b.getI32Type(), pop(b.getF32Type(), loc))); break;
      case 0x8C: push(FToIOp::create(b, loc, b.getI64Type(), pop(b.getF32Type(), loc))); break;
      case 0x8D: push(arith::ExtFOp::create(b, loc, b.getF64Type(), pop(b.getF32Type(), loc))); break;
      case 0x8E: push(FToIOp::create(b, loc, b.getI32Type(), pop(b.getF64Type(), loc))); break;
      case 0x8F: push(FToIOp::create(b, loc, b.getI64Type(), pop(b.getF64Type(), loc))); break;
      case 0x90: push(arith::TruncFOp::create(b, loc, b.getF32Type(), pop(b.getF64Type(), loc))); break;
      case 0x91: { Value t = arith::TruncIOp::create(b, loc, b.getI8Type(), pop(b.getI32Type(), loc)); push(arith::ExtSIOp::create(b, loc, b.getI32Type(), t)); break; }
      case 0x92: { Value t = arith::TruncIOp::create(b, loc, b.getI16Type(), pop(b.getI32Type(), loc)); push(arith::ExtUIOp::create(b, loc, b.getI32Type(), t)); break; }
      case 0x93: { Value t = arith::TruncIOp::create(b, loc, b.getI16Type(), pop(b.getI32Type(), loc)); push(arith::ExtSIOp::create(b, loc, b.getI32Type(), t)); break; }

      // Compares
      case 0x94: { Value r = pop(b.getI64Type(), loc), l = pop(b.getI64Type(), loc); push(CmpOp::create(b, loc, b.getI32Type(), l, r, UnitAttr())); break; }
      case 0x95: case 0x96: { Value r = pop(b.getF32Type(), loc), l = pop(b.getF32Type(), loc); push(CmpOp::create(b, loc, b.getI32Type(), l, r, op == 0x96 ? b.getUnitAttr() : UnitAttr())); break; }
      case 0x97: case 0x98: { Value r = pop(b.getF64Type(), loc), l = pop(b.getF64Type(), loc); push(CmpOp::create(b, loc, b.getI32Type(), l, r, op == 0x98 ? b.getUnitAttr() : UnitAttr())); break; }

      // Conditional branches
      case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
      case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
      case 0xA5: case 0xA6: case 0xC6: case 0xC7: {
        Value cond;
        if (op <= 0x9E) {
          static const arith::CmpIPredicate preds[6] = {
              arith::CmpIPredicate::eq, arith::CmpIPredicate::ne,
              arith::CmpIPredicate::slt, arith::CmpIPredicate::sge,
              arith::CmpIPredicate::sgt, arith::CmpIPredicate::sle};
          Value v = pop(b.getI32Type(), loc);
          cond = arith::CmpIOp::create(b, loc, preds[op - 0x99], v, i32c(0, loc));
        } else if (op <= 0xA4) {
          static const arith::CmpIPredicate preds[6] = {
              arith::CmpIPredicate::eq, arith::CmpIPredicate::ne,
              arith::CmpIPredicate::slt, arith::CmpIPredicate::sge,
              arith::CmpIPredicate::sgt, arith::CmpIPredicate::sle};
          Value r = pop(b.getI32Type(), loc), l = pop(b.getI32Type(), loc);
          cond = arith::CmpIOp::create(b, loc, preds[op - 0x9F], l, r);
        } else if (op == 0xA5 || op == 0xA6) {
          Value r = pop(RefType::get(ctx), loc), l = pop(RefType::get(ctx), loc);
          Value eq = RefEqOp::create(b, loc, b.getI1Type(), l, r);
          cond = op == 0xA5 ? eq : Value(arith::XOrIOp::create(b, loc, eq, arith::ConstantOp::create(b, loc, b.getBoolAttr(true))));
        } else { // ifnull / ifnonnull
          Value v = pop(RefType::get(ctx), loc);
          Value eq = RefEqOp::create(b, loc, b.getI1Type(), v, NullOp::create(b, loc, RefType::get(ctx)));
          cond = op == 0xC6 ? eq : Value(arith::XOrIOp::create(b, loc, eq, arith::ConstantOp::create(b, loc, b.getBoolAttr(true))));
        }
        size_t tbi = pcToBlock.lookup(static_cast<uint32_t>(ins.imm));
        size_t fbi = bi + 1 < blocks.size() ? bi + 1 : tbi;
        auto tArgs = packEdgeArgs(blocks[tbi], locals, stack, loc, false);
        auto fArgs = packEdgeArgs(blocks[fbi], locals, stack, loc, false);
        cf::CondBranchOp::create(b, loc, cond, blocks[tbi].mlirBlock, tArgs,
                                 blocks[fbi].mlirBlock, fArgs);
        terminated = true;
        break;
      }

      case 0xA7: case 0xC8: { // goto / goto_w
        size_t tbi = pcToBlock.lookup(static_cast<uint32_t>(ins.imm));
        auto tArgs = packEdgeArgs(blocks[tbi], locals, stack, loc, false);
        cf::BranchOp::create(b, loc, blocks[tbi].mlirBlock, tArgs);
        terminated = true;
        break;
      }
      case 0xA8: case 0xC9: { // jsr / jsr_w (legacy Java <= 5 finally)
        uint32_t retPc = ins.pc + ins.size;
        push(i32c(static_cast<int32_t>(retPc), loc));
        size_t tbi = pcToBlock.lookup(static_cast<uint32_t>(ins.imm));
        auto tArgs = packEdgeArgs(blocks[tbi], locals, stack, loc, false);
        cf::BranchOp::create(b, loc, blocks[tbi].mlirBlock, tArgs);
        terminated = true;
        break;
      }
      case 0xA9: { // ret (from jsr)
        Value retAddr = rdLocal(ins.imm, b.getI32Type(), loc);
        if (jsrReturnPcs.size() == 1) {
          size_t rbi = pcToBlock.lookup(*jsrReturnPcs.begin());
          cf::BranchOp::create(b, loc, blocks[rbi].mlirBlock,
                               packEdgeArgs(blocks[rbi], locals, stack, loc, false));
        } else if (!jsrReturnPcs.empty()) {
          SmallVector<int32_t> vals;
          SmallVector<Block *> dests;
          SmallVector<SmallVector<Value>> ops;
          for (uint32_t rpc : jsrReturnPcs) {
            size_t rbi = pcToBlock.lookup(rpc);
            vals.push_back(static_cast<int32_t>(rpc));
            dests.push_back(blocks[rbi].mlirBlock);
            ops.push_back(packEdgeArgs(blocks[rbi], locals, stack, loc, false));
          }
          SmallVector<ValueRange> ranges(ops.begin(), ops.end());
          cf::SwitchOp::create(b, loc, retAddr, dests[0], ops[0], vals, dests, ranges);
        } else {
          ReturnOp::create(b, loc, Value());
        }
        terminated = true;
        break;
      }
      case 0xAA: case 0xAB: { // tableswitch / lookupswitch
        Value key = pop(b.getI32Type(), loc);
        size_t defBi = pcToBlock.lookup(static_cast<uint32_t>(ins.imm));
        auto defArgs = packEdgeArgs(blocks[defBi], locals, stack, loc, false);
        SmallVector<int32_t> vals;
        SmallVector<Block *> dests;
        SmallVector<SmallVector<Value>> ops;
        for (const SwitchCase &sc : ins.switchCases) {
          size_t cbi = pcToBlock.lookup(static_cast<uint32_t>(sc.targetPc));
          vals.push_back(sc.match);
          dests.push_back(blocks[cbi].mlirBlock);
          ops.push_back(packEdgeArgs(blocks[cbi], locals, stack, loc, false));
        }
        SmallVector<ValueRange> ranges(ops.begin(), ops.end());
        cf::SwitchOp::create(b, loc, key, blocks[defBi].mlirBlock, defArgs, vals, dests, ranges);
        terminated = true;
        break;
      }

      // Returns
      case 0xAC: ReturnOp::create(b, loc, pop(b.getI32Type(), loc)); terminated = true; break;
      case 0xAD: ReturnOp::create(b, loc, pop(b.getI64Type(), loc)); terminated = true; break;
      case 0xAE: ReturnOp::create(b, loc, pop(b.getF32Type(), loc)); terminated = true; break;
      case 0xAF: ReturnOp::create(b, loc, pop(b.getF64Type(), loc)); terminated = true; break;
      case 0xB0: ReturnOp::create(b, loc, pop(RefType::get(ctx), loc)); terminated = true; break;
      case 0xB1: ReturnOp::create(b, loc, Value()); terminated = true; break;

      // Fields
      case 0xB2: { // getstatic
        std::string o, n, d;
        cls.cpMemberRef(static_cast<uint16_t>(ins.imm), o, n, d);
        Type fty = kraftwerk::dex::jirTypeFor(ctx, d);
        if (!fty) fty = RefType::get(ctx);
        std::string fref = internalToDescriptor(o) + "->" + n + ":" + d;
        Operation *go = emitThrowing("jir.get_static", fty, {},
                                     {named("field", strA(fref))}, ins.pc, loc);
        push(go->getResult(0));
        break;
      }
      case 0xB3: { // putstatic
        std::string o, n, d;
        cls.cpMemberRef(static_cast<uint16_t>(ins.imm), o, n, d);
        Type fty = kraftwerk::dex::jirTypeFor(ctx, d);
        if (!fty) fty = RefType::get(ctx);
        Value val = pop(fty, loc);
        std::string fref = internalToDescriptor(o) + "->" + n + ":" + d;
        (void)emitThrowing("jir.put_static", Type(), {val},
                           {named("field", strA(fref))}, ins.pc, loc);
        break;
      }
      case 0xB4: { // getfield
        std::string o, n, d;
        cls.cpMemberRef(static_cast<uint16_t>(ins.imm), o, n, d);
        Type fty = kraftwerk::dex::jirTypeFor(ctx, d);
        if (!fty) fty = RefType::get(ctx);
        Value obj = pop(RefType::get(ctx), loc);
        std::string fref = internalToDescriptor(o) + "->" + n + ":" + d;
        Operation *go = emitThrowing("jir.get_field", fty, {obj},
                                     {named("field", strA(fref))}, ins.pc, loc);
        push(go->getResult(0));
        break;
      }
      case 0xB5: { // putfield
        std::string o, n, d;
        cls.cpMemberRef(static_cast<uint16_t>(ins.imm), o, n, d);
        Type fty = kraftwerk::dex::jirTypeFor(ctx, d);
        if (!fty) fty = RefType::get(ctx);
        Value val = pop(fty, loc);
        Value obj = pop(RefType::get(ctx), loc);
        std::string fref = internalToDescriptor(o) + "->" + n + ":" + d;
        (void)emitThrowing("jir.put_field", Type(), {obj, val},
                           {named("field", strA(fref))}, ins.pc, loc);
        break;
      }

      // Invocations
      case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
        std::string o, n, d;
        cls.cpMemberRef(static_cast<uint16_t>(ins.imm), o, n, d);
        std::vector<std::string> pds;
        std::string rdesc;
        kraftwerk::dex::parseProto(d, pds, rdesc);
        SmallVector<Value> args(pds.size());
        for (int i = static_cast<int>(pds.size()) - 1; i >= 0; --i)
          args[i] = pop(kraftwerk::dex::jirTypeFor(ctx, pds[i]), loc);
        if (op != 0xB8) {
          Value recv = pop(RefType::get(ctx), loc);
          args.insert(args.begin(), recv);
        }
        const char *kind = op == 0xB6 ? "virtual"
                           : op == 0xB8 ? "static"
                           : op == 0xB9 ? "interface"
                           : (n != "<init>" && o != cls.thisClass) ? "super" : "direct";
        std::string mref = internalToDescriptor(o) + "->" + n + d;
        Type rty = (!rdesc.empty() && rdesc != "V") ? kraftwerk::dex::jirTypeFor(ctx, rdesc) : Type();
        Operation *call = emitThrowing("jir.invoke", rty, args,
                                       {named("kind", strA(kind)), named("method", strA(mref))},
                                       ins.pc, loc);
        if (rty)
          push(call->getResult(0));
        break;
      }
      case 0xBA: { // invokedynamic
        const CpEntry *e = cls.cpAt(static_cast<uint16_t>(ins.imm));
        std::string nm = "indy", desc = "()V";
        uint16_t bsmIdx = 0;
        if (e && e->tag == CpTag::InvokeDynamic) {
          bsmIdx = e->idx1;
          cls.cpNameAndType(e->idx2, nm, desc);
        }
        std::vector<std::string> pds;
        std::string rdesc;
        kraftwerk::dex::parseProto(desc, pds, rdesc);
        SmallVector<Value> args(pds.size());
        for (int i = static_cast<int>(pds.size()) - 1; i >= 0; --i)
          args[i] = pop(kraftwerk::dex::jirTypeFor(ctx, pds[i]), loc);
        SmallVector<NamedAttribute> attrs = {
            named("kind", strA("custom")),
            named("method", strA(nm)),
            named("proto", strA(desc)),
        };
        if (bsmIdx < cls.bootstrapMethods.size()) {
          const BootstrapMethod &bsm = cls.bootstrapMethods[bsmIdx];
          attrs.push_back(named("jir.bootstrap", strA(cls.formatMethodHandle(bsm.methodHandleIdx))));
          attrs.push_back(named("jir.site_args", buildBootstrapSiteArgs(b, cls, bsm)));
        }
        Type rty = (!rdesc.empty() && rdesc != "V") ? kraftwerk::dex::jirTypeFor(ctx, rdesc) : Type();
        Operation *call = emitThrowing("jir.invoke", rty, args, attrs, ins.pc, loc);
        if (rty)
          push(call->getResult(0));
        break;
      }

      // Allocations, checks, monitors, throw
      case 0xBB: { // new
        std::string desc = cls.cpClassDescriptor(static_cast<uint16_t>(ins.imm));
        Operation *no = emitThrowing("jir.new", RefType::get(ctx), {},
                                     {named("type", strA(desc))}, ins.pc, loc);
        push(no->getResult(0));
        break;
      }
      case 0xBC: { // newarray (primitive)
        Value len = pop(b.getI32Type(), loc);
        Operation *no = emitThrowing("jir.new_array", RefType::get(ctx), {len},
                                     {named("type", strA(primArrayDesc(ins.imm)))}, ins.pc, loc);
        push(no->getResult(0));
        break;
      }
      case 0xBD: { // anewarray
        Value len = pop(b.getI32Type(), loc);
        std::string elem = cls.cpClassDescriptor(static_cast<uint16_t>(ins.imm));
        Operation *no = emitThrowing("jir.new_array", RefType::get(ctx), {len},
                                     {named("type", strA("[" + elem))}, ins.pc, loc);
        push(no->getResult(0));
        break;
      }
      case 0xBE: { // arraylength
        Value arr = pop(RefType::get(ctx), loc);
        Operation *lo = emitThrowing("jir.array_length", b.getI32Type(), {arr}, {}, ins.pc, loc);
        push(lo->getResult(0));
        break;
      }
      case 0xBF: { // athrow
        Value exc = pop(RefType::get(ctx), loc);
        auto hs = activeHandlers(ins.pc);
        if (hs.empty()) {
          ThrowOp::create(b, loc, exc);
        } else {
          auto dispatchExc = [&](Value ex) {
            Block *dead = new Block();
            func.getBody().push_back(dead);
            SmallVector<Block *> hBlocks;
            SmallVector<Attribute> hTypes;
            SmallVector<SmallVector<Value>> hOps;
            for (auto &[td, hbi] : hs) {
              hBlocks.push_back(blocks[hbi].mlirBlock);
              hTypes.push_back(b.getStringAttr(td));
              hOps.push_back(packEdgeArgs(blocks[hbi], locals, stack, loc, /*exceptional=*/true));
            }
            SmallVector<ValueRange> hRanges(hOps.begin(), hOps.end());
            DispatchOp::create(b, loc, ex, ValueRange(), hRanges, b.getArrayAttr(hTypes), dead, hBlocks);
            OpBuilder::InsertionGuard g(b);
            b.setInsertionPointToEnd(dead);
            ThrowOp::create(b, loc, NullOp::create(b, loc, RefType::get(ctx)));
          };
          // `athrow null` throws NullPointerException, which enclosing handlers catch.
          Value isNull = RefEqOp::create(b, loc, b.getI1Type(), exc, NullOp::create(b, loc, RefType::get(ctx)));
          Block *thrBlk = new Block();
          Block *npeBlk = new Block();
          func.getBody().push_back(thrBlk);
          func.getBody().push_back(npeBlk);
          cf::CondBranchOp::create(b, loc, isNull, npeBlk, ValueRange(), thrBlk, ValueRange());
          b.setInsertionPointToEnd(thrBlk);
          dispatchExc(exc);
          b.setInsertionPointToEnd(npeBlk);
          Value npe = NewOp::create(b, loc, TypeRange{RefType::get(ctx)}, strA("Ljava/lang/NullPointerException;"), UnitAttr())->getResult(0);
          InvokeOp::create(b, loc, TypeRange{}, strA("direct"),
                           strA("Ljava/lang/NullPointerException;-><init>()V"),
                           ValueRange{npe}, StringAttr(), UnitAttr());
          dispatchExc(npe);
        }
        terminated = true;
        break;
      }
      case 0xC0: { // checkcast
        Value obj = pop(RefType::get(ctx), loc);
        std::string desc = cls.cpClassDescriptor(static_cast<uint16_t>(ins.imm));
        Operation *co = emitThrowing("jir.check_cast", RefType::get(ctx), {obj},
                                     {named("type", strA(desc))}, ins.pc, loc);
        push(co->getResult(0));
        break;
      }
      case 0xC1: { // instanceof
        Value obj = pop(RefType::get(ctx), loc);
        std::string desc = cls.cpClassDescriptor(static_cast<uint16_t>(ins.imm));
        Operation *io = emitThrowing("jir.instance_of", b.getI32Type(), {obj},
                                     {named("type", strA(desc))}, ins.pc, loc);
        push(io->getResult(0));
        break;
      }
      case 0xC2: case 0xC3: { // monitorenter / monitorexit
        Value obj = pop(RefType::get(ctx), loc);
        SmallVector<NamedAttribute> attrs;
        if (op == 0xC2)
          attrs.push_back(named("enter", b.getUnitAttr()));
        (void)emitThrowing("jir.monitor", Type(), {obj}, attrs, ins.pc, loc);
        break;
      }
      case 0xC5: { // multianewarray
        int32_t dims = ins.imm2;
        SmallVector<Value> dimVals(dims);
        for (int32_t i = dims - 1; i >= 0; --i)
          dimVals[i] = pop(b.getI32Type(), loc);
        std::string arrDesc = cls.cpClassDescriptor(static_cast<uint16_t>(ins.imm));
        // Strip `dims` leading '[' to get component class for Array.newInstance.
        llvm::StringRef comp(arrDesc);
        for (int32_t i = 0; i < dims && comp.starts_with("["); ++i)
          comp = comp.drop_front(1);
        Operation *clsObj = nullptr;
        const char *primWrapper = nullptr;
        if (comp.size() == 1) {
          switch (comp[0]) {
          case 'Z': primWrapper = "Ljava/lang/Boolean;"; break;
          case 'B': primWrapper = "Ljava/lang/Byte;"; break;
          case 'C': primWrapper = "Ljava/lang/Character;"; break;
          case 'S': primWrapper = "Ljava/lang/Short;"; break;
          case 'I': primWrapper = "Ljava/lang/Integer;"; break;
          case 'J': primWrapper = "Ljava/lang/Long;"; break;
          case 'F': primWrapper = "Ljava/lang/Float;"; break;
          case 'D': primWrapper = "Ljava/lang/Double;"; break;
          default: break;
          }
        }
        if (primWrapper) {
          std::string fref = std::string(primWrapper) + "->TYPE:Ljava/lang/Class;";
          clsObj = emitThrowing("jir.get_static", RefType::get(ctx), {},
                                {named("field", strA(fref))}, ins.pc, loc);
        } else {
          clsObj = emitThrowing("jir.const_class", RefType::get(ctx), {},
                                {named("type", strA(comp))}, ins.pc, loc);
        }
        Operation *dimArr = emitThrowing("jir.filled_new_array", RefType::get(ctx), dimVals,
                                         {named("type", strA("[I"))}, ins.pc, loc);
        Operation *raw = emitThrowing(
            "jir.invoke", RefType::get(ctx), {clsObj->getResult(0), dimArr->getResult(0)},
            {named("kind", strA("static")),
             named("method", strA("Ljava/lang/reflect/Array;->newInstance(Ljava/lang/Class;[I)Ljava/lang/Object;"))},
            ins.pc, loc);
        Operation *casted = emitThrowing("jir.check_cast", RefType::get(ctx), {raw->getResult(0)},
                                         {named("type", strA(arrDesc))}, ins.pc, loc);
        push(casted->getResult(0));
        break;
      }
      default:
        error = llvm::formatv("unsupported JVM opcode 0x{0:x} at pc {1}", op, ins.pc).str();
        func.erase();
        return failure();
      }
    }

    if (!terminated) {
      if (bi + 1 < blocks.size() && blocks[bi + 1].visited) {
        auto fArgs = packEdgeArgs(blocks[bi + 1], locals, stack, funcLoc, false);
        cf::BranchOp::create(b, funcLoc, blocks[bi + 1].mlirBlock, fArgs);
      } else {
        if (fnResults.empty())
          ReturnOp::create(b, funcLoc, Value());
        else
          ReturnOp::create(b, funcLoc, defaultValueOf(b, funcLoc, fnResults[0]));
      }
    }
  }

  // In JVM bytecode, baload/bastore serve both byte[] and boolean[]. Now that
  // all blocks and edges exist, refine kind="byte" -> "boolean" when the array
  // has static descriptor "[Z".
  func.walk([&](Operation *op) {
    if (auto al = dyn_cast<AloadOp>(op); al && al.getKind() == "byte") {
      if (staticDescriptor(al.getArray()) == "[Z")
        al.setKind("boolean");
    } else if (auto as = dyn_cast<AstoreOp>(op); as && as.getKind() == "byte") {
      if (staticDescriptor(as.getArray()) == "[Z")
        as.setKind("boolean");
    }
  });

  return func;
}
