//===- DwarfImport.cpp - DWARF -> DebugImport ------------------------------===//
//
// docs/debuginfo-design.md, "Importing (DWARF)": DWARFContext over the binary
// or its debug file. Functions are DW_TAG_subprogram definitions with a
// low_pc / high_pc (inlined copies are not functions), named by their
// linkage name (mangled C++) or name, following DW_AT_specification and
// DW_AT_abstract_origin; globals are DW_TAG_variable with a DW_OP_addr (or
// DW_OP_addrx) location.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Service/DebugInfo.h"
#include "TypeSink.h"
#include "kraftwerk/Service/TypeLibrary.h"
#include "kraftwerk/Support/BinaryImage.h"

#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/DebugInfo/DWARF/DWARFDie.h"
#include "llvm/DebugInfo/DWARF/DWARFUnit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Object/MachOUniversal.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MemoryBuffer.h"

using namespace llvm;
using namespace kraftwerk;
using namespace kraftwerk::service;
namespace json = llvm::json;

namespace {

/// The object to read: the file itself, or the slice of a universal
/// (dSYM) file for the image's architecture.
Expected<std::unique_ptr<object::ObjectFile>> openObject(MemoryBufferRef ref,
                                                         const BinaryImage &image) {
  if (identify_magic(ref.getBuffer()) != file_magic::macho_universal_binary)
    return object::ObjectFile::createObjectFile(ref);
  auto fat = object::MachOUniversalBinary::create(ref);
  if (!fat)
    return fat.takeError();
  StringRef want = image.arch() == BinaryImage::Arch::AArch64 ? "arm64"
                   : image.arch() == BinaryImage::Arch::X86_64 ? "x86_64"
                                                                : "";
  std::unique_ptr<object::ObjectFile> first;
  for (const auto &o : (*fat)->objects()) {
    auto mo = o.getAsObjectFile();
    if (!mo) {
      consumeError(mo.takeError());
      continue;
    }
    if (StringRef(o.getArchFlagName()).starts_with(want) && !want.empty())
      return std::unique_ptr<object::ObjectFile>(std::move(*mo));
    if (!first)
      first = std::move(*mo);
  }
  if (!first)
    return createStringError("no readable slice");
  return std::move(first);
}

const char *nameOf(DWARFDie d) {
  if (const char *n = d.getLinkageName())
    return n;
  return d.getShortName();
}

/// The address of a global's single-location expression, if it is one.
std::optional<uint64_t> globalAddress(DWARFDie d) {
  auto loc = d.find(dwarf::DW_AT_location);
  if (!loc)
    return std::nullopt;
  auto block = loc->getAsBlock();
  if (!block || block->empty())
    return std::nullopt;
  DWARFUnit *cu = d.getDwarfUnit();
  uint8_t asize = cu->getAddressByteSize();
  ArrayRef<uint8_t> b = *block;
  if (b[0] == dwarf::DW_OP_addr && b.size() == 1u + asize) {
    bool le = cu->getContext().isLittleEndian();
    if (asize == 8)
      return le ? support::endian::read64le(b.data() + 1) : support::endian::read64be(b.data() + 1);
    if (asize == 4)
      return le ? support::endian::read32le(b.data() + 1) : support::endian::read32be(b.data() + 1);
    return std::nullopt;
  }
  if (b[0] == dwarf::DW_OP_addrx || b[0] == dwarf::DW_OP_GNU_addr_index) {
    unsigned n = 0;
    uint64_t idx = decodeULEB128(b.data() + 1, &n, b.data() + b.size());
    if (1 + n != b.size())
      return std::nullopt;
    if (auto sa = cu->getAddrOffsetSectionItem(uint32_t(idx)))
      return sa->Address;
  }
  return std::nullopt;
}

/// DWARF types as type library expressions (docs/debuginfo-design.md,
/// "Types").
struct DwarfTypes {
  DWARFContext &ctx;
  dbg::TypeSink &sink;
  uint64_t ptrSize;
  std::map<uint64_t, json::Value> cache; // DIE offset -> expression
  std::map<uint64_t, uint64_t> aligns;
  bool indexed = false;
  std::map<std::pair<std::string, std::string>, DWARFDie> defs; // (kw, name)

  static std::string kwOf(dwarf::Tag t) {
    return t == dwarf::DW_TAG_union_type ? "union"
           : t == dwarf::DW_TAG_enumeration_type ? "enum"
                                                 : "struct";
  }

