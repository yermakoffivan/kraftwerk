//===- Decoder.cpp - Standalone RFC 9669 eBPF instruction decoder ---------===//

#include "kraftwerk/Target/BPF/Decoder.h"
#include "kraftwerk/Target/BPF/Helpers.h"

#include "llvm/Support/FormatVariadic.h"

using namespace kraftwerk::bpf;

namespace {

uint16_t readU16(const uint8_t *p, bool be) {
  return be ? uint16_t((uint16_t(p[0]) << 8) | p[1])
            : uint16_t(p[0] | (uint16_t(p[1]) << 8));
}

uint32_t readU32(const uint8_t *p, bool be) {
  return be ? ((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
               (uint32_t(p[2]) << 8) | uint32_t(p[3]))
            : (uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
               (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24));
}

const char *sizeSuffix(uint8_t sz) {
  switch (sz) {
  case B: return "b";
  case H: return "h";
  case W: return "w";
  case DW: return "dw";
  }
  return "?";
}

const char *regName(uint8_t r, bool is32) {
  static const char *const kR64[11] = {"r0", "r1", "r2", "r3", "r4", "r5",
                                       "r6", "r7", "r8", "r9", "r10"};
  static const char *const kR32[11] = {"w0", "w1", "w2", "w3", "w4", "w5",
                                       "w6", "w7", "w8", "w9", "w10"};
  if (r > 10)
    return "r?";
  return is32 ? kR32[r] : kR64[r];
}

std::string fmtOff(int16_t off) {
  if (off == 0)
    return "";
  if (off < 0)
    return llvm::formatv("-0x{0:x-}", -int64_t(off)).str();
  return llvm::formatv("+0x{0:x-}", int64_t(off)).str();
}

std::string fmtSignedHex(int64_t v) {
  if (v < 0)
    return llvm::formatv("-0x{0:x-}", -v).str();
  return llvm::formatv("0x{0:x-}", v).str();
}

const char *aluMnemonic(uint8_t op, int16_t off, bool is64) {
  switch (op) {
  case ADD: return is64 ? "add64" : "add32";
  case SUB: return is64 ? "sub64" : "sub32";
  case MUL: return is64 ? "mul64" : "mul32";
  case DIV:
    if (off == 1)
      return is64 ? "sdiv64" : "sdiv32";
    return is64 ? "div64" : "div32";
  case OR: return is64 ? "or64" : "or32";
  case AND: return is64 ? "and64" : "and32";
  case LSH: return is64 ? "lsh64" : "lsh32";
  case RSH: return is64 ? "rsh64" : "rsh32";
  case NEG: return is64 ? "neg64" : "neg32";
  case MOD:
    if (off == 1)
      return is64 ? "smod64" : "smod32";
    return is64 ? "mod64" : "mod32";
  case XOR: return is64 ? "xor64" : "xor32";
  case MOV:
    if (off == 8 || off == 16 || off == 32)
      return is64 ? "movsx64" : "movsx32";
    return is64 ? "mov64" : "mov32";
  case ARSH: return is64 ? "arsh64" : "arsh32";
  default: return nullptr;
  }
}

const char *jmpMnemonic(uint8_t op, bool is32) {
  switch (op) {
  case JEQ: return is32 ? "jeq32" : "jeq";
  case JGT: return is32 ? "jgt32" : "jgt";
  case JGE: return is32 ? "jge32" : "jge";
  case JSET: return is32 ? "jset32" : "jset";
  case JNE: return is32 ? "jne32" : "jne";
  case JSGT: return is32 ? "jsgt32" : "jsgt";
  case JSGE: return is32 ? "jsge32" : "jsge";
  case JLT: return is32 ? "jlt32" : "jlt";
  case JLE: return is32 ? "jle32" : "jle";
  case JSLT: return is32 ? "jslt32" : "jslt";
  case JSLE: return is32 ? "jsle32" : "jsle";
  default: return nullptr;
  }
}

} // namespace

std::optional<uint64_t> DecodedInsn::branchTarget(uint64_t addr) const {
  if (!valid)
    return std::nullopt;
  if (opcode == (JMP | JA))
    return uint64_t(int64_t(addr) + 8 + int64_t(offset) * 8);
  if (opcode == (JMP32 | JA))
    return uint64_t(int64_t(addr) + 8 + int64_t(imm) * 8);
  if (isCondJump())
    return uint64_t(int64_t(addr) + 8 + int64_t(offset) * 8);
  if (isSubprogCall())
    return uint64_t(int64_t(addr) + 8 + int64_t(imm) * 8);
  return std::nullopt;
}

DecodedInsn kraftwerk::bpf::decode(llvm::ArrayRef<uint8_t> bytes,
                                   bool bigEndian) {
  DecodedInsn out;
  if (bytes.size() < 8)
    return out;
  out.opcode = bytes[0];
  uint8_t regs = bytes[1];
  out.dst = bigEndian ? ((regs >> 4) & 0xf) : (regs & 0xf);
  out.src = bigEndian ? (regs & 0xf) : ((regs >> 4) & 0xf);
  out.offset = int16_t(readU16(bytes.data() + 2, bigEndian));
  out.imm = int32_t(readU32(bytes.data() + 4, bigEndian));
  out.length = 8;

  // Validate basic register bounds (except pseudo tags on lddw / call / exit).
  uint8_t c = out.cls();
  if (out.isLddw()) {
    if (bytes.size() < 16 || out.dst > 10 || out.src > 6)
      return out;
    uint32_t hi = readU32(bytes.data() + 12, bigEndian);
    out.imm64 = (uint64_t(hi) << 32) | uint32_t(out.imm);
    out.length = 16;
    out.valid = true;
    return out;
  }

  switch (c) {
  case ALU:
  case ALU64: {
    uint8_t o = out.op();
    if (out.dst > 10)
      return out;
    if (o == END) {
      if (out.imm != 16 && out.imm != 32 && out.imm != 64)
        return out;
      if (c == ALU64 && out.srcKind() != K)
        return out;
      out.valid = true;
      return out;
    }
    if (o == NEG) {
      if (out.srcKind() != K || out.src != 0)
        return out;
      out.valid = true;
      return out;
    }
    if (!aluMnemonic(o, out.offset, c == ALU64))
      return out;
    if (out.srcKind() == X && out.src > 10)
      return out;
    out.valid = true;
    return out;
  }
  case JMP:
  case JMP32: {
    uint8_t o = out.op();
    if (c == JMP && o == EXIT) {
      out.valid = (out.srcKind() == K);
      return out;
    }
    if (c == JMP && o == CALL) {
      out.valid = (out.srcKind() == K && out.src <= 2);
      return out;
    }
    if (o == JA) {
      out.valid = (out.srcKind() == K);
      return out;
    }
    if (!jmpMnemonic(o, c == JMP32))
      return out;
    if (out.dst > 10 || (out.srcKind() == X && out.src > 10))
      return out;
    out.valid = true;
    return out;
  }
  case LDX: {
    uint8_t m = out.mode();
    if (m != MEM && m != MEMSX)
      return out;
    if (m == MEMSX && out.sizeCode() == DW)
      return out;
    if (out.dst > 10 || out.src > 10)
      return out;
    out.valid = true;
    return out;
  }
  case ST: {
    if (out.mode() != MEM || out.dst > 10)
      return out;
    out.valid = true;
    return out;
  }
  case STX: {
    uint8_t m = out.mode();
    if (m == MEM) {
      if (out.dst > 10 || out.src > 10)
        return out;
      out.valid = true;
      return out;
    }
    if (m == ATOMIC) {
      if (out.sizeCode() != W && out.sizeCode() != DW)
        return out;
      if (out.dst > 10 || out.src > 10)
        return out;
      int32_t aop = out.imm & ~ATOMIC_FETCH;
      bool known = (aop == ATOMIC_ADD || aop == ATOMIC_OR ||
                    aop == ATOMIC_AND || aop == ATOMIC_XOR ||
                    out.imm == ATOMIC_XCHG || out.imm == ATOMIC_CMPXCHG);
      out.valid = known;
      return out;
    }
    return out;
  }
  case LD: {
    uint8_t m = out.mode();
    if ((m == ABS || m == IND) && out.sizeCode() != DW) {
      if (m == IND && out.src > 10)
        return out;
      out.valid = true;
      return out;
    }
    return out;
  }
  }
  return out;
}

std::string kraftwerk::bpf::format(const DecodedInsn &in, uint64_t addr,
                                   std::string *mnemonicOut) {
  auto finish = [&](std::string mn, std::string ops) {
    if (mnemonicOut)
      *mnemonicOut = mn;
    return ops.empty() ? mn : (mn + " " + ops);
  };
  if (!in.valid)
    return finish(".quad", llvm::formatv("0x{0:x-16}", uint64_t(in.opcode)).str());

  if (in.isLddw()) {
    const char *tag = "";
    switch (in.src) {
    case 1: tag = "map_fd "; break;
    case 2: tag = "map_val "; break;
    case 3: tag = "btf_id "; break;
    case 4: tag = "func "; break;
    case 5: tag = "map_idx "; break;
    case 6: tag = "map_idx_val "; break;
    default: break;
    }
    return finish("lddw",
                  llvm::formatv("{0}, {1}0x{2:x-}", regName(in.dst, false), tag,
                                in.imm64)
                      .str());
  }

  uint8_t c = in.cls();
  switch (c) {
  case ALU:
  case ALU64: {
    bool is64 = (c == ALU64);
    uint8_t o = in.op();
    if (o == END) {
      std::string mn =
          is64 ? llvm::formatv("bswap{0}", in.imm).str()
               : llvm::formatv("{0}{1}", in.srcKind() == X ? "be" : "le",
                               in.imm)
                     .str();
      return finish(mn, regName(in.dst, false));
    }
    if (o == NEG)
      return finish(is64 ? "neg64" : "neg32", regName(in.dst, !is64));
    const char *mn = aluMnemonic(o, in.offset, is64);
    std::string rhs =
        in.srcKind() == X ? std::string(regName(in.src, !is64))
                          : fmtSignedHex(int64_t(in.imm));
    if (o == MOV && (in.offset == 8 || in.offset == 16 || in.offset == 32)) {
      std::string sxMn =
          llvm::formatv("movsx{0}_{1}", is64 ? 64 : 32, in.offset).str();
      return finish(sxMn, llvm::formatv("{0}, {1}", regName(in.dst, !is64), rhs)
                              .str());
    }
    return finish(mn, llvm::formatv("{0}, {1}", regName(in.dst, !is64), rhs)
                          .str());
  }
  case JMP:
  case JMP32: {
    uint8_t o = in.op();
    if (in.isExit())
      return finish("exit", "");
    if (in.isCall()) {
      if (in.isSubprogCall()) {
        uint64_t t = *in.branchTarget(addr);
        return finish("call", llvm::formatv("0x{0:x-}", t).str());
      }
      if (in.isHelperCall()) {
        if (const HelperInfo *h = lookupHelper(in.imm))
          return finish("call",
                        llvm::formatv("{0} ; #{1}", h->name, in.imm).str());
        return finish("call", llvm::formatv("helper#{0}", in.imm).str());
      }
      return finish("call", llvm::formatv("kfunc#{0}", in.imm).str());
    }
    if (in.isUncondJump()) {
      uint64_t t = *in.branchTarget(addr);
      return finish("ja", llvm::formatv("0x{0:x-}", t).str());
    }
    bool is32 = (c == JMP32);
    const char *mn = jmpMnemonic(o, is32);
    uint64_t t = *in.branchTarget(addr);
    std::string rhs = in.srcKind() == X ? std::string(regName(in.src, is32))
                                        : fmtSignedHex(int64_t(in.imm));
    return finish(
        mn, llvm::formatv("{0}, {1}, 0x{2:x-}", regName(in.dst, is32), rhs, t)
                .str());
  }
  case LDX: {
    bool sx = (in.mode() == MEMSX);
    std::string mn =
        llvm::formatv("{0}{1}", sx ? "ldxs" : "ldx", sizeSuffix(in.sizeCode()))
            .str();
    return finish(mn, llvm::formatv("{0}, [{1}{2}]", regName(in.dst, false),
                                    regName(in.src, false), fmtOff(in.offset))
                          .str());
  }
  case ST: {
    std::string mn = llvm::formatv("st{0}", sizeSuffix(in.sizeCode())).str();
    return finish(mn, llvm::formatv("[{0}{1}], {2}", regName(in.dst, false),
                                    fmtOff(in.offset),
                                    fmtSignedHex(int64_t(in.imm)))
                          .str());
  }
  case STX: {
    if (in.mode() == MEM) {
      std::string mn = llvm::formatv("stx{0}", sizeSuffix(in.sizeCode())).str();
      return finish(mn, llvm::formatv("[{0}{1}], {2}", regName(in.dst, false),
                                      fmtOff(in.offset),
                                      regName(in.src, in.sizeCode() != DW))
                            .str());
    }
    // ATOMIC
    bool is64 = (in.sizeCode() == DW);
    bool fetch = (in.imm & ATOMIC_FETCH) != 0;
    const char *opStr = "add";
    if (in.imm == ATOMIC_XCHG)
      opStr = "xchg";
    else if (in.imm == ATOMIC_CMPXCHG)
      opStr = "cmpxchg";
    else {
      switch (in.imm & ~ATOMIC_FETCH) {
      case ATOMIC_OR: opStr = "or"; break;
      case ATOMIC_AND: opStr = "and"; break;
      case ATOMIC_XOR: opStr = "xor"; break;
      default: opStr = "add"; break;
      }
    }
    std::string mn = llvm::formatv("lock_{0}{1}{2}", opStr,
                                   (fetch && in.imm != ATOMIC_XCHG &&
                                    in.imm != ATOMIC_CMPXCHG)
                                       ? "_fetch"
                                       : "",
                                   is64 ? "64" : "32")
                         .str();
    return finish(mn, llvm::formatv("[{0}{1}], {2}", regName(in.dst, false),
                                    fmtOff(in.offset), regName(in.src, !is64))
                          .str());
  }
  case LD: {
    bool ind = (in.mode() == IND);
    std::string mn =
        llvm::formatv("ld{0}{1}", ind ? "ind" : "abs", sizeSuffix(in.sizeCode()))
            .str();
    if (ind)
      return finish(
          mn, llvm::formatv("r0, skb[{0}+{1}]", regName(in.src, false),
                            fmtSignedHex(int64_t(in.imm)))
                  .str());
    return finish(
        mn, llvm::formatv("r0, skb[{0}]", fmtSignedHex(int64_t(in.imm))).str());
  }
  }
  return finish(".quad", "0");
}
