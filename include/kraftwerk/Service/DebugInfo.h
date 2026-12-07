//===- DebugInfo.h - PDB and DWARF: where they are, what they hold -*- C++ -*-===//
//
// Debug info for a binary (docs/debuginfo-design.md): the PDB a PE file's
// CodeView record names, DWARF in an ELF or Mach-O file or in a local debug
// file that provably belongs to it (build id, .gnu_debuglink CRC, dSYM UUID).
// Only local files are looked at; nothing here uses the network.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_DEBUGINFO_H
#define KRAFTWERK_SERVICE_DEBUGINFO_H

#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace kraftwerk::service {

/// Where to look besides the binary's own directory.
struct LocateOptions {
  /// An explicit debug file (--pdb / --debug-file, "Choose file"): checked
  /// first, and the only candidate when set.
  std::string explicitFile;
  /// Debug directories laid out like /usr/lib/debug (.build-id/xx/rest.debug,
  /// DIR/<binary dir>/name for debuglinks).
  std::vector<std::string> debugDirs;
  /// Local symbol stores in the symsrv layout (DIR/name.pdb/GUIDAGE/name.pdb);
  /// _NT_SYMBOL_PATH's local directories are added when `systemPaths`.
  std::vector<std::string> symbolStores;
  /// Also /usr/lib/debug, the debuginfod client cache and _NT_SYMBOL_PATH.
  bool systemPaths = true;
};

/// A file looked at, and whether it belongs to the binary.
struct DebugCandidate {
  std::string path;
  bool exists = false;
  bool matches = false;
  std::string note; // why it does not match ("GUID differs", "CRC differs", ...)
};

struct DebugLocation {
  enum class Kind { None, Pdb, Dwarf };
  Kind kind = Kind::None;

  // PE: the CodeView (RSDS) record.
  std::string pdbPath;  // as the record names it
  std::string guid;     // "{5A085BE7-8395-EC6F-4C4C-44205044422E}"
  uint32_t age = 0;

  // ELF and Mach-O.
  bool inBinary = false;    // .debug_info / __debug_info in the file itself
  std::string buildId;      // hex (.note.gnu.build-id)
  std::string debugLink;    // .gnu_debuglink file name
  uint32_t debugLinkCrc = 0;
  std::string uuid;         // Mach-O LC_UUID, "8-4-4-4-12" upper case

  /// Every file looked at, in order.
  std::vector<DebugCandidate> candidates;
  /// The first matching file (the binary itself when the DWARF is in it).
  std::optional<std::string> found;

  /// What a cache is keyed by: "pdb:GUIDAGE", "build-id:HEX", "uuid:UUID",
  /// or "file:PATH" when there is no identity.
  std::string identity() const;
  /// "pdb", "dwarf" or "none".
  const char *kindName() const;
  /// The candidate for `path`, if it was looked at.
  const DebugCandidate *candidate(llvm::StringRef path) const;
};

/// Where the binary's debug info is. Never fails: what was not found is
/// described by the result (no record, no candidates, candidates that do
/// not match).
DebugLocation locateDebugInfo(llvm::StringRef binaryPath, const LocateOptions &opts = {});

/// Checks one file against what the binary says (PDB GUID and age, build
/// id, debuglink CRC, Mach-O UUID).
DebugCandidate checkDebugFile(const DebugLocation &loc, llvm::StringRef binaryPath,
                              llvm::StringRef path);

/// The symsrv directory key of a PDB: GUID without braces and dashes,
/// then the age in hex ("5A085BE78395EC6F4C4C44205044422E1").
std::string pdbStoreKey(const DebugLocation &loc);

} // namespace kraftwerk::service

#endif
