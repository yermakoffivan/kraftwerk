//===- Bytecode.cpp - Complete JVMS bytecode decoder & disassembler -------===//

#include "kraftwerk/Jvm/Bytecode.h"

#include "llvm/Support/Format.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/raw_ostream.h"

#include <cstring>

using namespace kraftwerk::jvm;
using llvm::Expected;
using llvm::createStringError;
using llvm::formatv;

llvm::StringRef kraftwerk::jvm::opcodeName(uint8_t op) {
  static const char *const kNames[202] = {
      "nop",             "aconst_null",     "iconst_m1",       "iconst_0",
      "iconst_1",        "iconst_2",        "iconst_3",        "iconst_4",
      "iconst_5",        "lconst_0",        "lconst_1",        "fconst_0",
      "fconst_1",        "fconst_2",        "dconst_0",        "dconst_1",
      "bipush",          "sipush",          "ldc",             "ldc_w",
      "ldc2_w",          "iload",           "lload",           "fload",
      "dload",           "aload",           "iload_0",         "iload_1",
      "iload_2",         "iload_3",         "lload_0",         "lload_1",
      "lload_2",         "lload_3",         "fload_0",         "fload_1",
      "fload_2",         "fload_3",         "dload_0",         "dload_1",
      "dload_2",         "dload_3",         "aload_0",         "aload_1",
      "aload_2",         "aload_3",         "iaload",          "laload",
      "faload",          "daload",          "aaload",          "baload",
      "caload",          "saload",          "istore",          "lstore",
      "fstore",          "dstore",          "astore",          "istore_0",
      "istore_1",        "istore_2",        "istore_3",        "lstore_0",
      "lstore_1",        "lstore_2",        "lstore_3",        "fstore_0",
      "fstore_1",        "fstore_2",        "fstore_3",        "dstore_0",
      "dstore_1",        "dstore_2",        "dstore_3",        "astore_0",
      "astore_1",        "astore_2",        "astore_3",        "iastore",
      "lastore",         "fastore",         "dastore",         "aastore",
      "bastore",         "castore",         "sastore",         "pop",
      "pop2",            "dup",             "dup_x1",          "dup_x2",
      "dup2",            "dup2_x1",         "dup2_x2",         "swap",
      "iadd",            "ladd",            "fadd",            "dadd",
      "isub",            "lsub",            "fsub",            "dsub",
      "imul",            "lmul",            "fmul",            "dmul",
      "idiv",            "ldiv",            "fdiv",            "ddiv",
      "irem",            "lrem",            "frem",            "drem",
      "ineg",            "lneg",            "fneg",            "dneg",
      "ishl",            "lshl",            "ishr",            "lshr",
      "iushr",           "lushr",           "iand",            "land",
      "ior",             "lor",             "ixor",            "lxor",
      "iinc",            "i2l",             "i2f",             "i2d",
      "l2i",             "l2f",             "l2d",             "f2i",
      "f2l",             "f2d",             "d2i",             "d2l",
      "d2f",             "i2b",             "i2c",             "i2s",
      "lcmp",            "fcmpl",           "fcmpg",           "dcmpl",
      "dcmpg",           "ifeq",            "ifne",            "iflt",
      "ifge",            "ifgt",            "ifle",            "if_icmpeq",
      "if_icmpne",       "if_icmplt",       "if_icmpge",       "if_icmpgt",
      "if_icmple",       "if_acmpeq",       "if_acmpne",       "goto",
      "jsr",             "ret",             "tableswitch",     "lookupswitch",
      "ireturn",         "lreturn",         "freturn",         "dreturn",
      "areturn",         "return",          "getstatic",       "putstatic",
      "getfield",        "putfield",        "invokevirtual",   "invokespecial",
      "invokestatic",    "invokeinterface", "invokedynamic",   "new",
      "newarray",        "anewarray",       "arraylength",     "athrow",
      "checkcast",       "instanceof",      "monitorenter",    "monitorexit",
      "wide",            "multianewarray",  "ifnull",          "ifnonnull",
      "goto_w",          "jsr_w",
  };
  return op < 202 ? llvm::StringRef(kNames[op]) : llvm::StringRef("");
}