  /// "ns::Outer::Inner" for C++, the plain name for C.
  std::string qualified(DWARFDie d) {
    const char *n = d.getShortName();
    if (!n)
      return "";
    std::string out = n;
    for (DWARFDie p = d.getParent(); p; p = p.getParent()) {
      dwarf::Tag t = p.getTag();
      if (t == dwarf::DW_TAG_namespace || t == dwarf::DW_TAG_structure_type ||
          t == dwarf::DW_TAG_class_type || t == dwarf::DW_TAG_union_type) {
        const char *pn = p.getShortName();
        out = std::string(pn ? pn : "(anonymous namespace)") + "::" + out;
      } else if (t == dwarf::DW_TAG_compile_unit || t == dwarf::DW_TAG_partial_unit) {
        break;
      } else {
        break; // local types: their own name
      }
    }
    return out;
  }

  /// A declaration ("struct foo;") resolved to its definition by name.
  DWARFDie definition(DWARFDie d) {
    if (!d.find(dwarf::DW_AT_declaration))
      return d;
    if (!indexed) {
      indexed = true;
      for (const auto &cu : ctx.compile_units())
        for (const DWARFDebugInfoEntry &e : cu->dies()) {
          DWARFDie x(cu.get(), &e);
          dwarf::Tag t = x.getTag();
          if ((t == dwarf::DW_TAG_structure_type || t == dwarf::DW_TAG_class_type ||
               t == dwarf::DW_TAG_union_type || t == dwarf::DW_TAG_enumeration_type) &&
              !x.find(dwarf::DW_AT_declaration) && x.getShortName())
            defs.emplace(std::make_pair(kwOf(t), qualified(x)), x);
        }
    }
    auto it = defs.find({kwOf(d.getTag()), qualified(d)});
    return it == defs.end() ? d : it->second;
  }

  json::Value typeOf(DWARFDie d) {
    return type(d.getAttributeValueAsReferencedDie(dwarf::DW_AT_type));
  }

  uint64_t sizeOf(DWARFDie d) {
    return dwarf::toUnsigned(d.find(dwarf::DW_AT_byte_size), 0);
  }

  uint64_t alignOf(DWARFDie t) {
    for (unsigned i = 0; t && i < 32; ++i) {
      dwarf::Tag tag = t.getTag();
      if (tag == dwarf::DW_TAG_typedef || tag == dwarf::DW_TAG_const_type ||
          tag == dwarf::DW_TAG_volatile_type || tag == dwarf::DW_TAG_restrict_type ||
          tag == dwarf::DW_TAG_atomic_type || tag == dwarf::DW_TAG_array_type)
        t = t.getAttributeValueAsReferencedDie(dwarf::DW_AT_type);
      else
        break;
    }
    if (!t)
      return 1;
    if (auto a = dwarf::toUnsigned(t.find(dwarf::DW_AT_alignment)))
      return *a;
    switch (t.getTag()) {
    case dwarf::DW_TAG_pointer_type:
    case dwarf::DW_TAG_reference_type:
    case dwarf::DW_TAG_rvalue_reference_type:
      return ptrSize;
    case dwarf::DW_TAG_base_type:
    case dwarf::DW_TAG_enumeration_type:
      return std::max<uint64_t>(1, std::min<uint64_t>(sizeOf(t), 16));
    case dwarf::DW_TAG_structure_type:
    case dwarf::DW_TAG_class_type:
    case dwarf::DW_TAG_union_type: {
      t = definition(t);
      if (auto it = aligns.find(t.getOffset()); it != aligns.end())
        return it->second;
      aligns[t.getOffset()] = 1; // recursion
      uint64_t a = 1;
      for (DWARFDie c : t.children())
        if ((c.getTag() == dwarf::DW_TAG_member || c.getTag() == dwarf::DW_TAG_inheritance) &&
            !c.find(dwarf::DW_AT_declaration))
          a = std::max(a, alignOf(c.getAttributeValueAsReferencedDie(dwarf::DW_AT_type)));
      return aligns[t.getOffset()] = a;
    }
    default:
      return 1;
    }
  }

  json::Value type(DWARFDie d) {
    if (!d)
      return json::Value("void");
    if (auto it = cache.find(d.getOffset()); it != cache.end())
      return it->second;
    json::Value v = compute(d);
    cache.insert({d.getOffset(), v});
    return v;
  }

