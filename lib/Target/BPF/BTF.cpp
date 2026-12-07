//===- BTF.cpp - Linux BTF (.BTF section) parser --------------------------===//

#include "kraftwerk/Target/BPF/BTF.h"

#include <cstring>

using namespace kraftwerk::bpf;

namespace {

enum BtfKind : uint32_t {
  BTF_KIND_UNKN = 0,
  BTF_KIND_INT = 1,
  BTF_KIND_PTR = 2,
  BTF_KIND_ARRAY = 3,
  BTF_KIND_STRUCT = 4,
  BTF_KIND_UNION = 5,
  BTF_KIND_ENUM = 6,
  BTF_KIND_FWD = 7,
  BTF_KIND_TYPEDEF = 8,
  BTF_KIND_VOLATILE = 9,
  BTF_KIND_CONST = 10,
  BTF_KIND_RESTRICT = 11,
  BTF_KIND_FUNC = 12,
  BTF_KIND_FUNC_PROTO = 13,
  BTF_KIND_VAR = 14,
  BTF_KIND_DATASEC = 15,
  BTF_KIND_FLOAT = 16,
  BTF_KIND_DECL_TAG = 17,
  BTF_KIND_TYPE_TAG = 18,
  BTF_KIND_ENUM64 = 19,
};

uint16_t rd16(const uint8_t *p, bool be) {
  return be ? uint16_t((uint16_t(p[0]) << 8) | p[1])
            : uint16_t(p[0] | (uint16_t(p[1]) << 8));
}

uint32_t rd32(const uint8_t *p, bool be) {
  return be ? ((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
               (uint32_t(p[2]) << 8) | uint32_t(p[3]))
            : (uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
               (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24));
}

struct RawType {
  uint32_t nameOff = 0;
  uint32_t info = 0;
  uint32_t sizeOrType = 0;
  uint32_t extraOff = 0; // offset into type bytes where trailing payload begins
  uint32_t kind() const { return (info >> 24) & 0x1f; }
  uint32_t vlen() const { return info & 0xffff; }
  bool kflag() const { return (info >> 31) != 0; }
};

} // namespace

BtfInfo kraftwerk::bpf::parseBTF(llvm::ArrayRef<uint8_t> data) {
  BtfInfo out;
  if (data.size() < 24)
    return out;
  bool be = false;
  uint16_t magicLE = rd16(data.data(), false);
  uint16_t magicBE = rd16(data.data(), true);
  if (magicLE == 0xeb9f)
    be = false;
  else if (magicBE == 0xeb9f)
    be = true;
  else
    return out;

  uint8_t ver = data[2];
  uint32_t hdrLen = rd32(data.data() + 4, be);
  uint32_t typeOff = rd32(data.data() + 8, be);
  uint32_t typeLen = rd32(data.data() + 12, be);
  uint32_t strOff = rd32(data.data() + 16, be);
  uint32_t strLen = rd32(data.data() + 20, be);
  if (ver != 1 || hdrLen < 24)
    return out;
  if (uint64_t(hdrLen) + typeOff + typeLen > data.size() ||
      uint64_t(hdrLen) + strOff + strLen > data.size())
    return out;

  const uint8_t *typeBase = data.data() + hdrLen + typeOff;
  const char *strBase = reinterpret_cast<const char *>(data.data() + hdrLen + strOff);
  auto getStr = [&](uint32_t off) -> std::string {
    if (off >= strLen)
      return "";
    const char *p = strBase + off;
    size_t maxLen = strLen - off;
    size_t len = ::strnlen(p, maxLen);
    return std::string(p, len);
  };

  // Type ID 0 is void; 1..N are stored sequentially.
  std::vector<RawType> types(1);
  uint32_t pos = 0;
  while (pos + 12 <= typeLen) {
    RawType t;
    t.nameOff = rd32(typeBase + pos, be);
    t.info = rd32(typeBase + pos + 4, be);
    t.sizeOrType = rd32(typeBase + pos + 8, be);
    pos += 12;
    t.extraOff = pos;
    uint32_t extra = 0;
    switch (t.kind()) {
    case BTF_KIND_INT: extra = 4; break;
    case BTF_KIND_ARRAY: extra = 12; break;
    case BTF_KIND_STRUCT:
    case BTF_KIND_UNION: extra = t.vlen() * 12; break;
    case BTF_KIND_ENUM: extra = t.vlen() * 8; break;
    case BTF_KIND_ENUM64: extra = t.vlen() * 12; break;
    case BTF_KIND_FUNC_PROTO: extra = t.vlen() * 8; break;
    case BTF_KIND_VAR: extra = 4; break;
    case BTF_KIND_DATASEC: extra = t.vlen() * 12; break;
    case BTF_KIND_DECL_TAG: extra = 4; break;
    default: extra = 0; break;
    }
    if (uint64_t(pos) + extra > typeLen)
      break;
    pos += extra;
    types.push_back(t);
  }

  auto describeType = [&](uint32_t id, BtfParam &p) {
    p = BtfParam{};
    bool isConst = false;
    uint32_t cur = id;
    for (int depth = 0; depth < 16; ++depth) {
      if (cur == 0 || cur >= types.size()) {
        p.typeName = "void";
        p.byteSize = 0;
        p.isVoid = true;
        return;
      }
      const RawType &t = types[cur];
      switch (t.kind()) {
      case BTF_KIND_CONST:
        isConst = true;
        cur = t.sizeOrType;
        continue;
      case BTF_KIND_VOLATILE:
      case BTF_KIND_RESTRICT:
      case BTF_KIND_TYPE_TAG:
        cur = t.sizeOrType;
        continue;
      case BTF_KIND_TYPEDEF: {
        std::string tn = getStr(t.nameOff);
        cur = t.sizeOrType;
        if (p.typeName.empty() && !tn.empty())
          p.typeName = tn;
        continue;
      }
      case BTF_KIND_PTR: {
        p.isPointer = true;
        p.byteSize = 8;
        BtfParam inner;
        uint32_t target = t.sizeOrType;
        if (target == 0 || target >= types.size()) {
          p.typeName = isConst ? "const void *" : "void *";
        } else {
          // Resolve one level for readable pointer spelling.
          uint32_t innerId = target;
          bool innerConst = false;
          for (int k = 0; k < 8 && innerId > 0 && innerId < types.size(); ++k) {
            uint32_t ik = types[innerId].kind();
            if (ik == BTF_KIND_CONST) {
              innerConst = true;
              innerId = types[innerId].sizeOrType;
            } else if (ik == BTF_KIND_VOLATILE || ik == BTF_KIND_RESTRICT ||
                       ik == BTF_KIND_TYPE_TAG) {
              innerId = types[innerId].sizeOrType;
            } else {
              break;
            }
          }
          std::string base = "void";
          if (innerId > 0 && innerId < types.size()) {
            const RawType &it = types[innerId];
            std::string n = getStr(it.nameOff);
            if (it.kind() == BTF_KIND_STRUCT && !n.empty())
              base = "struct " + n;
            else if (it.kind() == BTF_KIND_UNION && !n.empty())
              base = "union " + n;
            else if (!n.empty())
              base = n;
          }
          p.typeName = (innerConst ? "const " : "") + base + " *";
        }
        return;
      }
      case BTF_KIND_INT: {
        p.byteSize = t.sizeOrType ? t.sizeOrType : 4;
        uint32_t enc = rd32(typeBase + t.extraOff, be);
        p.isSigned = ((enc >> 24) & 1) != 0;
        if (p.typeName.empty()) {
          std::string n = getStr(t.nameOff);
          p.typeName = n.empty() ? (p.isSigned ? "int64_t" : "uint64_t") : n;
        }
        return;
      }
      case BTF_KIND_ENUM:
      case BTF_KIND_ENUM64: {
        p.byteSize = t.sizeOrType ? t.sizeOrType : 4;
        p.isSigned = t.kflag();
        if (p.typeName.empty())
          p.typeName = "int";
        return;
      }
      case BTF_KIND_STRUCT:
      case BTF_KIND_UNION: {
        p.byteSize = t.sizeOrType;
        if (p.typeName.empty()) {
          std::string n = getStr(t.nameOff);
          p.typeName = (t.kind() == BTF_KIND_UNION ? "union " : "struct ") +
                       (n.empty() ? "anon" : n);
        }
        return;
      }
      default:
        p.byteSize = 8;
        if (p.typeName.empty())
          p.typeName = "uint64_t";
        return;
      }
    }
  };

  for (size_t id = 1; id < types.size(); ++id) {
    const RawType &t = types[id];
    if (t.kind() == BTF_KIND_STRUCT || t.kind() == BTF_KIND_UNION) {
      std::string name = getStr(t.nameOff);
      if (name.empty())
        continue;
      BtfStruct st;
      st.name = name;
      st.size = t.sizeOrType;
      st.isUnion = (t.kind() == BTF_KIND_UNION);
      uint32_t off = t.extraOff;
      for (uint32_t m = 0; m < t.vlen(); ++m, off += 12) {
        uint32_t mNameOff = rd32(typeBase + off, be);
        uint32_t mType = rd32(typeBase + off + 4, be);
        uint32_t mOff = rd32(typeBase + off + 8, be);
        uint32_t bitOff = t.kflag() ? (mOff & 0xffffffU) : mOff;
        BtfParam mp;
        describeType(mType, mp);
        BtfField f;
        f.name = getStr(mNameOff);
        f.typeName = mp.typeName;
        f.byteSize = mp.byteSize;
        f.bitOffset = bitOff;
        f.isPointer = mp.isPointer;
        f.isSigned = mp.isSigned;
        st.fields.push_back(std::move(f));
      }
      out.structs[st.name] = std::move(st);
    } else if (t.kind() == BTF_KIND_FUNC) {
      std::string fnName = getStr(t.nameOff);
      uint32_t protoId = t.sizeOrType;
      if (fnName.empty() || protoId == 0 || protoId >= types.size() ||
          types[protoId].kind() != BTF_KIND_FUNC_PROTO)
        continue;
      const RawType &pt = types[protoId];
      BtfFunc fn;
      fn.name = fnName;
      describeType(pt.sizeOrType, fn.ret);
      uint32_t off = pt.extraOff;
      for (uint32_t i = 0; i < pt.vlen(); ++i, off += 8) {
        uint32_t pNameOff = rd32(typeBase + off, be);
        uint32_t pType = rd32(typeBase + off + 4, be);
        BtfParam p;
        describeType(pType, p);
        p.name = getStr(pNameOff);
        if (p.name.empty())
          p.name = "arg" + std::to_string(i);
        fn.params.push_back(std::move(p));
      }
      out.funcs[fn.name] = std::move(fn);
    }
  }
  out.valid = true;
  return out;
}
