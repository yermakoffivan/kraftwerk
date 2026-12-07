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
#include "kraftwerk/Support/BinaryImage.h"

#include "llvm/DebugInfo/CodeView/SymbolDeserializer.h"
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

#include <map>

using namespace llvm;
using namespace llvm::codeview;
using namespace kraftwerk;
using namespace kraftwerk::service;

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

/// Decorated C++ names ("?f@ns@@YAHH@Z") are the linkage names; C publics
/// (x86 "_check", "_f@8") only decorate the name the procedure already has.
bool isCxxDecorated(StringRef n) { return n.starts_with("?"); }

} // namespace

std::optional<DebugImport> dbg::importPdb(StringRef path, const BinaryImage &image,
                                             std::string &error) {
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

  // The symbol record stream: publics (decorated names by address) and
  // global data (linkers keep S_GDATA32 here, not in the modules).
  std::map<uint64_t, std::string> publics;
  std::map<uint64_t, bool> publicIsCode;
  std::vector<DataSym> globalData;
  if (file.hasPDBSymbolStream()) {
    if (auto syms = file.getPDBSymbolStream()) {
      for (const CVSymbol &sym : syms->getSymbolArray()) {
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
  const pdb::DbiModuleList &mods = dbi->modules();
  for (uint32_t i = 0; i < mods.getModuleCount(); ++i) {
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
    for (const CVSymbol &sym : mod.symbols(&hadError)) {
      switch (sym.kind()) {
      case S_GPROC32:
      case S_LPROC32:
      case S_GPROC32_ID:
      case S_LPROC32_ID: {
        auto proc = SymbolDeserializer::deserializeAs<ProcSym>(sym);
        if (!proc) {
          consumeError(proc.takeError());
          break;
        }
        auto a = r.address(proc->Segment, proc->CodeOffset);
        if (!a)
          break;
        std::string name = proc->Name.str();
        if (auto p = publics.find(*a); p != publics.end() && isCxxDecorated(p->second))
          name = p->second;
        r.add(*a, proc->CodeSize, name, true);
        named[*a] = true;
        break;
      }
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
        break;
      }
      default:
        break;
      }
    }
    if (hadError)
      imp.warnings.push_back("module " + desc.getModuleName().str() + ": malformed symbol records");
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
  }
  // Publics without a procedure or data record (assembly, stripped modules).
  for (const auto &[a, n] : publics)
    if (!named.count(a))
      r.add(a, 0, n, publicIsCode[a]);
  return imp;
}