Expected<std::vector<JvmInsn>>
kraftwerk::jvm::decodeBytecode(llvm::ArrayRef<uint8_t> code) {
  std::vector<JvmInsn> out;
  size_t pos = 0;
  size_t n = code.size();

  auto check = [&](size_t need) -> bool { return pos + need <= n; };
  auto u1 = [&]() -> uint8_t { return code[pos++]; };
  auto s1 = [&]() -> int8_t { return static_cast<int8_t>(code[pos++]); };
  auto u2 = [&]() -> uint16_t {
    uint16_t v = (static_cast<uint16_t>(code[pos]) << 8) | code[pos + 1];
    pos += 2;
    return v;
  };
  auto s2 = [&]() -> int16_t { return static_cast<int16_t>(u2()); };
  auto s4 = [&]() -> int32_t {
    uint32_t v = (static_cast<uint32_t>(code[pos]) << 24) |
                 (static_cast<uint32_t>(code[pos + 1]) << 16) |
                 (static_cast<uint32_t>(code[pos + 2]) << 8) | code[pos + 3];
    pos += 4;
    return static_cast<int32_t>(v);
  };

  while (pos < n) {
    uint32_t pc = static_cast<uint32_t>(pos);
    uint8_t op = u1();
    JvmInsn ins;
    ins.pc = pc;
    ins.opcode = op;

    switch (op) {
    case 0x10: // bipush
      if (!check(1)) return createStringError(llvm::inconvertibleErrorCode(), "truncated bipush at %u", pc);
      ins.imm = s1();
      break;
    case 0x11: // sipush
      if (!check(2)) return createStringError(llvm::inconvertibleErrorCode(), "truncated sipush at %u", pc);
      ins.imm = s2();
      break;
    case 0x12: // ldc
    case 0x15: case 0x16: case 0x17: case 0x18: case 0x19: // *load
    case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: // *store
    case 0xA9: // ret
    case 0xBC: // newarray
      if (!check(1)) return createStringError(llvm::inconvertibleErrorCode(), "truncated 1-byte operand at %u", pc);
      ins.imm = u1();
      break;
    case 0x13: case 0x14: // ldc_w, ldc2_w
    case 0xB2: case 0xB3: case 0xB4: case 0xB5: // get/put static/field
    case 0xB6: case 0xB7: case 0xB8: // invokevirtual/special/static
    case 0xBB: case 0xBD: case 0xC0: case 0xC1: // new, anewarray, checkcast, instanceof
      if (!check(2)) return createStringError(llvm::inconvertibleErrorCode(), "truncated u2 operand at %u", pc);
      ins.imm = u2();
      break;
    case 0x84: // iinc
      if (!check(2)) return createStringError(llvm::inconvertibleErrorCode(), "truncated iinc at %u", pc);
      ins.imm = u1();
      ins.imm2 = s1();
      break;
    case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: // if*
    case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: // if_icmp*
    case 0xA5: case 0xA6: // if_acmp*
    case 0xA7: case 0xA8: // goto, jsr
    case 0xC6: case 0xC7: // ifnull, ifnonnull
      if (!check(2)) return createStringError(llvm::inconvertibleErrorCode(), "truncated branch at %u", pc);
      ins.imm = static_cast<int32_t>(pc) + s2();
      break;
    case 0xC8: case 0xC9: // goto_w, jsr_w
      if (!check(4)) return createStringError(llvm::inconvertibleErrorCode(), "truncated wide branch at %u", pc);
      ins.imm = static_cast<int32_t>(pc) + s4();
      break;
    case 0xB9: // invokeinterface
      if (!check(4)) return createStringError(llvm::inconvertibleErrorCode(), "truncated invokeinterface at %u", pc);
      ins.imm = u2();
      ins.imm2 = u1();
      (void)u1(); // reserved 0
      break;
    case 0xBA: // invokedynamic
      if (!check(4)) return createStringError(llvm::inconvertibleErrorCode(), "truncated invokedynamic at %u", pc);
      ins.imm = u2();
      (void)u2(); // reserved 0, 0
      break;
    case 0xC5: // multianewarray
      if (!check(3)) return createStringError(llvm::inconvertibleErrorCode(), "truncated multianewarray at %u", pc);
      ins.imm = u2();
      ins.imm2 = u1();
      break;
    case 0xAA: { // tableswitch
      size_t pad = (4 - (pos & 3)) & 3;
      if (!check(pad + 12))
        return createStringError(llvm::inconvertibleErrorCode(), "truncated tableswitch at %u", pc);
      pos += pad;
      int32_t def = static_cast<int32_t>(pc) + s4();
      int32_t low = s4();
      int32_t high = s4();
      if (high < low || static_cast<int64_t>(high) - low > 1000000)
        return createStringError(llvm::inconvertibleErrorCode(), "invalid tableswitch range at %u", pc);
      uint32_t cnt = static_cast<uint32_t>(high - low) + 1;
      if (!check(static_cast<size_t>(cnt) * 4))
        return createStringError(llvm::inconvertibleErrorCode(), "truncated tableswitch targets at %u", pc);
      ins.imm = def;
      ins.imm2 = low;
      ins.imm3 = high;
      ins.switchCases.reserve(cnt);
      for (uint32_t i = 0; i < cnt; ++i)
        ins.switchCases.push_back({low + static_cast<int32_t>(i), static_cast<int32_t>(pc) + s4()});
      break;
    }
    case 0xAB: { // lookupswitch
      size_t pad = (4 - (pos & 3)) & 3;
      if (!check(pad + 8))
        return createStringError(llvm::inconvertibleErrorCode(), "truncated lookupswitch at %u", pc);
      pos += pad;
      int32_t def = static_cast<int32_t>(pc) + s4();
      int32_t npairs = s4();
      if (npairs < 0 || npairs > 1000000)
        return createStringError(llvm::inconvertibleErrorCode(), "invalid lookupswitch npairs at %u", pc);
      if (!check(static_cast<size_t>(npairs) * 8))
        return createStringError(llvm::inconvertibleErrorCode(), "truncated lookupswitch pairs at %u", pc);
      ins.imm = def;
      ins.switchCases.reserve(static_cast<size_t>(npairs));
      for (int32_t i = 0; i < npairs; ++i) {
        int32_t key = s4();
        int32_t tgt = static_cast<int32_t>(pc) + s4();
        ins.switchCases.push_back({key, tgt});
      }
      break;
    }
    case 0xC4: { // wide
      if (!check(3))
        return createStringError(llvm::inconvertibleErrorCode(), "truncated wide at %u", pc);
      uint8_t sub = u1();
      ins.opcode = sub;
      ins.isWide = true;
      if (sub == 0x84) { // wide iinc
        if (!check(4))
          return createStringError(llvm::inconvertibleErrorCode(), "truncated wide iinc at %u", pc);
        ins.imm = u2();
        ins.imm2 = s2();
      } else if (sub == 0x15 || sub == 0x16 || sub == 0x17 || sub == 0x18 || sub == 0x19 ||
                 sub == 0x36 || sub == 0x37 || sub == 0x38 || sub == 0x39 || sub == 0x3A ||
                 sub == 0xA9) {
        ins.imm = u2();
      } else {
        return createStringError(llvm::inconvertibleErrorCode(), "invalid wide sub-opcode 0x%x at %u", sub, pc);
      }
      break;
    }
    default:
      if (op >= 202)
        return createStringError(llvm::inconvertibleErrorCode(), "invalid JVM opcode 0x%x at %u", op, pc);
      break;
    }

    ins.size = static_cast<uint32_t>(pos) - pc;
    out.push_back(std::move(ins));
  }
  return out;
}