  json::Value compute(DWARFDie d) {
    switch (d.getTag()) {
    case dwarf::DW_TAG_base_type: {
      uint64_t enc = dwarf::toUnsigned(d.find(dwarf::DW_AT_encoding), 0);
      uint64_t size = sizeOf(d);
      StringRef name = d.getShortName() ? d.getShortName() : "";
      using C = dbg::TypeSink::Class;
      switch (enc) {
      case dwarf::DW_ATE_boolean:
        return sink.builtin(C::Bool, false, size, name == "bool" ? "_Bool" : name);
      case dwarf::DW_ATE_float:
        return sink.builtin(C::FP, true, size, name);
      case dwarf::DW_ATE_signed_char:
      case dwarf::DW_ATE_unsigned_char:
        if (name == "char")
          return sink.builtin(C::Char, true, size, name);
        return sink.builtin(C::Int, enc == dwarf::DW_ATE_signed_char, size, name);
      case dwarf::DW_ATE_signed:
        return sink.builtin(C::Int, true, size, name);
      default:
        return sink.builtin(C::Int, false, size, name);
      }
    }
    case dwarf::DW_TAG_pointer_type:
    case dwarf::DW_TAG_reference_type:
    case dwarf::DW_TAG_rvalue_reference_type:
      return json::Object{{"ptr", typeOf(d)}};
    case dwarf::DW_TAG_ptr_to_member_type:
      return json::Object{{"ptr", json::Value("void")}};
    case dwarf::DW_TAG_const_type:
      return json::Object{{"const", typeOf(d)}};
    case dwarf::DW_TAG_volatile_type:
    case dwarf::DW_TAG_restrict_type:
    case dwarf::DW_TAG_atomic_type:
      return typeOf(d);
    case dwarf::DW_TAG_typedef: {
      std::string name = qualified(d);
      if (name.empty())
        return typeOf(d);
      if (sink.claimedOrPlatform(name))
        return json::Value(name);
      if (!sink.wants(name))
        return typeOf(d);
      sink.claim(name);
      cache.insert({d.getOffset(), json::Value(name)});
      sink.defineType(name, json::Object{{"typedef", typeOf(d)}});
      return json::Value(name);
    }
    case dwarf::DW_TAG_structure_type:
    case dwarf::DW_TAG_class_type:
    case dwarf::DW_TAG_union_type:
    case dwarf::DW_TAG_enumeration_type:
      return named(d);
    case dwarf::DW_TAG_array_type: {
      json::Value t = typeOf(d);
      std::vector<std::optional<uint64_t>> dims;
      for (DWARFDie c : d.children()) {
        if (c.getTag() != dwarf::DW_TAG_subrange_type)
          continue;
        if (auto n = dwarf::toUnsigned(c.find(dwarf::DW_AT_count)))
          dims.push_back(*n);
        else if (auto u = c.find(dwarf::DW_AT_upper_bound); u && u->getAsUnsignedConstant())
          dims.push_back(*u->getAsUnsignedConstant() + 1);
        else
          dims.push_back(std::nullopt);
      }
      if (dims.empty())
        dims.push_back(std::nullopt);
      for (size_t i = dims.size(); i-- > 0;) {
        json::Object a{{"array", std::move(t)}};
        if (dims[i])
          a["n"] = int64_t(*dims[i]);
        t = std::move(a);
      }
      return t;
    }
    case dwarf::DW_TAG_subroutine_type: {
      json::Array params;
      bool variadic = false;
      for (DWARFDie c : d.children()) {
        if (c.getTag() == dwarf::DW_TAG_formal_parameter)
          params.push_back(typeOf(c));
        else if (c.getTag() == dwarf::DW_TAG_unspecified_parameters)
          variadic = true;
      }
      return json::Object{{"fn", json::Object{{"ret", typeOf(d)},
                                              {"params", std::move(params)},
                                              {"variadic", variadic}}}};
    }
    default:
      return json::Value("void");
    }
  }

  /// Records and enums: by name ("struct config", "enum state"), defined
  /// once; untagged ones inline.
  json::Value named(DWARFDie d) {
    std::string kw = kwOf(d.getTag());
    DWARFDie def = definition(d);
    std::string qn = qualified(def);
    if (qn.empty())
      return body(def, kw);
    std::string name = kw + " " + qn;
    if (sink.claimedOrPlatform(name))
      return json::Value(name);
    if (!sink.wants(name))
      return json::Value("void");
    cache.insert({d.getOffset(), json::Value(name)});
    cache.insert({def.getOffset(), json::Value(name)});
    sink.claim(name);
    if (def.find(dwarf::DW_AT_declaration))
      sink.defineType(name, json::Object{{"opaque", kw == "enum" ? "enum" : kw}});
    else
      sink.defineType(name, body(def, kw));
    return json::Value(name);
  }

