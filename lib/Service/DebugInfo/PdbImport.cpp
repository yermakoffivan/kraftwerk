//===- PdbImport.cpp - PDB -> DebugImport ----------------------------------===//
//
// docs/debuginfo-design.md, "Importing (PDB)": the LLVM native PDB reader.
// Names and extents of procedures (module streams: S_GPROC32 / S_LPROC32),
// globals (S_GDATA32 / S_LDATA32) and publics (S_PUB32). A C++ procedure is
// named by its decorated public name at the same address, so the demangler
// and the prototype-from-mangling keep working.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Service/DebugInfo.h"
#include "TypeSink.h"
#include "kraftwerk/Service/TypeLibrary.h"
#include "kraftwerk/Support/BinaryImage.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/DebugInfo/CodeView/CVTypeVisitor.h"
#include "llvm/DebugInfo/CodeView/DebugChecksumsSubsection.h"
#include "llvm/DebugInfo/CodeView/DebugLinesSubsection.h"
#include "llvm/ADT/Enum.h"
#include "llvm/DebugInfo/CodeView/EnumTables.h"
#include "llvm/DebugInfo/CodeView/Line.h"
#include "llvm/DebugInfo/PDB/Native/PDBStringTable.h"
#include "llvm/DebugInfo/CodeView/LazyRandomTypeCollection.h"
#include "llvm/DebugInfo/CodeView/SymbolDeserializer.h"
#include "llvm/DebugInfo/CodeView/TypeDeserializer.h"
#include "llvm/DebugInfo/CodeView/TypeRecord.h"
#include "llvm/DebugInfo/CodeView/TypeVisitorCallbacks.h"
#include "llvm/DebugInfo/PDB/Native/TpiStream.h"
#include "llvm/DebugInfo/CodeView/SymbolRecord.h"
#include "llvm/DebugInfo/MSF/MappedBlockStream.h"
#include "llvm/DebugInfo/PDB/Native/DbiModuleDescriptor.h"
#include "llvm/DebugInfo/PDB/Native/DbiModuleList.h"
#include "llvm/DebugInfo/PDB/Native/DbiStream.h"
#include "llvm/DebugInfo/PDB/Native/ModuleDebugStream.h"
#include "llvm/DebugInfo/PDB/Native/NativeSession.h"
#include "llvm/DebugInfo/PDB/Native/PDBFile.h"
#include "llvm/DebugInfo/PDB/Native/RawConstants.h"
#include "llvm/DebugInfo/PDB/Native/SymbolStream.h"
#include "llvm/Object/COFF.h"
#include "llvm/Support/Endian.h"

#include <map>
#include <set>

using namespace llvm;
using namespace llvm::codeview;
using namespace kraftwerk;
using namespace kraftwerk::service;
namespace json = llvm::json;

namespace {

struct Reader {
  pdb::PDBFile &file;
  const BinaryImage &image;
  DebugImport &imp;
  std::vector<uint32_t> sectionRva; // segment index - 1 -> RVA

  std::optional<uint64_t> address(uint16_t segment, uint32_t offset) const {
    if (segment == 0 || segment > sectionRva.size())
      return std::nullopt;
    return image.imageBase() + sectionRva[segment - 1] + offset;
  }

  void add(uint64_t addr, uint64_t size, StringRef name, bool isFunction) {
    imp.symbols.push_back({addr, size, name.str(), isFunction});
  }
};

template <typename T> std::optional<T> as(CVType t) {
  T r(static_cast<TypeRecordKind>(t.kind()));
  if (Error e = TypeDeserializer::deserializeAs<T>(t, r)) {
    consumeError(std::move(e));
    return std::nullopt;
  }
  return r;
}

/// The members of a field list.
struct Members : TypeVisitorCallbacks {
  std::vector<DataMemberRecord> data;
  std::vector<BaseClassRecord> bases;
  std::vector<EnumeratorRecord> enumerators;
  Error visitKnownMember(CVMemberRecord &, DataMemberRecord &r) override {
    data.push_back(r);
    return Error::success();
  }
  Error visitKnownMember(CVMemberRecord &, BaseClassRecord &r) override {
    bases.push_back(r);
    return Error::success();
  }
  Error visitKnownMember(CVMemberRecord &, EnumeratorRecord &r) override {
    enumerators.push_back(r);
    return Error::success();
  }
};

bool unnamed(StringRef n) {
  return n.empty() || n.starts_with("<") || n.starts_with("__unnamed") || n.contains("<unnamed-") ||
         n.contains("<anonymous-");
}

/// TPI records as type library expressions (docs/debuginfo-design.md,
/// "Types (TPI)").
struct PdbTypes {
  pdb::TpiStream &tpi;
  LazyRandomTypeCollection &types;
  dbg::TypeSink &sink;
  const TypeLibrary *plat;
  std::map<uint32_t, json::Value> cache;
  std::map<uint32_t, uint64_t> aligns;

  std::optional<CVType> get(TypeIndex ti) {
    if (ti.isSimple() || ti.isNoneType())
      return std::nullopt;
    return types.tryGetType(ti);
  }

  /// A forward reference's full declaration.
  TypeIndex full(TypeIndex ti) {
    auto t = get(ti);
    if (!t)
      return ti;
    bool fwd = false;
    if (t->kind() == LF_STRUCTURE || t->kind() == LF_CLASS || t->kind() == LF_INTERFACE) {
      if (auto r = as<ClassRecord>(*t))
        fwd = r->isForwardRef();
    } else if (t->kind() == LF_UNION) {
      if (auto r = as<UnionRecord>(*t))
        fwd = r->isForwardRef();
    } else if (t->kind() == LF_ENUM) {
      if (auto r = as<EnumRecord>(*t))
        fwd = r->isForwardRef();
    }
    if (!fwd)
      return ti;
    auto f = tpi.findFullDeclForForwardRef(ti);
    if (!f) {
      consumeError(f.takeError());
      return ti;
    }
    return *f;
  }