namespace {

std::string formatAccess(uint16_t a, bool isMethod) {
  std::string s;
  auto add = [&](const char *w) { if (!s.empty()) s += ' '; s += w; };
  if (a & acc::Public) add("public");
  if (a & acc::Private) add("private");
  if (a & acc::Protected) add("protected");
  if (a & acc::Static) add("static");
  if (a & acc::Final) add("final");
  if (isMethod && (a & acc::Synchronized)) add("synchronized");
  if (isMethod && (a & acc::Native)) add("native");
  if (a & acc::Abstract) add("abstract");
  if (a & acc::Synthetic) add("synthetic");
  return s;
}

std::string formatCpComment(const ClassFile &cls, uint16_t idx) {
  const CpEntry *e = cls.cpAt(idx);
  if (!e)
    return "";
  switch (e->tag) {
  case CpTag::Integer:
    return "int " + std::to_string(static_cast<int32_t>(e->bits));
  case CpTag::Float: {
    float f = 0;
    uint32_t b = static_cast<uint32_t>(e->bits);
    std::memcpy(&f, &b, 4);
    return "float " + std::to_string(f);
  }
  case CpTag::Long:
    return "long " + std::to_string(static_cast<int64_t>(e->bits)) + "L";
  case CpTag::Double: {
    double d = 0;
    std::memcpy(&d, &e->bits, 8);
    return "double " + std::to_string(d);
  }
  case CpTag::String:
    return "String \"" + cls.cpUtf8(e->idx1) + "\"";
  case CpTag::Class:
    return "class " + cls.cpUtf8(e->idx1);
  case CpTag::Fieldref:
  case CpTag::Methodref:
  case CpTag::InterfaceMethodref: {
    std::string owner, name, desc;
    if (cls.cpMemberRef(idx, owner, name, desc)) {
      const char *k = e->tag == CpTag::Fieldref ? "Field"
                      : e->tag == CpTag::InterfaceMethodref ? "InterfaceMethod"
                                                            : "Method";
      return std::string(k) + " " + owner + "." + name + ":" + desc;
    }
    return "";
  }
  case CpTag::InvokeDynamic: {
    std::string name, desc;
    cls.cpNameAndType(e->idx2, name, desc);
    std::string res = "InvokeDynamic #" + std::to_string(e->idx1) + ":" + name + ":" + desc;
    if (e->idx1 < cls.bootstrapMethods.size()) {
      std::string bsm = cls.formatMethodHandle(cls.bootstrapMethods[e->idx1].methodHandleIdx);
      if (!bsm.empty())
        res += " (" + bsm + ")";
    }
    return res;
  }
  case CpTag::Dynamic: {
    std::string name, desc;
    cls.cpNameAndType(e->idx2, name, desc);
    return "Dynamic #" + std::to_string(e->idx1) + ":" + name + ":" + desc;
  }
  case CpTag::MethodType:
    return "MethodType " + cls.cpUtf8(e->idx1);
  case CpTag::MethodHandle:
    return "MethodHandle " + cls.formatMethodHandle(idx);
  default:
    return "";
  }
}

const char *atypeName(int32_t atype) {
  switch (atype) {
  case 4: return "boolean";
  case 5: return "char";
  case 6: return "float";
  case 7: return "double";
  case 8: return "byte";
  case 9: return "short";
  case 10: return "int";
  case 11: return "long";
  default: return "?";
  }
}

} // namespace

