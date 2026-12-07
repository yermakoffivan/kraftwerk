//===- TypeLibrary.h - Platform type libraries (format v2) -------*- C++ -*-===//
//
// The types and prototypes of one platform and architecture, generated from
// the platform headers by scripts/types/generate.py into
// data/types/PLATFORM-ARCH.types (JSON Lines, docs/types-design.md) and
// embedded compressed. A library is indexed by kind and name on first use;
// each entry is parsed when it is first asked for.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_TYPELIBRARY_H
#define KRAFTWERK_SERVICE_TYPELIBRARY_H

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace kraftwerk {
class BinaryImage;
}

namespace kraftwerk::service {

/// The type library for a binary's platform and architecture
/// ("windows-x64", "linux-x86", "macos-arm64"; see TypeLibrary::get).
std::string typeLibraryName(const BinaryImage &image);
/// The platform library's name, whatever the image is routed to.
std::string platformLibraryName(const BinaryImage &image);
/// Routes an image to another registered library (a project's user types
/// over its platform library, see TypeLibrary::overlay); empty restores the
/// platform library. typeLibraryName (and so PrototypeDB::forImage) follow.
void setTypeLibraryFor(const BinaryImage *image, const std::string &name);

class TypeLibrary {
public:
  /// Applied: types the user applied to the binary ("func:401000" a
  /// function's prototype, "global:402010" / "local:401000:-58" a global's
  /// or stack variable's type and name; user overlays only).
  enum Kind { Type, Func, Consts, Const, Umbrella, Applied, NumKinds };

  /// An embedded library by name ("windows-x64", "linux-x86", ...); null if
  /// there is none or it does not load.
  static const TypeLibrary *get(llvm::StringRef name);
  /// The names of the embedded libraries.
  static std::vector<std::string> available();
  /// Parses a library from its text (tests and tools).
  static std::unique_ptr<TypeLibrary> fromText(std::string text, std::string name);
  /// A library of `entries` (lines without a header) over `base`: lookups
  /// see its own entries first, then the base's.
  static std::unique_ptr<TypeLibrary> overlay(std::string entries, const TypeLibrary &base,
                                              std::string name);
  /// Registers a library under its name for get() (kept for the process's
  /// lifetime: lifts in flight may hold it).
  static const TypeLibrary *add(std::unique_ptr<TypeLibrary> lib);
  /// The library an overlay lies over (null for a platform library).
  const TypeLibrary *baseLibrary() const { return base; }
  /// Whether an entry is one of this library's own lines (for an overlay,
  /// a user entry).
  bool own(Kind k, llvm::StringRef name) const { return index[k].count(name) != 0; }

  /// Where an entry comes from, walking the overlay chain: "user" (a
  /// project's declarations), "debug" (debug info) or "platform"; empty if
  /// no library in the chain has it.
  llvm::StringRef origin(Kind k, llvm::StringRef name) const;
  /// The platform library at the bottom of the chain.
  const TypeLibrary &platformBase() const { return base ? base->platformBase() : *this; }
  const std::string &name() const { return libName; }
  const std::string &platform() const { return platformName; }
  const std::string &arch() const { return archName; }
  unsigned pointerSize() const { return pointer; }
  const std::vector<std::string> &sources() const { return sourceNames; }
  const std::string &error() const { return loadError; }
  bool ok() const { return loadError.empty(); }

  /// The whole entry (one JSON line) of a kind and name; null if absent.
  /// The pointer stays valid for the library's lifetime.
  const llvm::json::Object *entry(Kind k, llvm::StringRef name) const;
  /// Names of a kind, sorted: those starting with `filter`, or with
  /// `substring` those containing it (ignoring case); at most `limit`.
  std::vector<std::string> names(Kind k, llvm::StringRef filter,
                                 unsigned limit, bool substring = false) const;
  size_t count(Kind k) const { return index[k].size() + (base ? base->count(k) : 0); }

  //===--- Type expressions ----------------------------------------------===//

  /// The definition ("def") of a named type; null if unknown.
  const llvm::json::Value *definition(llvm::StringRef name) const;
  /// Follows type names, typedefs and const to what they are: a definition
  /// object (builtin, struct, union, enum, opaque) or an expression object
  /// (ptr, array, fn, inline struct/union/enum). Null for unknown names.
  const llvm::json::Value *resolve(const llvm::json::Value &t) const;

  struct Layout {
    enum Class { Int, FP, Record, Void, Pointer, Array, Function, Unknown };
    Class cls = Unknown;
    uint64_t size = 0, align = 0;
    bool isSigned = false;
  };
  Layout layout(const llvm::json::Value &t) const;

  /// C spelling of a type, as the declaration of `decl` if given
  /// ("char *argv[]", "int (*cb)(void *)").
  std::string spell(const llvm::json::Value &t, llvm::StringRef decl = "") const;
  /// The spelling with typedefs followed ("LPSTARTUPINFOW" ->
  /// "struct _STARTUPINFOW *", "DWORD" -> "unsigned long").
  std::string canonicalSpelling(const llvm::json::Value &t) const;
  /// The C definition of a named type, field offsets as comments.
  std::string definitionText(llvm::StringRef name) const;
  /// A function's declaration ("HANDLE CreateFileW(LPCWSTR lpFileName, ...)").
  std::string declarationText(llvm::StringRef func) const;
  /// What to #include for a declaring header: the umbrella that covers it
  /// (windows.h), else the header itself.
  std::string includeFor(llvm::StringRef header) const;
  /// The name of `value` in a constant set: the matching constant, or for a
  /// flags set the OR of its bits ("GENERIC_READ | GENERIC_WRITE") with
  /// leftover bits in hex; empty if nothing matches.
  std::string constantName(llvm::StringRef set, int64_t value) const;

private:
  TypeLibrary() = default;
  void load(std::string text);

  std::string libName, platformName, archName, loadError;
  std::vector<std::string> sourceNames;
  unsigned pointer = 8;
  const TypeLibrary *base = nullptr;
  std::string data;
  std::map<llvm::StringRef, llvm::StringRef> index[NumKinds];
  mutable std::mutex mu;
  mutable std::map<const char *, std::unique_ptr<llvm::json::Value>> parsed;
};

} // namespace kraftwerk::service

#endif
