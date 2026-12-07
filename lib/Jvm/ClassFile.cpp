//===- ClassFile.cpp - Hardened JVM .class file parser --------------------===//

#include "kraftwerk/Jvm/ClassFile.h"

#include "llvm/Support/FormatVariadic.h"

#include <cstring>

using namespace kraftwerk::jvm;
using llvm::Error;
using llvm::Expected;
using llvm::createStringError;
using llvm::formatv;

namespace {

Error classErr(size_t off, llvm::StringRef msg) {
  return createStringError(llvm::inconvertibleErrorCode(),
                           formatv("classfile parse error at 0x{0:x}: {1}", off, msg).str());
}

struct Reader {
  llvm::ArrayRef<uint8_t> buf;
  size_t pos = 0;

  explicit Reader(llvm::ArrayRef<uint8_t> b) : buf(b) {}
  size_t remaining() const { return pos <= buf.size() ? buf.size() - pos : 0; }

  Expected<uint8_t> u1() {
    if (remaining() < 1)
      return classErr(pos, "unexpected end of classfile");
    return buf[pos++];
  }
  Expected<uint16_t> u2() {
    if (remaining() < 2)
      return classErr(pos, "unexpected end of classfile");
    uint16_t v = (static_cast<uint16_t>(buf[pos]) << 8) | buf[pos + 1];
    pos += 2;
    return v;
  }
  Expected<uint32_t> u4() {
    if (remaining() < 4)
      return classErr(pos, "unexpected end of classfile");
    uint32_t v = (static_cast<uint32_t>(buf[pos]) << 24) |
                 (static_cast<uint32_t>(buf[pos + 1]) << 16) |
                 (static_cast<uint32_t>(buf[pos + 2]) << 8) | buf[pos + 3];
    pos += 4;
    return v;
  }
  Expected<llvm::ArrayRef<uint8_t>> bytes(size_t n) {
    if (n > remaining())
      return classErr(pos, "truncated byte slice");
    auto s = buf.slice(pos, n);
    pos += n;
    return s;
  }
};

std::string decodeModifiedUtf8(llvm::ArrayRef<uint8_t> raw) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == 0xC0 && i + 1 < raw.size() && raw[i + 1] == 0x80) {
      out.push_back('\0');
      ++i;
    } else {
      out.push_back(static_cast<char>(raw[i]));
    }
  }
  return out;
}

} // namespace

bool ClassFile::hasClassMagic(llvm::ArrayRef<uint8_t> b) {
  if (b.size() < 10)
    return false;
  if (b[0] != 0xCA || b[1] != 0xFE || b[2] != 0xBA || b[3] != 0xBE)
    return false;
  // Mach-O universal binaries also start with 0xCAFEBABE, followed by a
  // big-endian u32 nfat_arch (typically 1..20). Java class files store
  // u16 minor_version (0 or 65535) and u16 major_version (45..80).
  uint16_t major = (static_cast<uint16_t>(b[6]) << 8) | b[7];
  return major >= 45 && major <= 80;
}

std::string ClassFile::cpUtf8(uint16_t idx) const {
  if (const CpEntry *e = cpAt(idx); e && e->tag == CpTag::Utf8)
    return e->utf8;
  return "";
}

std::string ClassFile::cpClass(uint16_t idx) const {
  if (const CpEntry *e = cpAt(idx); e && e->tag == CpTag::Class)
    return cpUtf8(e->idx1);
  return "";
}

std::string ClassFile::cpClassDescriptor(uint16_t idx) const {
  return internalToDescriptor(cpClass(idx));
}

std::string ClassFile::cpString(uint16_t idx) const {
  if (const CpEntry *e = cpAt(idx); e && e->tag == CpTag::String)
    return cpUtf8(e->idx1);
  return "";
}

bool ClassFile::cpNameAndType(uint16_t idx, std::string &name, std::string &desc) const {
  const CpEntry *e = cpAt(idx);
  if (!e || e->tag != CpTag::NameAndType)
    return false;
  name = cpUtf8(e->idx1);
  desc = cpUtf8(e->idx2);
  return true;
}

bool ClassFile::cpMemberRef(uint16_t idx, std::string &owner, std::string &name,
                            std::string &desc) const {
  const CpEntry *e = cpAt(idx);
  if (!e || (e->tag != CpTag::Fieldref && e->tag != CpTag::Methodref &&
             e->tag != CpTag::InterfaceMethodref))
    return false;
  owner = cpClass(e->idx1);
  return cpNameAndType(e->idx2, name, desc);
}