std::string kraftwerk::jvm::printMethodBytecode(const ClassFile &cls, const MethodInfo &m) {
  std::string out;
  llvm::raw_string_ostream os(out);
  std::string accStr = formatAccess(m.access, /*isMethod=*/true);
  if (!accStr.empty())
    os << accStr << " ";
  os << m.name << m.descriptor << "\n";
  if (!m.code) {
    os << "  // no Code attribute (abstract or native)\n";
    return out;
  }
  const CodeAttr &ca = *m.code;
  os << "  Code: max_stack=" << ca.maxStack << ", max_locals=" << ca.maxLocals
     << ", code_length=" << ca.code.size() << "\n";
  auto decoded = decodeBytecode(ca.code);
  if (!decoded) {
    os << "  // decode error: " << llvm::toString(decoded.takeError()) << "\n";
    return out;
  }
  for (const JvmInsn &ins : *decoded) {
    os << llvm::format("  %4u: ", ins.pc);
    if (ins.isWide)
      os << "wide ";
    os << opcodeName(ins.opcode);
    uint8_t op = ins.opcode;
    if (op == 0x10 || op == 0x11) {
      os << " " << ins.imm;
    } else if (op == 0x15 || op == 0x16 || op == 0x17 || op == 0x18 || op == 0x19 ||
               op == 0x36 || op == 0x37 || op == 0x38 || op == 0x39 || op == 0x3A ||
               op == 0xA9) {
      os << " " << ins.imm;
    } else if (op == 0x84) {
      os << " " << ins.imm << ", " << ins.imm2;
    } else if (op == 0xBC) {
      os << " " << atypeName(ins.imm);
    } else if (op == 0x12 || op == 0x13 || op == 0x14 ||
               (op >= 0xB2 && op <= 0xBA) ||
               op == 0xBB || op == 0xBD || op == 0xC0 || op == 0xC1 || op == 0xC5) {
      os << " #" << ins.imm;
      if (op == 0xB9 || op == 0xC5)
        os << ", " << ins.imm2;
      std::string cm = formatCpComment(cls, static_cast<uint16_t>(ins.imm));
      if (!cm.empty())
        os << "  // " << cm;
    } else if ((op >= 0x99 && op <= 0xA8) || op == 0xC6 || op == 0xC7 ||
               op == 0xC8 || op == 0xC9) {
      os << " " << ins.imm;
    } else if (op == 0xAA || op == 0xAB) {
      os << " { // default: " << ins.imm << "\n";
      for (const SwitchCase &sc : ins.switchCases)
        os << "          " << sc.match << ": " << sc.targetPc << "\n";
      os << "          default: " << ins.imm << "\n        }";
    }
    os << "\n";
  }
  if (!ca.exceptions.empty()) {
    os << "  Exception table:\n";
    os << "    from    to  target type\n";
    for (const ExceptionHandler &eh : ca.exceptions) {
      os << llvm::format("    %4u  %4u  %6u ", eh.startPc, eh.endPc, eh.handlerPc)
         << (eh.catchType.empty() ? "any" : eh.catchType) << "\n";
    }
  }
  return out;
}

