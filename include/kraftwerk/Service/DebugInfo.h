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

#include "llvm/ADT/StringMap.h"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace kraftwerk {
class BinaryImage;
}

namespace kraftwerk::service {
class TypeLibrary;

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

/// Where the binary's missing debug file can be downloaded from, and where
/// it is stored so that the locator finds it: a PDB from symbol servers
/// (URL/name.pdb/KEY/name.pdb into DIR in the symsrv layout), DWARF by
/// build id from debuginfod servers (URL/buildid/ID/debuginfo into
/// DIR/.build-id/xx/rest.debug). Empty when there is nothing to ask for.
struct DebugDownload {
  std::string url, path;
};
std::vector<DebugDownload> debugDownloads(const DebugLocation &loc,
                                          const std::vector<std::string> &symbolServers,
                                          const std::vector<std::string> &debuginfodServers,
                                          llvm::StringRef dir);

/// What was taken from a debug file, independent of PDB or DWARF (and
/// cacheable). Addresses are the image's.
struct DebugImport {
  std::string source;   // "PDB: /path/x.pdb", "DWARF: /path/x.debug"
  std::string identity; // DebugLocation::identity()
  std::string kind;     // "pdb" or "dwarf"
  std::string path;     // the file read
  /// Type library lines (types, applied entries); phase 3.
  std::string entries;
  struct Symbol {
    uint64_t addr = 0, size = 0;
    std::string name;    // linkage / decorated name when there is one
    bool isFunction = false;
  };
  /// Functions and globals, sorted by address, one per address.
  std::vector<Symbol> symbols;
  std::vector<std::string> warnings;
  /// Source lines (phase 6): source files, and rows sorted by address;
  /// a row holds from its address to the next one. `line` 0 marks code
  /// without a source line (the end of a sequence, compiler-made code).
  std::vector<std::string> files;
  struct Line {
    uint64_t addr = 0;
    uint32_t file = 0, line = 0;
  };
  std::vector<Line> lines;
  /// Variables and parameters held in a register over [lo, hi)
  /// (optimized code): "i" in "edi". Sorted by lo.
  struct VarLoc {
    uint64_t lo = 0, hi = 0;
    std::string name, where;
  };
  std::vector<VarLoc> varLocs;
  /// The source line of `addr`: its file (index into `files`) and line.
  std::optional<Line> lineAt(uint64_t addr) const;
  /// Other files the import read or looked for (.dwo, .dwp) with their
  /// stamp then ("" absent): a cached import is used only while they
  /// are the same.
  std::vector<std::pair<std::string, std::string>> inputs;
  /// Read from the project's cache (Session), not from the file.
  bool cached = false;
  unsigned functions() const;
  unsigned globals() const;
  /// The import as JSON (the project cache, Session) and back.
  std::string toJson() const;
  static std::optional<DebugImport> fromJson(llvm::StringRef text);
};

/// Progress of an import (a server job): the phase ("modules", "types"),
/// its items done of total; `cancel` stops it ("cancelled").
struct DebugProgress {
  std::atomic<unsigned> done{0}, total{0};
  std::atomic<bool> cancel{false};
  mutable std::mutex mu;
  std::string phase;
  void setPhase(std::string p, unsigned n) {
    std::lock_guard<std::mutex> g(mu);
    phase = std::move(p);
    done = 0;
    total = n;
  }
  std::string currentPhase() const {
    std::lock_guard<std::mutex> g(mu);
    return phase;
  }
  bool cancelled() const { return cancel.load(); }
};

/// Reads `path` (a PDB or a file with DWARF) for `image`. Nullopt with
/// `error` set if it cannot be read.
/// `binaryPath`: the binary's file (DWARF: its .eh_frame for stack
/// variables when the debug file has none).
std::optional<DebugImport> importDebugInfo(const DebugLocation &loc, llvm::StringRef path,
                                           const BinaryImage &image, std::string &error,
                                           llvm::StringRef binaryPath = "",
                                           DebugProgress *progress = nullptr);

/// "size:mtime" of a file ("" if it cannot be read).
std::string fileStamp(llvm::StringRef path);

namespace dbg {
std::optional<DebugImport> importPdb(llvm::StringRef path, const BinaryImage &image,
                                     const TypeLibrary *platform, std::string &error,
                                     DebugProgress *progress);
std::optional<DebugImport> importDwarf(llvm::StringRef path, const BinaryImage &image,
                                       const TypeLibrary *platform, std::string &error,
                                       llvm::StringRef binaryPath, DebugProgress *progress);
/// Sorts by address and keeps one symbol per address (functions first,
/// then the first name seen).
void finishSymbols(DebugImport &imp);
/// Sorts the line rows by address; the last row at an address wins, runs
/// of the same file and line become one row.
void finishLines(DebugImport &imp);
/// Sorts the register ranges and joins adjacent ranges of the same
/// variable in the same register.
void finishVarLocs(DebugImport &imp);
/// Interns source file names for `imp.files`.
struct FileTable {
  DebugImport &imp;
  llvm::StringMap<uint32_t> index;
  uint32_t operator()(llvm::StringRef name) {
    auto [it, fresh] = index.try_emplace(name, uint32_t(imp.files.size()));
    if (fresh)
      imp.files.push_back(name.str());
    return it->second;
  }
};
} // namespace dbg

} // namespace kraftwerk::service

#endif