  json::Value body(DWARFDie d, const std::string &kw) {
    if (kw == "enum") {
      json::Array values;
      for (DWARFDie c : d.children()) {
        if (c.getTag() != dwarf::DW_TAG_enumerator || !c.getShortName())
          continue;
        auto v = c.find(dwarf::DW_AT_const_value);
        if (!v)
          continue;
        int64_t value = v->getAsSignedConstant().value_or(int64_t(v->getAsUnsignedConstant().value_or(0)));
        if (v->getForm() == dwarf::DW_FORM_udata)
          value = int64_t(v->getAsUnsignedConstant().value_or(0));
        values.push_back(json::Array{c.getShortName(), value});
      }
      uint64_t size = sizeOf(d);
      return json::Object{{"enum", json::Object{{"size", int64_t(size ? size : 4)},
                                                {"values", std::move(values)}}}};
    }
    json::Array fields;
    for (DWARFDie c : d.children()) {
      dwarf::Tag t = c.getTag();
      if ((t != dwarf::DW_TAG_member && t != dwarf::DW_TAG_inheritance) ||
          c.find(dwarf::DW_AT_declaration) || c.find(dwarf::DW_AT_external))
        continue;
      uint64_t byteOff = 0;
      if (auto loc = c.find(dwarf::DW_AT_data_member_location)) {
        if (auto k = loc->getAsUnsignedConstant())
          byteOff = *k;
        else if (auto b = loc->getAsBlock(); b && !b->empty() && (*b)[0] == dwarf::DW_OP_plus_uconst) {
          unsigned n = 0;
          byteOff = decodeULEB128(b->data() + 1, &n, b->data() + b->size());
        }
      }
      uint64_t bitOff = byteOff * 8;
      std::optional<uint64_t> width = dwarf::toUnsigned(c.find(dwarf::DW_AT_bit_size));
      if (width) {
        if (auto dbo = dwarf::toUnsigned(c.find(dwarf::DW_AT_data_bit_offset)))
          bitOff = *dbo;
        else if (auto bo = dwarf::toUnsigned(c.find(dwarf::DW_AT_bit_offset))) {
          // DWARF 2-3: from the most significant bit of the storage unit.
          uint64_t unit = sizeOf(c);
          if (!unit)
            unit = sizeOf(c.getAttributeValueAsReferencedDie(dwarf::DW_AT_type));
          bitOff = byteOff * 8 + unit * 8 - *bo - *width;
        }
      }
      std::string fname;
      json::Value ft = typeOf(c);
      if (t == dwarf::DW_TAG_inheritance) {
        DWARFDie base = c.getAttributeValueAsReferencedDie(dwarf::DW_AT_type);
        fname = base ? qualified(definition(base)) : "base";
        for (char &ch : fname)
          if (ch == ':')
            ch = '_';
      } else if (const char *n = c.getShortName()) {
        fname = n;
      }
      json::Array f{fname, std::move(ft), int64_t(bitOff)};
      if (width)
        f.push_back(int64_t(*width));
      fields.push_back(std::move(f));
    }
    json::Object rec{{"size", int64_t(sizeOf(d))},
                     {"align", int64_t(alignOf(d))},
                     {"fields", std::move(fields)}};
    return json::Object{{kw, std::move(rec)}};
  }

  /// A subprogram's prototype as a library function entry.
  json::Object prototype(DWARFDie d, StringRef name) {
    DWARFDie origin = d.getAttributeValueAsReferencedDie(dwarf::DW_AT_abstract_origin);
    if (!origin)
      origin = d.getAttributeValueAsReferencedDie(dwarf::DW_AT_specification);
    if (origin) {
      if (DWARFDie o2 = origin.getAttributeValueAsReferencedDie(dwarf::DW_AT_specification))
        origin = o2;
    }
    auto hasParams = [](DWARFDie x) {
      for (DWARFDie c : x.children())
        if (c.getTag() == dwarf::DW_TAG_formal_parameter || c.getTag() == dwarf::DW_TAG_unspecified_parameters)
          return true;
      return false;
    };
    DWARFDie src = hasParams(d) || !origin ? d : origin;
    json::Array params;
    bool variadic = false;
    for (DWARFDie c : src.children()) {
      if (c.getTag() == dwarf::DW_TAG_unspecified_parameters) {
        variadic = true;
        continue;
      }
      if (c.getTag() != dwarf::DW_TAG_formal_parameter)
        continue;
      DWARFDie pt;
      if (auto f = c.findRecursively(dwarf::DW_AT_type))
        pt = c.getAttributeValueAsReferencedDie(*f);
      const char *pn = c.getShortName();
      params.push_back(json::Object{{"name", pn ? pn : ""}, {"type", type(pt)}});
    }
    DWARFDie rt;
    if (auto f = d.findRecursively(dwarf::DW_AT_type))
      rt = d.getAttributeValueAsReferencedDie(*f);
    return json::Object{{"name", name},
                        {"params", std::move(params)},
                        {"ret", type(rt)},
                        {"variadic", variadic}};
  }
};

} // namespace