std::string kraftwerk::jvm::printClassBytecode(const ClassFile &cls) {
  std::string out;
  llvm::raw_string_ostream os(out);
  std::string accStr = formatAccess(cls.access, /*isMethod=*/false);
  if (!accStr.empty())
    os << accStr << " ";
  os << ((cls.access & acc::Interface) ? "interface " : "class ") << cls.thisClass;
  if (!cls.superClass.empty())
    os << " extends " << cls.superClass;
  if (!cls.interfaces.empty()) {
    os << " implements ";
    for (size_t i = 0; i < cls.interfaces.size(); ++i)
      os << (i ? ", " : "") << cls.interfaces[i];
  }
  os << " // version " << cls.majorVersion << "." << cls.minorVersion;
  if (!cls.sourceFile.empty())
    os << " (" << cls.sourceFile << ")";
  os << "\n{\n";
  for (const FieldInfo &f : cls.fields) {
    std::string fa = formatAccess(f.access, false);
    os << "  " << (fa.empty() ? "" : fa + " ") << f.name << " : " << f.descriptor << ";\n";
  }
  if (!cls.fields.empty() && !cls.methods.empty())
    os << "\n";
  for (const MethodInfo &m : cls.methods)
    os << printMethodBytecode(cls, m) << "\n";
  os << "}\n";
  return out;
}