  json::Value simple(TypeIndex ti) {
    using C = dbg::TypeSink::Class;
    json::Value base("void");
    auto existing = [&](StringRef name, C cls, bool sgn, uint64_t size) -> json::Value {
      if (plat && plat->definition(name))
        return json::Value(name);
      return sink.builtin(cls, sgn, size);
    };
    switch (ti.getSimpleKind()) {
    case SimpleTypeKind::Void:
    case SimpleTypeKind::None:
    case SimpleTypeKind::NotTranslated: base = "void"; break;
    case SimpleTypeKind::Boolean8: base = sink.builtin(C::Bool, false, 1, "_Bool"); break;
    case SimpleTypeKind::NarrowCharacter: base = sink.builtin(C::Char, true, 1, "char"); break;
    case SimpleTypeKind::SignedCharacter:
    case SimpleTypeKind::SByte: base = sink.builtin(C::Int, true, 1, "signed char"); break;
    case SimpleTypeKind::UnsignedCharacter:
    case SimpleTypeKind::Byte:
    case SimpleTypeKind::Character8: base = sink.builtin(C::Int, false, 1, "unsigned char"); break;
    case SimpleTypeKind::WideCharacter: base = existing("wchar_t", C::Int, false, 2); break;
    case SimpleTypeKind::Character16: base = existing("char16_t", C::Int, false, 2); break;
    case SimpleTypeKind::Character32: base = existing("char32_t", C::Int, false, 4); break;
    case SimpleTypeKind::Int16Short:
    case SimpleTypeKind::Int16: base = sink.builtin(C::Int, true, 2, "short"); break;
    case SimpleTypeKind::UInt16Short:
    case SimpleTypeKind::UInt16: base = sink.builtin(C::Int, false, 2, "unsigned short"); break;
    case SimpleTypeKind::Int32Long: base = sink.builtin(C::Int, true, 4, "long"); break;
    case SimpleTypeKind::UInt32Long: base = sink.builtin(C::Int, false, 4, "unsigned long"); break;
    case SimpleTypeKind::Int32: base = sink.builtin(C::Int, true, 4, "int"); break;
    case SimpleTypeKind::UInt32: base = sink.builtin(C::Int, false, 4, "unsigned int"); break;
    case SimpleTypeKind::Int64Quad:
    case SimpleTypeKind::Int64: base = sink.builtin(C::Int, true, 8, "long long"); break;
    case SimpleTypeKind::UInt64Quad:
    case SimpleTypeKind::UInt64: base = sink.builtin(C::Int, false, 8, "unsigned long long"); break;
    case SimpleTypeKind::Int128Oct:
    case SimpleTypeKind::Int128: base = sink.builtin(C::Int, true, 16); break;
    case SimpleTypeKind::UInt128Oct:
    case SimpleTypeKind::UInt128: base = sink.builtin(C::Int, false, 16); break;
    case SimpleTypeKind::Float16: base = sink.builtin(C::FP, true, 2); break;
    case SimpleTypeKind::Float32: base = sink.builtin(C::FP, true, 4, "float"); break;
    case SimpleTypeKind::Float64: base = sink.builtin(C::FP, true, 8, "double"); break;
    case SimpleTypeKind::Float80: base = sink.builtin(C::FP, true, plat && plat->definition("long double") ? 8 : 10, "long double"); break;
    case SimpleTypeKind::HResult: base = existing("HRESULT", C::Int, true, 4); break;
    default: base = sink.builtin(C::Int, false, 4); break;
    }
    if (ti.getSimpleMode() != SimpleTypeMode::Direct)
      return json::Object{{"ptr", std::move(base)}};
    return base;
  }

  uint64_t simpleSize(TypeIndex ti) {
    if (ti.getSimpleMode() != SimpleTypeMode::Direct)
      return ti.getSimpleMode() == SimpleTypeMode::NearPointer64 ? 8 : 4;
    switch (ti.getSimpleKind()) {
    case SimpleTypeKind::Void: case SimpleTypeKind::None: return 0;
    case SimpleTypeKind::Boolean8: case SimpleTypeKind::NarrowCharacter:
    case SimpleTypeKind::SignedCharacter: case SimpleTypeKind::UnsignedCharacter:
    case SimpleTypeKind::SByte: case SimpleTypeKind::Byte: case SimpleTypeKind::Character8: return 1;
    case SimpleTypeKind::WideCharacter: case SimpleTypeKind::Character16:
    case SimpleTypeKind::Int16Short: case SimpleTypeKind::Int16: case SimpleTypeKind::UInt16Short:
    case SimpleTypeKind::UInt16: case SimpleTypeKind::Float16: return 2;
    case SimpleTypeKind::Int64Quad: case SimpleTypeKind::Int64: case SimpleTypeKind::UInt64Quad:
    case SimpleTypeKind::UInt64: case SimpleTypeKind::Float64: return 8;
    case SimpleTypeKind::Float80: return 10;
    case SimpleTypeKind::Int128Oct: case SimpleTypeKind::Int128: case SimpleTypeKind::UInt128Oct:
    case SimpleTypeKind::UInt128: return 16;
    default: return 4;
    }
  }

  uint64_t sizeOf(TypeIndex ti) {
    if (ti.isSimple())
      return simpleSize(ti);
    auto t = get(full(ti));
    if (!t)
      return 0;
    switch (t->kind()) {
    case LF_STRUCTURE: case LF_CLASS: case LF_INTERFACE:
      if (auto r = as<ClassRecord>(*t)) return r->getSize();
      return 0;
    case LF_UNION:
      if (auto r = as<UnionRecord>(*t)) return r->getSize();
      return 0;
    case LF_ENUM:
      if (auto r = as<EnumRecord>(*t)) return sizeOf(r->getUnderlyingType());
      return 0;
    case LF_POINTER:
      if (auto r = as<PointerRecord>(*t)) return r->getSize();
      return 0;
    case LF_MODIFIER:
      if (auto r = as<ModifierRecord>(*t)) return sizeOf(r->getModifiedType());
      return 0;
    case LF_ARRAY:
      if (auto r = as<ArrayRecord>(*t)) return r->getSize();
      return 0;
    default:
      return 0;
    }
  }