std::optional<DebugImport> dbg::importDwarf(StringRef path, const BinaryImage &image,
                                               const TypeLibrary *platform, std::string &error) {
  auto buf = MemoryBuffer::getFile(path, /*IsText=*/false, /*RequiresNullTerminator=*/false);
  if (!buf) {
    error = "cannot read " + path.str();
    return std::nullopt;
  }
  auto obj = openObject((*buf)->getMemBufferRef(), image);
  if (!obj) {
    error = "not an object file: " + toString(obj.takeError());
    return std::nullopt;
  }
  if ((*obj)->isRelocatableObject()) {
    error = "a relocatable object: its DWARF addresses are section offsets, not the image's";
    return std::nullopt;
  }
  std::unique_ptr<DWARFContext> ctx = DWARFContext::create(
      **obj, DWARFContext::ProcessDebugRelocations::Process, nullptr, "",
      [](Error e) { consumeError(std::move(e)); }, [](Error e) { consumeError(std::move(e)); });
  DebugImport imp;
  imp.kind = "dwarf";
  imp.source = "DWARF: " + path.str();
  uint64_t ptrSize = image.arch() == BinaryImage::Arch::X86_32 || image.arch() == BinaryImage::Arch::ARM ? 4 : 8;
  dbg::TypeSink sink(platform, imp);
  DwarfTypes types{*ctx, sink, ptrSize, {}, {}, false, {}};
  for (const auto &cu : ctx->compile_units()) {
    for (const DWARFDebugInfoEntry &e : cu->dies()) {
      DWARFDie d(cu.get(), &e);
      dwarf::Tag tag = d.getTag();
      if (tag == dwarf::DW_TAG_subprogram) {
        if (d.find(dwarf::DW_AT_declaration))
          continue;
        uint64_t lo = 0, hi = 0, sec = 0;
        if (!d.getLowAndHighPC(lo, hi, sec) || hi <= lo)
          continue;
        const char *n = nameOf(d);
        if (!n)
          continue;
        imp.symbols.push_back({lo, hi - lo, n, true});
        if (image.isExecutable(lo)) {
          const char *shortName = d.getShortName();
          sink.addApplied("func:" + utohexstr(lo, /*LowerCase=*/true),
                          json::Object{{"func", types.prototype(d, shortName ? shortName : n)}});
        }
      } else if (tag == dwarf::DW_TAG_variable) {
        if (d.find(dwarf::DW_AT_declaration))
          continue;
        auto a = globalAddress(d);
        if (!a || !*a)
          continue;
        const char *n = nameOf(d);
        if (!n)
          continue;
        uint64_t size = 0;
        if (DWARFDie t = d.getAttributeValueAsReferencedDie(dwarf::DW_AT_type))
          size = t.getTypeSize(ptrSize).value_or(0);
        imp.symbols.push_back({*a, size, n, false});
      }
    }
  }
  if (imp.symbols.empty())
    imp.warnings.push_back("no functions or globals with addresses in the DWARF");
  // Named types nothing above referred to (the Types pane shows them all).
  for (const auto &cu : ctx->compile_units())
    for (const DWARFDebugInfoEntry &e : cu->dies()) {
      DWARFDie d(cu.get(), &e);
      dwarf::Tag t = d.getTag();
      if ((t == dwarf::DW_TAG_structure_type || t == dwarf::DW_TAG_class_type ||
           t == dwarf::DW_TAG_union_type || t == dwarf::DW_TAG_enumeration_type ||
           t == dwarf::DW_TAG_typedef) &&
          d.getShortName() && !d.find(dwarf::DW_AT_declaration))
        types.type(d);
    }
  imp.entries = sink.finish();
  return imp;
}
