//===- TypeSink.h - Debug types as type library lines -----------*- C++ -*-===//
//
// What the PDB and DWARF readers share (docs/debuginfo-design.md, phase 3):
// type library lines (format v2, docs/types-design.md) for the debug layer,
// named once each, over the platform library. A named type the platform
// library defines is not defined again (its headers, constant sets and
// #includes stay in effect); builtins map to the platform's names.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_LIB_SERVICE_DEBUGINFO_TYPESINK_H
#define KRAFTWERK_LIB_SERVICE_DEBUGINFO_TYPESINK_H

#include "kraftwerk/Service/DebugInfo.h"

#include "llvm/Support/JSON.h"

#include <map>
#include <set>
#include <string>

namespace kraftwerk::service {
class TypeLibrary;

namespace dbg {

class TypeSink {
public:
  TypeSink(const TypeLibrary *platform, DebugImport &imp) : plat(platform), imp(imp) {}

  /// Whether a named type still needs a definition from debug info: not
  /// defined by the platform (unless only declared there) and not yet here.
  /// A name the loader cannot index (`"` or `\`) is refused and counted.
  bool wants(llvm::StringRef name);
  /// Marks `name` as being defined (recursive records refer to it by name
  /// before their definition is complete).
  void claim(llvm::StringRef name) { claimed.insert(name.str()); }
  bool claimedOrPlatform(llvm::StringRef name) const;
  void defineType(llvm::StringRef name, llvm::json::Value def);
  void addApplied(llvm::StringRef key, llvm::json::Object rest);

  enum class Class { Int, FP, Bool, Void, Char };
  /// A builtin type's name: `preferred` if the platform has it with that
  /// size and class, else the usual name for the size ("int", "long long",
  /// "double"); a builtin the platform lacks is added.
  std::string builtin(Class cls, bool isSigned, uint64_t size, llvm::StringRef preferred = "");

  unsigned pointerSize() const;
  void warn(std::string w) { imp.warnings.push_back(std::move(w)); }
  /// The lines, sorted by (kind, name); also counts skipped names.
  std::string finish();

private:
  const TypeLibrary *plat;
  DebugImport &imp;
  std::set<std::string> claimed;
  std::map<std::pair<std::string, std::string>, std::string> lines;
  unsigned badNames = 0;
};

/// A name the loader can index.
bool goodName(llvm::StringRef name);

} // namespace dbg
} // namespace kraftwerk::service

#endif
