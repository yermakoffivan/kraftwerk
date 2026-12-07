//===- Import.cpp - Debug info into a DebugImport --------------------------===//
//
// docs/debuginfo-design.md: the PDB or DWARF reader by kind, and what both
// share.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Service/DebugInfo.h"

#include "kraftwerk/Support/BinaryImage.h"

#include "llvm/ADT/STLExtras.h"

using namespace llvm;
using namespace kraftwerk;
using namespace kraftwerk::service;

unsigned DebugImport::functions() const {
  return unsigned(count_if(symbols, [](const Symbol &s) { return s.isFunction; }));
}

unsigned DebugImport::globals() const {
  return unsigned(symbols.size()) - functions();
}

void dbg::finishSymbols(DebugImport &imp) {
  std::stable_sort(imp.symbols.begin(), imp.symbols.end(),
                   [](const DebugImport::Symbol &a, const DebugImport::Symbol &b) {
                     if (a.addr != b.addr)
                       return a.addr < b.addr;
                     return a.isFunction && !b.isFunction;
                   });
  std::vector<DebugImport::Symbol> out;
  for (DebugImport::Symbol &s : imp.symbols) {
    if (s.name.empty())
      continue;
    if (!out.empty() && out.back().addr == s.addr) {
      if (!out.back().size)
        out.back().size = s.size;
      continue;
    }
    out.push_back(std::move(s));
  }
  imp.symbols = std::move(out);
}

std::optional<DebugImport> service::importDebugInfo(const DebugLocation &loc, StringRef path,
                                                    const BinaryImage &image, std::string &error) {
  std::optional<DebugImport> imp;
  if (loc.kind == DebugLocation::Kind::Pdb)
    imp = dbg::importPdb(path, image, error);
  else if (loc.kind == DebugLocation::Kind::Dwarf)
    imp = dbg::importDwarf(path, image, error);
  else
    error = "the binary names no debug info";
  if (!imp)
    return std::nullopt;
  imp->identity = loc.identity();
  imp->path = path.str();
  // Only what lies in the image: functions in code, globals in mapped
  // memory (a debug file of another build or layout says otherwise).
  size_t before = imp->symbols.size();
  llvm::erase_if(imp->symbols, [&](const DebugImport::Symbol &s) {
    return s.isFunction ? !image.isExecutable(s.addr) : image.bytesAt(s.addr).empty();
  });
  if (size_t dropped = before - imp->symbols.size())
    imp->warnings.push_back(std::to_string(dropped) + " symbols outside the image skipped");
  dbg::finishSymbols(*imp);
  return imp;
}