  uint64_t alignOf(TypeIndex ti) {
    if (ti.isSimple())
      return std::max<uint64_t>(1, std::min<uint64_t>(simpleSize(ti), 8));
    ti = full(ti);
    auto t = get(ti);
    if (!t)
      return 1;
    switch (t->kind()) {
    case LF_POINTER:
    case LF_ENUM:
      return std::max<uint64_t>(1, std::min<uint64_t>(sizeOf(ti), 8));
    case LF_MODIFIER:
      if (auto r = as<ModifierRecord>(*t)) return alignOf(r->getModifiedType());
      return 1;
    case LF_ARRAY:
      if (auto r = as<ArrayRecord>(*t)) return alignOf(r->getElementType());
      return 1;
    case LF_STRUCTURE: case LF_CLASS: case LF_INTERFACE: case LF_UNION: {
      if (auto it = aligns.find(ti.getIndex()); it != aligns.end())
        return it->second;
      aligns[ti.getIndex()] = 1;
      TypeIndex fl;
      if (t->kind() == LF_UNION) {
        if (auto r = as<UnionRecord>(*t)) fl = r->getFieldList();
      } else if (auto r = as<ClassRecord>(*t)) {
        fl = r->getFieldList();
      }
      uint64_t a = 1;
      Members m = members(fl);
      for (const DataMemberRecord &d : m.data)
        a = std::max(a, alignOf(bitfieldBase(d.getType())));
      for (const BaseClassRecord &b : m.bases)
        a = std::max(a, alignOf(b.getBaseType()));
      return aligns[ti.getIndex()] = a;
    }
    default:
      return 1;
    }
  }

  TypeIndex bitfieldBase(TypeIndex ti) {
    if (auto t = get(ti); t && t->kind() == LF_BITFIELD)
      if (auto r = as<BitFieldRecord>(*t))
        return r->getType();
    return ti;
  }

  Members members(TypeIndex fl) {
    Members m;
    auto t = get(fl);
    if (!t || t->kind() != LF_FIELDLIST)
      return m;
    if (auto r = as<FieldListRecord>(*t))
      if (Error e = visitMemberRecordStream(r->Data, m))
        consumeError(std::move(e));
    return m;
  }

  json::Value type(TypeIndex ti) {
    if (ti.isSimple() || ti.isNoneType())
      return simple(ti);
    if (auto it = cache.find(ti.getIndex()); it != cache.end())
      return it->second;
    json::Value v = compute(ti);
    cache.insert({ti.getIndex(), v});
    return v;
  }

  json::Value compute(TypeIndex ti) {
    auto t = get(ti);
    if (!t)
      return json::Value("void");
    switch (t->kind()) {
    case LF_POINTER: {
      auto r = as<PointerRecord>(*t);
      if (!r || r->isPointerToMember())
        return json::Object{{"ptr", json::Value("void")}};
      return json::Object{{"ptr", type(r->getReferentType())}};
    }
    case LF_MODIFIER: {
      auto r = as<ModifierRecord>(*t);
      if (!r)
        return json::Value("void");
      json::Value m = type(r->getModifiedType());
      if ((r->getModifiers() & ModifierOptions::Const) != ModifierOptions::None)
        return json::Object{{"const", std::move(m)}};
      return m;
    }
    case LF_ARRAY: {
      auto r = as<ArrayRecord>(*t);
      if (!r)
        return json::Value("void");
      uint64_t es = sizeOf(r->getElementType());
      json::Object a{{"array", type(r->getElementType())}};
      if (es && r->getSize())
        a["n"] = int64_t(r->getSize() / es);
      return a;
    }
    case LF_PROCEDURE: {
      auto r = as<ProcedureRecord>(*t);
      if (!r)
        return json::Value("void");
      auto [params, variadic] = args(r->getArgumentList());
      json::Array ps;
      for (TypeIndex a : params)
        ps.push_back(type(a));
      return json::Object{{"fn", json::Object{{"ret", type(r->getReturnType())},
                                              {"params", std::move(ps)},
                                              {"variadic", variadic}}}};
    }
    case LF_MFUNCTION: {
      auto r = as<MemberFunctionRecord>(*t);
      if (!r)
        return json::Value("void");
      auto [params, variadic] = args(r->getArgumentList());
      json::Array ps;
      if (!r->getThisType().isNoneType())
        ps.push_back(type(r->getThisType()));
      for (TypeIndex a : params)
        ps.push_back(type(a));
      return json::Object{{"fn", json::Object{{"ret", type(r->getReturnType())},
                                              {"params", std::move(ps)},
                                              {"variadic", variadic}}}};
    }
    case LF_STRUCTURE: case LF_CLASS: case LF_INTERFACE: case LF_UNION: case LF_ENUM:
      return record(ti, *t);
    default:
      return json::Value("void");
    }
  }

  /// An argument list; a trailing "no type" means variadic.
  std::pair<std::vector<TypeIndex>, bool> args(TypeIndex list) {
    std::vector<TypeIndex> out;
    bool variadic = false;
    if (auto t = get(list); t && t->kind() == LF_ARGLIST)
      if (auto r = as<ArgListRecord>(*t))
        for (TypeIndex a : r->getIndices()) {
          if (a.isNoneType()) {
            variadic = true;
            continue;
          }
          out.push_back(a);
        }
    return {out, variadic};
  }

  json::Value record(TypeIndex ti, CVType t) {
    std::string kw = t.kind() == LF_UNION ? "union" : t.kind() == LF_ENUM ? "enum" : "struct";
    TypeIndex fi = full(ti);
    std::optional<CVType> ft = fi == ti ? t : get(fi);
    if (!ft)
      ft = t;
    StringRef bare;
    if (kw == "union") {
      if (auto r = as<UnionRecord>(*ft)) bare = r->getName();
    } else if (kw == "enum") {
      if (auto r = as<EnumRecord>(*ft)) bare = r->getName();
    } else if (auto r = as<ClassRecord>(*ft)) {
      bare = r->getName();
    }
    std::string bareName = bare.str();
    if (unnamed(bareName))
      return body(*ft, kw);
    std::string name = kw + " " + bareName;
    if (sink.claimedOrPlatform(name))
      return json::Value(name);
    if (!sink.wants(name))
      return json::Value("void");
    cache.insert({ti.getIndex(), json::Value(name)});
    cache.insert({fi.getIndex(), json::Value(name)});
    sink.claim(name);
    bool stillForward = false;
    if (kw == "union") {
      if (auto r = as<UnionRecord>(*ft)) stillForward = r->isForwardRef();
    } else if (kw == "enum") {
      if (auto r = as<EnumRecord>(*ft)) stillForward = r->isForwardRef();
    } else if (auto r = as<ClassRecord>(*ft)) {
      stillForward = r->isForwardRef();
    }
    if (stillForward)
      sink.defineType(name, json::Object{{"opaque", kw}});
    else
      sink.defineType(name, body(*ft, kw));
    return json::Value(name);
  }

