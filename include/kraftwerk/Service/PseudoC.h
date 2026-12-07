//===- PseudoC.h - Readable C from the C view's LLVM IR ----------*- C++ -*-===//
//
// See PseudoC.cpp (based on remill-ir2c).
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_PSEUDOC_H
#define KRAFTWERK_SERVICE_PSEUDOC_H

#include "llvm/IR/Function.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace kraftwerk::service {

class PrototypeDB;
class TypeLibrary;

struct PseudoC {
  std::string text;
  std::vector<uint64_t> lineAddrs; // per line: the instruction address (0: none)
  unsigned unsupported = 0;        // constructs printed as UNSUPPORTED(...)
};

/// `f` (an optimized C-view function) as C; `base` maps its debug lines to
/// addresses (line = address - base + 1).
/// `paramTypes` and `retType`: C type spellings from the function's
/// prototype ("" where none; pointers default to void *).
/// `paramFirstFields`: for struct-pointer parameters, the name of the
/// field at offset 0 (accesses through the pointer itself are that field).
/// `types`: the binary's platform types; calls of functions it declares get
/// their header #included and constant arguments named (FILE_SHARE_READ,
/// NULL). `readString(addr, unit)`: the C string at an address (for
/// constant char pointer arguments), nullopt if there is none. `entry`: the
/// function's address (its applied stack variables, PrototypeDB).
using StringReader = std::function<std::optional<std::string>(uint64_t addr, unsigned unit)>;
PseudoC printPseudoC(llvm::Function &f, uint64_t base,
                     const std::vector<std::string> &paramTypes = {},
                     const std::string &retType = "",
                     const std::vector<std::string> &paramFirstFields = {},
                     const PrototypeDB *types = nullptr,
                     const StringReader &readString = nullptr,
                     uint64_t entry = 0);

/// Pseudo C without the library's headers: its non-standard #include lines
/// replaced by what the text uses from `lib`: forward declarations of
/// records used only through pointers, the type definitions (dependencies
/// first), #defines of the constants and the function declarations.
/// `lineAddrs` (one per line of `text`) is kept in step: new lines get 0.
/// With `nonPlatformOnly` (an overlay library) the #includes stay and only
/// the user's and debug info's entries are defined, after them. Types the text
/// already defines are not repeated.
void makeSelfContained(std::string &text, std::vector<uint64_t> &lineAddrs,
                       const TypeLibrary &lib, bool nonPlatformOnly = false);

} // namespace kraftwerk::service

#endif