std::string ClassFile::formatMethodHandle(uint16_t idx) const {
  const CpEntry *e = cpAt(idx);
  if (!e || e->tag != CpTag::MethodHandle)
    return "";
  std::string owner, name, desc;
  if (!cpMemberRef(e->idx1, owner, name, desc))
    return "";
  const char *kind = "invoke-static";
  bool isField = false;
  switch (e->refKind) {
  case 1: kind = "instance-get"; isField = true; break;
  case 2: kind = "static-get"; isField = true; break;
  case 3: kind = "instance-put"; isField = true; break;
  case 4: kind = "static-put"; isField = true; break;
  case 5: kind = "invoke-virtual"; break;
  case 6: kind = "invoke-static"; break;
  case 7: kind = "invoke-direct"; break;
  case 8: kind = "invoke-constructor"; break;
  case 9: kind = "invoke-interface"; break;
  default: break;
  }
  std::string sep = isField ? ":" : "";
  return std::string(kind) + " " + internalToDescriptor(owner) + "->" + name + sep + desc;
}

Expected<std::unique_ptr<ClassFile>> ClassFile::parse(llvm::ArrayRef<uint8_t> bytes) {
  if (!hasClassMagic(bytes))
    return classErr(0, "not a Java class file");

  Reader r(bytes);
  r.pos = 4; // skip verified 0xCAFEBABE magic
  auto minor = r.u2(); if (!minor) return minor.takeError();
  auto major = r.u2(); if (!major) return major.takeError();
  auto cpCount = r.u2(); if (!cpCount) return cpCount.takeError();
  if (*cpCount == 0)
    return classErr(8, "zero constant pool count");

  auto cf = std::make_unique<ClassFile>();
  cf->minorVersion = *minor;
  cf->majorVersion = *major;
  cf->cp.resize(*cpCount);

  for (uint32_t i = 1; i < *cpCount; ++i) {
    auto tagB = r.u1(); if (!tagB) return tagB.takeError();
    CpEntry e;
    e.tag = static_cast<CpTag>(*tagB);
    switch (e.tag) {
    case CpTag::Utf8: {
      auto len = r.u2(); if (!len) return len.takeError();
      auto raw = r.bytes(*len); if (!raw) return raw.takeError();
      e.utf8 = decodeModifiedUtf8(*raw);
      break;
    }
    case CpTag::Integer:
    case CpTag::Float: {
      auto v = r.u4(); if (!v) return v.takeError();
      e.bits = *v;
      break;
    }
    case CpTag::Long:
    case CpTag::Double: {
      auto hi = r.u4(); if (!hi) return hi.takeError();
      auto lo = r.u4(); if (!lo) return lo.takeError();
      e.bits = (static_cast<uint64_t>(*hi) << 32) | *lo;
      cf->cp[i] = std::move(e);
      ++i; // Long/Double consume 2 constant-pool slots per JVMS §4.4.5
      if (i >= *cpCount)
        return classErr(r.pos, "wide constant pool entry overflows table");
      continue;
    }
    case CpTag::Class:
    case CpTag::String:
    case CpTag::MethodType:
    case CpTag::Module:
    case CpTag::Package: {
      auto idx = r.u2(); if (!idx) return idx.takeError();
      e.idx1 = *idx;
      break;
    }
    case CpTag::Fieldref:
    case CpTag::Methodref:
    case CpTag::InterfaceMethodref:
    case CpTag::NameAndType:
    case CpTag::Dynamic:
    case CpTag::InvokeDynamic: {
      auto a = r.u2(); if (!a) return a.takeError();
      auto b = r.u2(); if (!b) return b.takeError();
      e.idx1 = *a;
      e.idx2 = *b;
      break;
    }
    case CpTag::MethodHandle: {
      auto rk = r.u1(); if (!rk) return rk.takeError();
      auto ri = r.u2(); if (!ri) return ri.takeError();
      e.refKind = *rk;
      e.idx1 = *ri;
      break;
    }
    default:
      return classErr(r.pos - 1, formatv("unknown constant pool tag {0}", *tagB).str());
    }
    cf->cp[i] = std::move(e);
  }

  auto access = r.u2(); if (!access) return access.takeError();
  auto thisIdx = r.u2(); if (!thisIdx) return thisIdx.takeError();
  auto superIdx = r.u2(); if (!superIdx) return superIdx.takeError();
  cf->access = *access;
  cf->thisClass = cf->cpClass(*thisIdx);
  if (*superIdx != 0)
    cf->superClass = cf->cpClass(*superIdx);

  auto ifaceCount = r.u2(); if (!ifaceCount) return ifaceCount.takeError();
  cf->interfaces.reserve(*ifaceCount);
  for (uint16_t i = 0; i < *ifaceCount; ++i) {
    auto ii = r.u2(); if (!ii) return ii.takeError();
    cf->interfaces.push_back(cf->cpClass(*ii));
  }

  auto parseCodeAttr = [&](llvm::ArrayRef<uint8_t> attrData) -> Expected<CodeAttr> {
    Reader cr(attrData);
    CodeAttr ca;
    auto ms = cr.u2(); if (!ms) return ms.takeError();
    auto ml = cr.u2(); if (!ml) return ml.takeError();
    auto clen = cr.u4(); if (!clen) return clen.takeError();
    auto cbytes = cr.bytes(*clen); if (!cbytes) return cbytes.takeError();
    ca.maxStack = *ms;
    ca.maxLocals = *ml;
    ca.code.assign(cbytes->begin(), cbytes->end());

    auto exCount = cr.u2(); if (!exCount) return exCount.takeError();
    ca.exceptions.reserve(*exCount);
    for (uint16_t e = 0; e < *exCount; ++e) {
      auto sp = cr.u2(); if (!sp) return sp.takeError();
      auto ep = cr.u2(); if (!ep) return ep.takeError();
      auto hp = cr.u2(); if (!hp) return hp.takeError();
      auto ct = cr.u2(); if (!ct) return ct.takeError();
      ExceptionHandler eh;
      eh.startPc = *sp;
      eh.endPc = *ep;
      eh.handlerPc = *hp;
      eh.catchTypeIdx = *ct;
      if (*ct != 0)
        eh.catchType = cf->cpClass(*ct);
      ca.exceptions.push_back(std::move(eh));
    }

    auto subAttrs = cr.u2(); if (!subAttrs) return subAttrs.takeError();
    for (uint16_t a = 0; a < *subAttrs; ++a) {
      auto ni = cr.u2(); if (!ni) return ni.takeError();
      auto alen = cr.u4(); if (!alen) return alen.takeError();
      auto adata = cr.bytes(*alen); if (!adata) return adata.takeError();
      std::string aname = cf->cpUtf8(*ni);
      if (aname == "LineNumberTable") {
        Reader lr(*adata);
        if (auto n = lr.u2()) {
          for (uint16_t k = 0; k < *n; ++k) {
            auto sp = lr.u2(), ln = lr.u2();
            if (!sp || !ln) {
              if (!sp) llvm::consumeError(sp.takeError());
              if (!ln) llvm::consumeError(ln.takeError());
              break;
            }
            ca.lineNumbers.push_back({*sp, *ln});
          }
        } else {
          llvm::consumeError(n.takeError());
        }
      } else if (aname == "LocalVariableTable") {
        Reader vr(*adata);
        if (auto n = vr.u2()) {
          for (uint16_t k = 0; k < *n; ++k) {
            auto sp = vr.u2(), len = vr.u2(), vni = vr.u2(), vdi = vr.u2(), slot = vr.u2();
            if (!sp || !len || !vni || !vdi || !slot) {
              if (!sp) llvm::consumeError(sp.takeError());
              if (!len) llvm::consumeError(len.takeError());
              if (!vni) llvm::consumeError(vni.takeError());
              if (!vdi) llvm::consumeError(vdi.takeError());
              if (!slot) llvm::consumeError(slot.takeError());
              break;
            }
            ca.localVars.push_back({*sp, *len, *slot, cf->cpUtf8(*vni), cf->cpUtf8(*vdi)});
          }
        } else {
          llvm::consumeError(n.takeError());
        }
      }
    }
    return ca;
  };

  // Fields
  auto fieldCount = r.u2(); if (!fieldCount) return fieldCount.takeError();
  cf->fields.reserve(*fieldCount);
  for (uint16_t i = 0; i < *fieldCount; ++i) {
    FieldInfo fi;
    auto fa = r.u2(); if (!fa) return fa.takeError();
    auto fn = r.u2(); if (!fn) return fn.takeError();
    auto fd = r.u2(); if (!fd) return fd.takeError();
    fi.access = *fa;
    fi.name = cf->cpUtf8(*fn);
    fi.descriptor = cf->cpUtf8(*fd);
    auto ac = r.u2(); if (!ac) return ac.takeError();
    for (uint16_t a = 0; a < *ac; ++a) {
      auto ni = r.u2(); if (!ni) return ni.takeError();
      auto alen = r.u4(); if (!alen) return alen.takeError();
      auto adata = r.bytes(*alen); if (!adata) return adata.takeError();
      std::string aname = cf->cpUtf8(*ni);
      if (aname == "ConstantValue" && adata->size() >= 2) {
        fi.constValueIdx = (static_cast<uint16_t>((*adata)[0]) << 8) | (*adata)[1];
      } else if (aname == "Signature" && adata->size() >= 2) {
        uint16_t si = (static_cast<uint16_t>((*adata)[0]) << 8) | (*adata)[1];
        fi.signature = cf->cpUtf8(si);
      }
    }
    cf->fields.push_back(std::move(fi));
  }

  // Methods
  auto methodCount = r.u2(); if (!methodCount) return methodCount.takeError();
  cf->methods.reserve(*methodCount);
  for (uint16_t i = 0; i < *methodCount; ++i) {
    MethodInfo mi;
    auto ma = r.u2(); if (!ma) return ma.takeError();
    auto mn = r.u2(); if (!mn) return mn.takeError();
    auto md = r.u2(); if (!md) return md.takeError();
    mi.access = *ma;
    mi.name = cf->cpUtf8(*mn);
    mi.descriptor = cf->cpUtf8(*md);
    auto ac = r.u2(); if (!ac) return ac.takeError();
    for (uint16_t a = 0; a < *ac; ++a) {
      auto ni = r.u2(); if (!ni) return ni.takeError();
      auto alen = r.u4(); if (!alen) return alen.takeError();
      auto adata = r.bytes(*alen); if (!adata) return adata.takeError();
      std::string aname = cf->cpUtf8(*ni);
      if (aname == "Code") {
        auto code = parseCodeAttr(*adata);
        if (!code) return code.takeError();
        mi.code = std::move(*code);
      } else if (aname == "Signature" && adata->size() >= 2) {
        uint16_t si = (static_cast<uint16_t>((*adata)[0]) << 8) | (*adata)[1];
        mi.signature = cf->cpUtf8(si);
      } else if (aname == "MethodParameters" && !adata->empty()) {
        Reader pr(*adata);
        if (auto n = pr.u1()) {
          for (uint8_t k = 0; k < *n; ++k) {
            auto pni = pr.u2(), paf = pr.u2();
            if (!pni || !paf) {
              if (!pni) llvm::consumeError(pni.takeError());
              if (!paf) llvm::consumeError(paf.takeError());
              break;
            }
            mi.paramNames.push_back(*pni ? cf->cpUtf8(*pni) : std::string());
          }
        } else {
          llvm::consumeError(n.takeError());
        }
      }
    }
    cf->methods.push_back(std::move(mi));
  }

  // Class attributes
  auto classAttrs = r.u2(); if (!classAttrs) return classAttrs.takeError();
  for (uint16_t a = 0; a < *classAttrs; ++a) {
    auto ni = r.u2(); if (!ni) return ni.takeError();
    auto alen = r.u4(); if (!alen) return alen.takeError();
    auto adata = r.bytes(*alen); if (!adata) return adata.takeError();
    std::string aname = cf->cpUtf8(*ni);
    if (aname == "SourceFile" && adata->size() >= 2) {
      uint16_t si = (static_cast<uint16_t>((*adata)[0]) << 8) | (*adata)[1];
      cf->sourceFile = cf->cpUtf8(si);
    } else if (aname == "Signature" && adata->size() >= 2) {
      uint16_t si = (static_cast<uint16_t>((*adata)[0]) << 8) | (*adata)[1];
      cf->signature = cf->cpUtf8(si);
    } else if (aname == "BootstrapMethods") {
      Reader br(*adata);
      auto nb = br.u2(); if (!nb) return nb.takeError();
      cf->bootstrapMethods.reserve(*nb);
      for (uint16_t k = 0; k < *nb; ++k) {
        auto mh = br.u2(); if (!mh) return mh.takeError();
        auto nargs = br.u2(); if (!nargs) return nargs.takeError();
        BootstrapMethod bsm;
        bsm.methodHandleIdx = *mh;
        bsm.args.reserve(*nargs);
        for (uint16_t j = 0; j < *nargs; ++j) {
          auto ai = br.u2(); if (!ai) return ai.takeError();
          bsm.args.push_back(*ai);
        }
        cf->bootstrapMethods.push_back(std::move(bsm));
      }
    }
  }

  return cf;
}