  json::Value body(CVType t, const std::string &kw) {
    if (kw == "enum") {
      auto r = as<EnumRecord>(t);
      json::Array values;
      uint64_t size = 4;
      if (r) {
        size = sizeOf(r->getUnderlyingType());
        // Values as the underlying type has them (signed or not).
        TypeIndex u = r->getUnderlyingType();
        bool isSigned = u.isSimple() && (u.getSimpleKind() == SimpleTypeKind::Int32 ||
                                         u.getSimpleKind() == SimpleTypeKind::Int32Long ||
                                         u.getSimpleKind() == SimpleTypeKind::Int16Short ||
                                         u.getSimpleKind() == SimpleTypeKind::Int64Quad ||
                                         u.getSimpleKind() == SimpleTypeKind::SignedCharacter ||
                                         u.getSimpleKind() == SimpleTypeKind::NarrowCharacter);
        unsigned bits = unsigned(std::max<uint64_t>(1, size) * 8);
        for (const EnumeratorRecord &e : members(r->getFieldList()).enumerators) {
          int64_t v = e.getValue().getExtValue();
          if (isSigned && bits < 64 && (uint64_t(v) >> (bits - 1)) == 1 && uint64_t(v) < (1ull << bits))
            v -= int64_t(1ull << bits);
          values.push_back(json::Array{e.getName(), v});
        }
      }
      return json::Object{{"enum", json::Object{{"size", int64_t(size ? size : 4)},
                                                {"values", std::move(values)}}}};
    }
    TypeIndex fl;
    uint64_t size = 0;
    TypeIndex self;
    if (kw == "union") {
      if (auto r = as<UnionRecord>(t)) fl = r->getFieldList(), size = r->getSize();
    } else if (auto r = as<ClassRecord>(t)) {
      fl = r->getFieldList(), size = r->getSize();
    }
    Members m = members(fl);
    json::Array fields;
    uint64_t align = 1;
    for (const BaseClassRecord &b : m.bases) {
      std::string bn = "base";
      if (auto bt = get(full(b.getBaseType())))
        if (auto r = as<ClassRecord>(*bt))
          bn = r->getName().str();
      for (char &ch : bn)
        if (ch == ':' || ch == '<' || ch == '>' || ch == ',' || ch == ' ')
          ch = '_';
      fields.push_back(json::Array{bn, type(b.getBaseType()), int64_t(b.getBaseOffset() * 8)});
      align = std::max(align, alignOf(b.getBaseType()));
    }
    for (const DataMemberRecord &d : m.data) {
      TypeIndex ti = d.getType();
      int64_t bit = int64_t(d.getFieldOffset() * 8);
      std::optional<uint64_t> width;
      if (auto bt = get(ti); bt && bt->kind() == LF_BITFIELD)
        if (auto r = as<BitFieldRecord>(*bt)) {
          ti = r->getType();
          bit += r->getBitOffset();
          width = r->getBitSize();
        }
      json::Array f{d.getName(), type(ti), bit};
      if (width)
        f.push_back(int64_t(*width));
      fields.push_back(std::move(f));
      align = std::max(align, alignOf(ti));
    }
    (void)self;
    return json::Object{{kw, json::Object{{"size", int64_t(size)},
                                          {"align", int64_t(align)},
                                          {"fields", std::move(fields)}}}};
  }

  /// S_UDT: a typedef, unless it only names the record ("struct config"
  /// already is "config" in C++).
  void udt(StringRef name, TypeIndex ti) {
    if (!dbg::goodName(name) || sink.claimedOrPlatform(name))
      return;
    json::Value target = type(ti);
    if (auto s = target.getAsString()) {
      StringRef tn = *s;
      if (tn == name || tn.split(' ').second == name)
        return;
    }
    if (!sink.wants(name))
      return;
    sink.defineType(name, json::Object{{"typedef", std::move(target)}});
  }
};

/// Where a procedure's frame registers stand in its body relative to the
/// entry stack pointer (which points at the return address).
struct FrameRegs {
  std::optional<int64_t> sp, fp;
};

/// x64: from the procedure's UNWIND_INFO (docs/debuginfo-design.md, "Stack
/// variables"): the pushes and allocations of the prolog give RSP, a
/// UWOP_SET_FPREG the frame register (RSP at that point + 16 * offset).
FrameRegs x64Frame(const BinaryImage &image, uint64_t func, const FrameProcSym *fp) {
  FrameRegs f;
  auto ui = image.unwindInfoFor(func);
  if (!ui) {
    // A leaf without unwind info moves no stack pointer.
    if (fp && fp->TotalFrameBytes == 0 && fp->BytesOfCalleeSavedRegisters == 0)
      f.sp = 0;
    return f;
  }
  ArrayRef<uint8_t> b = image.bytesAt(*ui);
  if (b.size() < 4 || ((b[0] >> 3) & 0x4 /*UNW_FLAG_CHAININFO*/))
    return f;
  unsigned count = b[2], frameReg = b[3] & 0xf, frameOff = b[3] >> 4;
  if (b.size() < 4 + 2 * size_t(count))
    return f;
  // The codes, latest first: (stack growth, sets the frame register).
  std::vector<std::pair<int64_t, bool>> ops;
  for (unsigned i = 0; i < count;) {
    uint8_t op = b[5 + 2 * i] & 0xf, info = b[5 + 2 * i] >> 4;
    auto slot = [&](unsigned k) -> uint32_t {
      return i + k < count ? support::endian::read16le(b.data() + 4 + 2 * (i + k)) : 0;
    };
    switch (op) {
    case 0: ops.push_back({8, false}); i += 1; break;                   // PUSH_NONVOL
    case 1:                                                              // ALLOC_LARGE
      if (info == 0) { ops.push_back({int64_t(slot(1)) * 8, false}); i += 2; }
      else { ops.push_back({int64_t(slot(1) | (slot(2) << 16)), false}); i += 3; }
      break;
    case 2: ops.push_back({int64_t(info) * 8 + 8, false}); i += 1; break; // ALLOC_SMALL
    case 3: ops.push_back({0, true}); i += 1; break;                     // SET_FPREG
    case 4: case 6: case 8: i += 2; break;  // SAVE_NONVOL, EPILOG (v2), SAVE_XMM128
    case 5: case 7: case 9: i += 3; break;  // the _FAR forms
    default: return f;                      // PUSH_MACHFRAME: an interrupt frame
    }
  }
  int64_t depth = 0;
  for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
    depth += it->first;
    if (it->second && frameReg == 5 /*RBP*/)
      f.fp = -depth + 16 * int64_t(frameOff);
  }
  f.sp = -depth;
  return f;
}

