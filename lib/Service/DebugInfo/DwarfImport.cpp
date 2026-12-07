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
#include "kraftwerk/Support/BinaryImage.h"

#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/DebugInfo/DWARF/DWARFDie.h"
#include "llvm/DebugInfo/DWARF/DWARFUnit.h"
#include "llvm/Object/MachOUniversal.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MemoryBuffer.h"

using namespace llvm;
using namespace kraftwerk;
using namespace kraftwerk::service;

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

} // namespace

std::optional<DebugImport> dbg::importDwarf(StringRef path, const BinaryImage &image,
                                               std::string &error) {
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
  return imp;
}