/// x86: EBP after the standard `push ebp; mov ebp, esp` (entry - 4); other
/// prologs (frame pointer omitted) are not followed.
FrameRegs x86Frame(const BinaryImage &image, uint64_t func) {
  FrameRegs f;
  ArrayRef<uint8_t> b = image.bytesAt(func);
  if (b.size() >= 3 && b[0] == 0x55 &&
      ((b[1] == 0x8b && b[2] == 0xec) || (b[1] == 0x89 && b[2] == 0xe5)))
    f.fp = -4;
  return f;
}

/// Decorated C++ names ("?f@ns@@YAHH@Z") are the linkage names; C publics
/// (x86 "_check", "_f@8") only decorate the name the procedure already has.
bool isCxxDecorated(StringRef n) { return n.starts_with("?"); }

template <typename P>
void prototype(PdbTypes &types, LazyRandomTypeCollection *ids, const P &proc, dbg::TypeSink &sink) {
  TypeIndex ft = proc.type;
  if (proc.isId) {
    // S_*PROC32_ID: an IPI LF_FUNC_ID / LF_MFUNC_ID naming the type.
    if (!ids)
      return;
    auto t = ids->tryGetType(ft);
    if (!t)
      return;
    if (t->kind() == LF_FUNC_ID) {
      if (auto r = as<FuncIdRecord>(*t)) ft = r->getFunctionType(); else return;
    } else if (t->kind() == LF_MFUNC_ID) {
      if (auto r = as<MemberFuncIdRecord>(*t)) ft = r->getFunctionType(); else return;
    } else {
      return;
    }
  }
  auto t = types.get(ft);
  if (!t)
    return;
  TypeIndex ret, thisType, list;
  if (t->kind() == LF_PROCEDURE) {
    auto r = as<ProcedureRecord>(*t);
    if (!r) return;
    ret = r->getReturnType(), list = r->getArgumentList();
  } else if (t->kind() == LF_MFUNCTION) {
    auto r = as<MemberFunctionRecord>(*t);
    if (!r) return;
    ret = r->getReturnType(), list = r->getArgumentList(), thisType = r->getThisType();
  } else {
    return;
  }
  auto [args, variadic] = types.args(list);
  // Parameter names: S_LOCAL marked as parameters (optimized code), else
  // the first register-relative locals when their types line up.
  std::vector<std::string> names;
  if (!proc.params.empty()) {
    for (const auto &[n, ti] : proc.params)
      names.push_back(n);
  } else {
    for (size_t i = 0; i < proc.regrels.size(); ++i) {
      size_t argIndex = thisType.isNoneType() ? i : i - 1;
      TypeIndex want = (!thisType.isNoneType() && i == 0) ? thisType
                       : argIndex < args.size()           ? args[argIndex]
                                                           : TypeIndex();
      if (want.isNoneType() || proc.regrels[i].second != want)
        break;
      names.push_back(proc.regrels[i].first);
    }
  }
  json::Array params;
  size_t k = 0;
  if (!thisType.isNoneType()) {
    params.push_back(json::Object{{"name", k < names.size() ? names[k] : std::string("this")},
                                  {"type", types.type(thisType)}});
    ++k;
  }
  for (TypeIndex a : args) {
    params.push_back(json::Object{{"name", k < names.size() ? names[k] : std::string()},
                                  {"type", types.type(a)}});
    ++k;
  }
  sink.addApplied("func:" + utohexstr(proc.addr, /*LowerCase=*/true),
                  json::Object{{"func", json::Object{{"name", proc.name},
                                                     {"params", std::move(params)},
                                                     {"ret", types.type(ret)},
                                                     {"variadic", variadic}}}});
}

} // namespace

std::optional<DebugImport> dbg::importPdb(StringRef path, const BinaryImage &image,
                                             const TypeLibrary *platform, std::string &error,
                                             DebugProgress *progress) {
  auto cancelled = [&] {
    if (progress && progress->cancelled()) {
      error = "cancelled";
      return true;
    }
    return false;
  };
  std::unique_ptr<pdb::IPDBSession> session;
  if (Error e = pdb::NativeSession::createFromPdbPath(path, session)) {
    error = "cannot read the PDB: " + toString(std::move(e));
    return std::nullopt;
  }
  pdb::PDBFile &file = static_cast<pdb::NativeSession &>(*session).getPDBFile();
  auto dbi = file.getPDBDbiStream();
  if (!dbi) {
    error = "the PDB has no DBI stream: " + toString(dbi.takeError());
    return std::nullopt;
  }
  DebugImport imp;
  imp.kind = "pdb";
  imp.source = "PDB: " + path.str();
  Reader r{file, image, imp, {}};
  for (const object::coff_section &sec : dbi->getSectionHeaders())
    r.sectionRva.push_back(sec.VirtualAddress);
  if (r.sectionRva.empty())
    imp.warnings.push_back("no section headers in the DBI stream: addresses unknown");

  // Types (TPI) and, for the _ID procedure forms, function ids (IPI).
  std::optional<PdbTypes> types;
  dbg::TypeSink sink(platform, imp);
  LazyRandomTypeCollection *ids = nullptr;
  if (file.hasPDBTpiStream()) {
    if (auto tpi = file.getPDBTpiStream()) {
      tpi->buildHashMap();
      types.emplace(PdbTypes{*tpi, tpi->typeCollection(), sink, platform, {}, {}});
    } else {
      imp.warnings.push_back("cannot read the type stream: " + toString(tpi.takeError()));
    }
  }
  if (file.hasPDBIpiStream()) {
    if (auto ipi = file.getPDBIpiStream())
      ids = &ipi->typeCollection();
    else
      consumeError(ipi.takeError());
  }
  std::vector<std::pair<std::string, TypeIndex>> udts;

  // The symbol record stream: publics (decorated names by address) and
  // global data (linkers keep S_GDATA32 here, not in the modules).
  std::map<uint64_t, std::string> publics;
  std::map<uint64_t, bool> publicIsCode;
  std::vector<DataSym> globalData;
  if (progress)
    progress->setPhase("symbols", 0);
  if (file.hasPDBSymbolStream()) {
    if (auto syms = file.getPDBSymbolStream()) {
      for (const CVSymbol &sym : syms->getSymbolArray()) {
        if (sym.kind() == S_UDT) {
          if (auto u = SymbolDeserializer::deserializeAs<UDTSym>(sym))
            udts.push_back({u->Name.str(), u->Type});
          else
            consumeError(u.takeError());
          continue;
        }
        if (sym.kind() == S_GDATA32 || sym.kind() == S_LDATA32) {
          if (auto data = SymbolDeserializer::deserializeAs<DataSym>(sym))
            globalData.push_back(*data);
          else
            consumeError(data.takeError());
          continue;
        }
        if (sym.kind() != S_PUB32)
          continue;
        auto pub = SymbolDeserializer::deserializeAs<PublicSym32>(sym);
        if (!pub) {
          consumeError(pub.takeError());
          continue;
        }
        if (auto a = r.address(pub->Segment, pub->Offset)) {
          publics.emplace(*a, pub->Name.str());
          publicIsCode[*a] = (pub->Flags & PublicSymFlags::Function) != PublicSymFlags::None ||
                             image.isExecutable(*a);
        }
      }
    } else {
      imp.warnings.push_back("cannot read the symbol stream: " + toString(syms.takeError()));
    }
  }

  // Module streams: procedures and globals with their names and extents.
  std::map<uint64_t, bool> named;
  unsigned unplaced = 0;
  auto addGlobal = [&](uint64_t a, const DataSym &data) {
    if (types && !data.Type.isNoneType())
      sink.addApplied("global:" + utohexstr(a, true),
                      json::Object{{"type", types->type(data.Type)}, {"var", data.Name.str()}});
  };
  // Source lines: C13 line subsections of each module, file names
  // through its checksums and the PDB's string table.
  pdb::PDBStringTable *strings = nullptr;
  if (auto st = file.getStringTable())
    strings = &*st;
  else
    consumeError(st.takeError());
  dbg::FileTable fileIndex{imp, {}};
  auto readLines = [&](const pdb::ModuleDebugStreamRef &mod) {
    if (!strings || !mod.hasDebugSubsections())
      return;
    auto sums = mod.findChecksumsSubsection();
    if (!sums) {
      consumeError(sums.takeError());
      return;
    }
    std::map<uint32_t, uint32_t> fileOf; // checksum offset -> files index
    auto fileFor = [&](uint32_t nameIndex) -> std::optional<uint32_t> {
      if (auto it = fileOf.find(nameIndex); it != fileOf.end())
        return it->second;
      auto e = sums->getArray().at(nameIndex);
      if (e == sums->getArray().end())
        return std::nullopt;
      auto name = strings->getStringForID(e->FileNameOffset);
      if (!name) {
        consumeError(name.takeError());
        return std::nullopt;
      }
      return fileOf[nameIndex] = fileIndex(*name);
    };
    for (const DebugSubsectionRecord &ss : mod.subsections()) {
      if (ss.kind() != DebugSubsectionKind::Lines)
        continue;
      DebugLinesSubsectionRef lines;
      if (Error e = lines.initialize(BinaryStreamReader(ss.getRecordData()))) {
        consumeError(std::move(e));
        continue;
      }
      const LineFragmentHeader *h = lines.header();
      auto base = r.address(h->RelocSegment, h->RelocOffset);
      if (!base)
        continue;
      for (const LineColumnEntry &block : lines) {
        auto f = fileFor(block.NameIndex);
        if (!f)
          continue;
        for (const LineNumberEntry &ln : block.LineNumbers) {
          uint32_t line = LineInfo(ln.Flags).getStartLine();
          // 0xfeefee / 0xf00f00: compiler-made code without a source line.
          if (line == 0xfeefee || line == 0xf00f00)
            line = 0;
          imp.lines.push_back({*base + ln.Offset, *f, line});
        }
      }
      imp.lines.push_back({*base + h->CodeSize, 0, 0});
    }
  };
  // CodeView register names ("edi", "xmm0") for the image's CPU.
  CPUType regCpu = image.arch() == BinaryImage::Arch::X86_32  ? CPUType::Intel80386
                   : image.arch() == BinaryImage::Arch::AArch64 ? CPUType::ARM64
                                                               : CPUType::X64;
  auto regNames = getRegisterNames(regCpu);
  auto regName = [&](uint16_t reg) {
    std::string n = regNames.toString(reg).str();
    if (n.empty())
      return "reg" + std::to_string(reg);
    if (auto u = n.find('_'); u != std::string::npos && n.substr(0, u).find_first_of("0123456789") != std::string::npos)
      n = n.substr(u + 1); // "AMD64_R8D" -> "R8D"; "ARM64_X0" -> "X0"
    return StringRef(n).lower();
  };
  const pdb::DbiModuleList &mods = dbi->modules();
  if (progress)
    progress->setPhase("modules", mods.getModuleCount());
  for (uint32_t i = 0; i < mods.getModuleCount(); ++i) {
    if (cancelled())
      return std::nullopt;
    if (progress)
      ++progress->done;
    pdb::DbiModuleDescriptor desc = mods.getModuleDescriptor(i);
    uint16_t sn = desc.getModuleStreamIndex();
    if (sn == pdb::kInvalidStreamIndex)
      continue;
    auto stream = file.createIndexedStream(sn);
    if (!stream)
      continue;
    pdb::ModuleDebugStreamRef mod(desc, std::move(stream));
    if (Error e = mod.reload()) {
      imp.warnings.push_back("module " + desc.getModuleName().str() + ": " + toString(std::move(e)));
      continue;
    }
    bool hadError = false;
    // The procedure being read: scope depth, its type, parameter names,
    // stack variables (register-relative; FramePtr: the S_FRAMEPROC's
    // frame register).
    unsigned depth = 0, inlineDepth = 0;
    static constexpr uint16_t FramePtr = 0xffff;
    struct StackVar {
      std::string name;
      TypeIndex type;
      uint16_t reg = 0;
      int64_t off = 0;
      bool conflict = false;
    };
    struct Proc {
      uint64_t addr = 0;
      std::string name;
      TypeIndex type;
      bool isId = false;
      std::vector<std::pair<std::string, TypeIndex>> params, regrels;
      std::optional<FrameProcSym> frame = {};
      std::vector<StackVar> vars = {};
      bool pendingLocal = false; // the last S_LOCAL awaits its ranges
    };
    std::optional<Proc> proc;
    auto inBody = [&] { return proc && depth >= 1 && inlineDepth == 0; };
    // The last S_LOCAL (variable or parameter) and its type's size, for
    // the register ranges after it.
    std::optional<std::pair<std::string, uint64_t>> lastLocal;
    // A stack variable's home from one more S_DEFRANGE_*: the same each
    // time, or none.
    auto range = [&](uint16_t reg, int64_t off) {
      if (!inBody() || !proc->pendingLocal || proc->vars.empty())
        return;
      StackVar &v = proc->vars.back();
      if (v.reg == 0) {
        v.reg = reg;
        v.off = off;
      } else if (v.reg != reg || v.off != off) {
        v.conflict = true;
      }
    };
    auto emitVars = [&](const Proc &p) {
      if (!types || p.vars.empty())
        return;
      FrameRegs fr;
      CPUType cpu = CPUType::X64;
      if (image.arch() == BinaryImage::Arch::X86_64) {
        fr = x64Frame(image, p.addr, p.frame ? &*p.frame : nullptr);
      } else if (image.arch() == BinaryImage::Arch::X86_32) {
        fr = x86Frame(image, p.addr);
        cpu = CPUType::Intel80386;
      } else {
        return;
      }
      std::set<int64_t> seen;
      for (const StackVar &v : p.vars) {
        if (v.conflict || !v.reg || v.name.empty())
          continue;
        RegisterId reg = RegisterId(v.reg);
        if (v.reg == FramePtr) {
          if (!p.frame)
            continue;
          reg = p.frame->getLocalFramePtrReg(cpu);
        }
        std::optional<int64_t> base;
        if (reg == RegisterId::RSP || reg == RegisterId::ESP)
          base = cpu == CPUType::X64 ? fr.sp : std::nullopt;
        else if (reg == RegisterId::RBP || reg == RegisterId::EBP)
          base = fr.fp;
        else if (reg == RegisterId::VFRAME && cpu == CPUType::Intel80386)
          base = 0; // x86 without a frame pointer: ESP on entry
        if (!base) {
          ++unplaced;
          continue;
        }
        int64_t at = *base + v.off;
        // At or above the return address: parameters and their home area.
        if (at >= 0 || !seen.insert(at).second)
          continue;
        sink.addApplied("local:" + utohexstr(p.addr, true) + ":-" + utohexstr(uint64_t(-at), true),
                        json::Object{{"type", types->type(v.type)}, {"var", v.name}});
      }
    };
    for (const CVSymbol &sym : mod.symbols(&hadError)) {
      switch (sym.kind()) {
      case S_GPROC32:
      case S_LPROC32:
      case S_GPROC32_ID:
      case S_LPROC32_ID: {
        ++depth;
        auto p = SymbolDeserializer::deserializeAs<ProcSym>(sym);
        if (!p) {
          consumeError(p.takeError());
          break;
        }
        auto a = r.address(p->Segment, p->CodeOffset);
        if (!a)
          break;
        std::string name = p->Name.str();
        if (auto pub = publics.find(*a); pub != publics.end() && isCxxDecorated(pub->second))
          name = pub->second;
        r.add(*a, p->CodeSize, name, true);
        named[*a] = true;
        if (depth == 1)
          proc = Proc{*a, p->Name.str(), p->FunctionType,
                      sym.kind() == S_GPROC32_ID || sym.kind() == S_LPROC32_ID, {}, {}};
        break;
      }
      case S_INLINESITE:
      case S_INLINESITE2:
        ++inlineDepth;
        ++depth;
        break;
      case S_BLOCK32:
      case S_THUNK32:
      case S_SEPCODE:
      case S_WITH32:
        ++depth;
        break;
      case S_INLINESITE_END:
        if (inlineDepth)
          --inlineDepth;
        [[fallthrough]];
      case S_END:
      case S_PROC_ID_END:
        if (depth && --depth == 0 && proc) {
          if (types)
            prototype(*types, ids, *proc, sink);
          emitVars(*proc);
          proc.reset();
        }
        break;
      case S_FRAMEPROC:
        if (proc && depth == 1) {
          if (auto f = SymbolDeserializer::deserializeAs<FrameProcSym>(sym))
            proc->frame = *f;
          else
            consumeError(f.takeError());
        }
        break;
      case S_LOCAL:
        if (proc)
          proc->pendingLocal = false;
        lastLocal.reset();
        if (auto l = SymbolDeserializer::deserializeAs<LocalSym>(sym)) {
          if (inBody())
            lastLocal = {l->Name.str(), 0};
          bool param = (l->Flags & LocalSymFlags::IsParameter) != LocalSymFlags::None;
          if (proc && depth == 1 && param)
            proc->params.push_back({l->Name.str(), l->Type});
          if (inBody() && !param) {
            proc->vars.push_back({l->Name.str(), l->Type, 0, 0, false});
            proc->pendingLocal = true;
          }
        } else {
          consumeError(l.takeError());
        }
        break;
      case S_DEFRANGE_FRAMEPOINTER_REL:
        if (auto d = SymbolDeserializer::deserializeAs<DefRangeFramePointerRelSym>(sym))
          range(FramePtr, d->Hdr.Offset);
        else
          consumeError(d.takeError());
        break;
      case S_DEFRANGE_FRAMEPOINTER_REL_FULL_SCOPE:
        if (auto d = SymbolDeserializer::deserializeAs<DefRangeFramePointerRelFullScopeSym>(sym))
          range(FramePtr, d->Offset);
        else
          consumeError(d.takeError());
        break;
      case S_DEFRANGE_REGISTER_REL:
        if (auto d = SymbolDeserializer::deserializeAs<DefRangeRegisterRelSym>(sym)) {
          if (!d->hasSpilledUDTMember())
            range(d->Hdr.Register, d->Hdr.BasePointerOffset);
        } else {
          consumeError(d.takeError());
        }
        break;
      case S_DEFRANGE_REGISTER:
        // Lives in a register over a range, less its gaps (optimized code).
        if (inBody() && lastLocal) {
          if (auto d = SymbolDeserializer::deserializeAs<DefRangeRegisterSym>(sym)) {
            std::string where = regName(d->Hdr.Register);
            if (auto lo = r.address(d->Range.ISectStart, d->Range.OffsetStart)) {
              uint64_t from = *lo, end = *lo + d->Range.Range;
              std::vector<LocalVariableAddrGap> gaps(d->Gaps.begin(), d->Gaps.end());
              llvm::sort(gaps, [](const auto &a, const auto &b) { return a.GapStartOffset < b.GapStartOffset; });
              for (const LocalVariableAddrGap &g : gaps) {
                uint64_t gs = *lo + g.GapStartOffset;
                if (gs > from)
                  imp.varLocs.push_back({from, gs, lastLocal->first, where});
                from = std::max(from, gs + g.Range);
              }
              if (end > from)
                imp.varLocs.push_back({from, end, lastLocal->first, where});
            }
          } else {
            consumeError(d.takeError());
          }
        }
        if (inBody() && proc->pendingLocal && !proc->vars.empty())
          proc->vars.back().conflict = true;
        break;
      case S_DEFRANGE_SUBFIELD_REGISTER:
      case S_DEFRANGE_SUBFIELD:
      case S_DEFRANGE:
        // Lives in a register (part of the time): no single stack home.
        if (inBody() && proc->pendingLocal && !proc->vars.empty())
          proc->vars.back().conflict = true;
        break;
      case S_REGREL32:
        lastLocal.reset();
        if (proc)
          proc->pendingLocal = false;
        if (auto l = SymbolDeserializer::deserializeAs<RegRelativeSym>(sym)) {
          if (proc && depth == 1)
            proc->regrels.push_back({l->Name.str(), l->Type});
          if (inBody())
            proc->vars.push_back({l->Name.str(), l->Type, uint16_t(l->Register), int64_t(int32_t(l->Offset)), false});
        } else {
          consumeError(l.takeError());
        }
        break;
      case S_BPREL32:
        lastLocal.reset();
        if (proc)
          proc->pendingLocal = false;
        if (auto l = SymbolDeserializer::deserializeAs<BPRelativeSym>(sym)) {
          if (proc && depth == 1)
            proc->regrels.push_back({l->Name.str(), l->Type});
          if (inBody())
            proc->vars.push_back({l->Name.str(), l->Type, uint16_t(RegisterId::EBP), l->Offset, false});
        } else {
          consumeError(l.takeError());
        }
        break;
      case S_UDT:
        if (auto u = SymbolDeserializer::deserializeAs<UDTSym>(sym); u && depth == 0)
          udts.push_back({u->Name.str(), u->Type});
        break;
      case S_GDATA32:
      case S_LDATA32: {
        auto data = SymbolDeserializer::deserializeAs<DataSym>(sym);
        if (!data) {
          consumeError(data.takeError());
          break;
        }
        auto a = r.address(data->Segment, data->DataOffset);
        if (!a)
          break;
        std::string name = data->Name.str();
        if (auto p = publics.find(*a); p != publics.end() && isCxxDecorated(p->second))
          name = p->second;
        r.add(*a, 0, name, false);
        named[*a] = true;
        addGlobal(*a, *data);
        break;
      }
      default:
        break;
      }
    }
    if (hadError)
      imp.warnings.push_back("module " + desc.getModuleName().str() + ": malformed symbol records");
    readLines(mod);
  }
  for (const DataSym &data : globalData) {
    auto a = r.address(data.Segment, data.DataOffset);
    if (!a || named.count(*a))
      continue;
    std::string name = data.Name.str();
    if (auto p = publics.find(*a); p != publics.end() && isCxxDecorated(p->second))
      name = p->second;
    r.add(*a, 0, name, false);
    named[*a] = true;
    addGlobal(*a, data);
  }
  // Publics without a procedure or data record (assembly, stripped modules).
  for (const auto &[a, n] : publics)
    if (!named.count(a))
      r.add(a, 0, n, publicIsCode[a]);
  if (types) {
    for (const auto &[n, ti] : udts)
      types->udt(n, ti);
    // Every named record and enum (the Types pane shows them all).
    if (progress)
      progress->setPhase("types", types->types.size());
    unsigned n = 0;
    for (std::optional<TypeIndex> ti = types->types.getFirst(); ti; ti = types->types.getNext(*ti)) {
      if (progress && (++n & 1023) == 0) {
        progress->done = n;
        if (cancelled())
          return std::nullopt;
      }
      CVType t = types->types.getType(*ti);
      if (t.kind() == LF_STRUCTURE || t.kind() == LF_CLASS || t.kind() == LF_UNION ||
          t.kind() == LF_ENUM || t.kind() == LF_INTERFACE)
        types->type(*ti);
    }
  }
  if (unplaced)
    imp.warnings.push_back(std::to_string(unplaced) +
                           " stack variables skipped (frame register not followed)");
  imp.entries = sink.finish();
  return imp;
}
