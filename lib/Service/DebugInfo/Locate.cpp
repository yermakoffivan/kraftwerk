//===- Locate.cpp - Where a binary's debug info is -------------------------===//
//
// docs/debuginfo-design.md, "Locating". PE: the PDB the CodeView (RSDS)
// record names, matched by GUID and age. ELF: DWARF in the file, or a debug
// file found by build id or .gnu_debuglink (CRC32 checked). Mach-O: DWARF in
// the file or a dSYM beside it with the same LC_UUID. Local files only.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Service/DebugInfo.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/Magic.h"
#include "llvm/DebugInfo/PDB/Native/DbiStream.h"
#include "llvm/DebugInfo/PDB/Native/InfoStream.h"
#include "llvm/DebugInfo/PDB/Native/NativeSession.h"
#include "llvm/DebugInfo/PDB/Native/PDBFile.h"
#include "llvm/Object/COFF.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Object/MachO.h"
#include "llvm/Object/MachOUniversal.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/CRC.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"

#include <set>

using namespace llvm;
using namespace kraftwerk;
using namespace kraftwerk::service;

namespace {

std::unique_ptr<MemoryBuffer> readFile(StringRef path) {
  auto buf = MemoryBuffer::getFile(path, /*IsText=*/false, /*RequiresNullTerminator=*/false);
  if (!buf)
    return nullptr;
  return std::move(*buf);
}

/// "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" as Windows prints a GUID (the
/// first three groups little endian).
std::string guidText(const uint8_t g[16]) {
  auto h = [](uint64_t v, unsigned digits) {
    std::string t = utohexstr(v, /*LowerCase=*/false);
    return std::string(digits > t.size() ? digits - t.size() : 0, '0') + t;
  };
  std::string out = "{" + h(support::endian::read32le(g), 8) + "-" +
                    h(support::endian::read16le(g + 4), 4) + "-" +
                    h(support::endian::read16le(g + 6), 4) + "-";
  for (unsigned i = 8; i < 16; ++i)
    out += (i == 10 ? "-" : "") + h(g[i], 2);
  return out + "}";
}

bool isDebugInfoSection(StringRef name) {
  return name == ".debug_info" || name == ".zdebug_info" || name == "__debug_info";
}

bool hasDwarf(const object::ObjectFile &obj) {
  for (const object::SectionRef &sec : obj.sections())
    if (auto n = sec.getName(); n && isDebugInfoSection(*n))
      return true;
  return false;
}

/// The GNU build id of an ELF file (hex), empty if none.
std::string buildIdOf(const object::ObjectFile &obj) {
  if (!isa<object::ELFObjectFileBase>(&obj))
    return "";
  for (const object::SectionRef &sec : obj.sections()) {
    auto name = sec.getName();
    if (!name || !name->starts_with(".note"))
      continue;
    auto data = sec.getContents();
    if (!data)
      continue;
    // Notes: namesz, descsz, type, name (padded to 4), desc (padded to 4).
    StringRef d = *data;
    while (d.size() >= 12) {
      uint32_t namesz = support::endian::read32le(d.data());
      uint32_t descsz = support::endian::read32le(d.data() + 4);
      uint32_t type = support::endian::read32le(d.data() + 8);
      size_t nameEnd = 12 + alignTo(namesz, 4);
      size_t descEnd = nameEnd + alignTo(descsz, 4);
      if (nameEnd > d.size() || nameEnd + descsz > d.size())
        break;
      if (type == 3 /*NT_GNU_BUILD_ID*/ && namesz == 4 && d.substr(12, 3) == "GNU" && descsz)
        return toHex(d.substr(nameEnd, descsz), /*LowerCase=*/true);
      d = d.drop_front(std::min(descEnd, d.size()));
    }
  }
  return "";
}

std::string uuidText(ArrayRef<uint8_t> u) {
  if (u.size() != 16)
    return "";
  std::string h = toHex(u);
  return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) +
         "-" + h.substr(20);
}

/// UUIDs of a Mach-O file, one per slice of a universal file.
std::vector<std::string> machoUuids(MemoryBufferRef ref) {
  std::vector<std::string> out;
  if (identify_magic(ref.getBuffer()) == file_magic::macho_universal_binary) {
    auto fat = object::MachOUniversalBinary::create(ref);
    if (!fat) {
      consumeError(fat.takeError());
      return out;
    }
    for (const auto &o : (*fat)->objects()) {
      auto mo = o.getAsObjectFile();
      if (!mo) {
        consumeError(mo.takeError());
        continue;
      }
      if (std::string u = uuidText((*mo)->getUuid()); !u.empty())
        out.push_back(u);
    }
    return out;
  }
  auto obj = object::ObjectFile::createObjectFile(ref);
  if (!obj) {
    consumeError(obj.takeError());
    return out;
  }
  if (auto *mo = dyn_cast<object::MachOObjectFile>(obj->get()))
    if (std::string u = uuidText(mo->getUuid()); !u.empty())
      out.push_back(u);
  return out;
}

/// True if any slice of a (possibly universal) Mach-O file has DWARF.
bool machoHasDwarf(MemoryBufferRef ref) {
  if (identify_magic(ref.getBuffer()) == file_magic::macho_universal_binary) {
    auto fat = object::MachOUniversalBinary::create(ref);
    if (!fat) {
      consumeError(fat.takeError());
      return false;
    }
    for (const auto &o : (*fat)->objects()) {
      auto mo = o.getAsObjectFile();
      if (!mo) {
        consumeError(mo.takeError());
        continue;
      }
      if (hasDwarf(**mo))
        return true;
    }
    return false;
  }
  auto obj = object::ObjectFile::createObjectFile(ref);
  if (!obj) {
    consumeError(obj.takeError());
    return false;
  }
  return hasDwarf(**obj);
}

/// The last component of a path written with either separator (PDB paths
/// in a CodeView record are usually Windows paths).
StringRef baseName(StringRef p) {
  size_t at = p.find_last_of("/\\");
  return at == StringRef::npos ? p : p.drop_front(at + 1);
}

void checkPdb(const DebugLocation &loc, DebugCandidate &c) {
  std::unique_ptr<pdb::IPDBSession> session;
  if (Error e = pdb::NativeSession::createFromPdbPath(c.path, session)) {
    c.note = "not a PDB (" + toString(std::move(e)) + ")";
    return;
  }
  pdb::PDBFile &file = static_cast<pdb::NativeSession &>(*session).getPDBFile();
  auto info = file.getPDBInfoStream();
  if (!info) {
    c.note = "no PDB info stream (" + toString(info.takeError()) + ")";
    return;
  }
  codeview::GUID g = info->getGuid();
  std::string guid = guidText(g.Guid);
  // The record's age is the DBI stream's (the info stream's can be ahead).
  uint32_t age = info->getAge();
  if (file.hasPDBDbiStream()) {
    if (auto dbi = file.getPDBDbiStream())
      age = dbi->getAge();
    else
      consumeError(dbi.takeError());
  }
  if (guid != loc.guid) {
    c.note = "GUID differs: the PDB is " + guid + " age " + std::to_string(age) +
             " (built from another build)";
    return;
  }
  if (age != loc.age) {
    c.note = "age differs: the PDB has age " + std::to_string(age) + ", the binary " +
             std::to_string(loc.age);
    return;
  }
  c.matches = true;
}

void checkDwarfFile(const DebugLocation &loc, StringRef binaryPath, DebugCandidate &c) {
  auto buf = readFile(c.path);
  if (!buf) {
    c.note = "cannot read it";
    return;
  }
  if (!loc.uuid.empty()) {
    std::vector<std::string> uuids = machoUuids(buf->getMemBufferRef());
    if (uuids.empty()) {
      c.note = "not a Mach-O file with a UUID";
      return;
    }
    bool any = false;
    for (const std::string &u : uuids)
      any |= u == loc.uuid;
    if (!any) {
      c.note = "UUID differs: " + uuids.front();
      return;
    }
    if (!machoHasDwarf(buf->getMemBufferRef())) {
      c.note = "no DWARF in it";
      return;
    }
    c.matches = true;
    return;
  }
  auto obj = object::ObjectFile::createObjectFile(buf->getMemBufferRef());
  if (!obj) {
    c.note = "not an object file (" + toString(obj.takeError()) + ")";
    return;
  }
  std::string id = buildIdOf(**obj);
  if (!loc.buildId.empty() && !id.empty()) {
    if (id != loc.buildId) {
      c.note = "build id differs: " + id;
      return;
    }
  } else if (!loc.debugLink.empty()) {
    uint32_t crc = crc32(arrayRefFromStringRef(buf->getBuffer()));
    if (crc != loc.debugLinkCrc) {
      c.note = formatv("CRC differs: {0:x8}, the debuglink says {1:x8}", crc, loc.debugLinkCrc);
      return;
    }
  } else {
    c.note = "the binary has no build id or debuglink to check it against";
    return;
  }
  if (!hasDwarf(**obj)) {
    c.note = "no DWARF in it";
    return;
  }
  (void)binaryPath;
  c.matches = true;
}

/// _NT_SYMBOL_PATH's local directories: "srv*C:\sym*https://..." gives
/// C:\sym, "cache*DIR" DIR, a plain entry itself. Server URLs are ignored.
std::vector<std::string> ntSymbolPathDirs() {
  std::vector<std::string> out;
  std::optional<std::string> v = sys::Process::GetEnv("_NT_SYMBOL_PATH");
  if (!v)
    return out;
  SmallVector<StringRef, 4> entries;
  StringRef(*v).split(entries, ';', -1, false);
  for (StringRef e : entries) {
    SmallVector<StringRef, 4> parts;
    e.split(parts, '*', -1, true);
    for (StringRef p : parts) {
      p = p.trim();
      if (p.empty() || p.equals_insensitive("srv") || p.equals_insensitive("symsrv") ||
          p.equals_insensitive("cache") || p.contains("://") || p.ends_with_insensitive(".dll"))
        continue;
      out.push_back(p.str());
    }
  }
  return out;
}

std::string debuginfodCacheDir() {
  if (auto p = sys::Process::GetEnv("DEBUGINFOD_CACHE_PATH"))
    return *p;
  SmallString<256> dir;
  if (auto x = sys::Process::GetEnv("XDG_CACHE_HOME"))
    dir = *x;
  else if (auto h = sys::Process::GetEnv("HOME"))
    sys::path::append(dir, *h, ".cache");
  else
    return "";
  sys::path::append(dir, "debuginfod_client");
  return dir.str().str();
}

struct Search {
  DebugLocation &loc;
  StringRef binaryPath;
  std::set<std::string> seen;

  // Adds a candidate (once) and checks it if it exists; true if it matches.
  bool add(StringRef path) {
    SmallString<256> p(path);
    sys::path::remove_dots(p, /*remove_dot_dot=*/true);
    if (!seen.insert(p.str().str()).second)
      return false;
    DebugCandidate c = checkDebugFile(loc, binaryPath, p);
    bool ok = c.matches;
    loc.candidates.push_back(std::move(c));
    if (ok && !loc.found)
      loc.found = loc.candidates.back().path;
    return ok;
  }
};

std::string pathJoin(StringRef a, StringRef b, StringRef c = "", StringRef d = "") {
  SmallString<256> p(a);
  sys::path::append(p, b, c, d);
  return p.str().str();
}

} // namespace

std::string DebugLocation::identity() const {
  if (kind == Kind::Pdb && !guid.empty())
    return "pdb:" + pdbStoreKey(*this);
  if (!buildId.empty())
    return "build-id:" + buildId;
  if (!uuid.empty())
    return "uuid:" + uuid;
  return found ? "file:" + *found : "";
}

const char *DebugLocation::kindName() const {
  switch (kind) {
  case Kind::Pdb: return "pdb";
  case Kind::Dwarf: return "dwarf";
  case Kind::None: break;
  }
  return "none";
}

const DebugCandidate *DebugLocation::candidate(StringRef path) const {
  for (const DebugCandidate &c : candidates)
    if (c.path == path)
      return &c;
  return nullptr;
}

std::vector<DebugDownload> service::debugDownloads(const DebugLocation &loc,
                                                   const std::vector<std::string> &symbolServers,
                                                   const std::vector<std::string> &debuginfodServers,
                                                   StringRef dir) {
  std::vector<DebugDownload> out;
  auto url = [](StringRef server, const std::string &rest) {
    return server.rtrim('/').str() + "/" + rest;
  };
  if (loc.kind == DebugLocation::Kind::Pdb && !loc.guid.empty()) {
    std::string base = baseName(loc.pdbPath).str();
    if (base.empty())
      return out;
    std::string key = pdbStoreKey(loc);
    for (const std::string &s : symbolServers)
      out.push_back({url(s, base + "/" + key + "/" + base), pathJoin(dir, base, key, base)});
  } else if (loc.kind == DebugLocation::Kind::Dwarf && loc.buildId.size() > 2) {
    for (const std::string &s : debuginfodServers)
      out.push_back({url(s, "buildid/" + loc.buildId + "/debuginfo"),
                     pathJoin(dir, ".build-id", loc.buildId.substr(0, 2),
                              loc.buildId.substr(2) + ".debug")});
  }
  return out;
}

std::string service::pdbStoreKey(const DebugLocation &loc) {
  std::string k;
  for (char ch : loc.guid)
    if (isHexDigit(ch))
      k += char(toupper(ch));
  return k + utohexstr(loc.age, /*LowerCase=*/false);
}

DebugCandidate service::checkDebugFile(const DebugLocation &loc, StringRef binaryPath,
                                       StringRef path) {
  DebugCandidate c;
  c.path = path.str();
  c.exists = sys::fs::exists(path) && !sys::fs::is_directory(path);
  if (!c.exists) {
    c.note = "not found";
    return c;
  }
  if (loc.kind == DebugLocation::Kind::Pdb)
    checkPdb(loc, c);
  else if (sys::fs::equivalent(path, binaryPath))
    c.matches = loc.inBinary, c.note = loc.inBinary ? "" : "no DWARF in the binary";
  else
    checkDwarfFile(loc, binaryPath, c);
  return c;
}

DebugLocation service::locateDebugInfo(StringRef binaryPath, const LocateOptions &opts) {
  DebugLocation loc;
  auto buf = readFile(binaryPath);
  if (!buf)
    return loc;
  SmallString<256> abs(binaryPath);
  sys::fs::make_absolute(abs);
  StringRef dir = sys::path::parent_path(abs);
  Search s{loc, binaryPath, {}};

  // Mach-O, universal files included: UUID and a dSYM.
  file_magic magic = identify_magic(buf->getBuffer());
  bool macho = magic == file_magic::macho_universal_binary;
  if (!macho) {
    auto o = object::ObjectFile::createObjectFile(buf->getMemBufferRef());
    if (o)
      macho = isa<object::MachOObjectFile>(o->get());
    else
      consumeError(o.takeError());
  }
  if (macho) {
    std::vector<std::string> uuids = machoUuids(buf->getMemBufferRef());
    loc.uuid = uuids.empty() ? "" : uuids.front();
    loc.inBinary = machoHasDwarf(buf->getMemBufferRef());
    loc.kind = DebugLocation::Kind::Dwarf;
    if (!opts.explicitFile.empty()) {
      s.add(opts.explicitFile);
      return loc;
    }
    if (loc.inBinary) {
      s.add(abs);
      return loc;
    }
    StringRef name = sys::path::filename(abs);
    s.add(pathJoin(dir, (name + ".dSYM").str(), "Contents/Resources/DWARF", name));
    if (!s.loc.found)
      s.loc.kind = loc.uuid.empty() ? DebugLocation::Kind::None : DebugLocation::Kind::Dwarf;
    return loc;
  }

  auto objOr = object::ObjectFile::createObjectFile(buf->getMemBufferRef());
  if (!objOr) {
    consumeError(objOr.takeError());
    return loc;
  }
  const object::ObjectFile &obj = **objOr;

  // PE: the CodeView record.
  if (auto *coff = dyn_cast<object::COFFObjectFile>(&obj)) {
    const codeview::DebugInfo *info = nullptr;
    StringRef pdbName;
    if (Error e = coff->getDebugPDBInfo(info, pdbName))
      consumeError(std::move(e));
    if (info && info->Signature.CVSignature == OMF::Signature::PDB70) {
      loc.kind = DebugLocation::Kind::Pdb;
      loc.pdbPath = pdbName.str();
      loc.guid = guidText(info->PDB70.Signature);
      loc.age = info->PDB70.Age;
      if (!opts.explicitFile.empty()) {
        s.add(opts.explicitFile);
        return loc;
      }
      StringRef base = baseName(pdbName);
      // 1. The path in the record (an absolute path of this system, or
      //    relative to the binary; a Windows drive path cannot exist here).
      if (!pdbName.empty() && pdbName.find('\\') == StringRef::npos &&
          !(pdbName.size() > 1 && pdbName[1] == ':'))
        s.add(sys::path::is_absolute(pdbName) ? pdbName.str() : pathJoin(dir, pdbName));
      // 2. Its file name beside the binary; 3. the binary's stem + .pdb.
      if (!base.empty())
        s.add(pathJoin(dir, base));
      s.add(pathJoin(dir, (sys::path::stem(abs) + ".pdb").str()));
      // 4. Local symbol stores (symsrv layout).
      std::vector<std::string> stores = opts.symbolStores;
      if (opts.systemPaths)
        for (std::string &d : ntSymbolPathDirs())
          stores.push_back(std::move(d));
      if (!base.empty())
        for (const std::string &st : stores)
          s.add(pathJoin(st, base, pdbStoreKey(loc), base));
      return loc;
    }
  }

  // ELF (and PE built by MinGW): DWARF in the file or a separate file.
  loc.inBinary = hasDwarf(obj);
  loc.buildId = buildIdOf(obj);
  for (const object::SectionRef &sec : obj.sections()) {
    auto name = sec.getName();
    if (!name || *name != ".gnu_debuglink")
      continue;
    auto data = sec.getContents();
    if (!data)
      continue;
    size_t end = data->find('\0');
    if (end == StringRef::npos || end == 0)
      continue;
    size_t crcAt = alignTo(end + 1, 4);
    if (crcAt + 4 > data->size())
      continue;
    loc.debugLink = data->substr(0, end).str();
    loc.debugLinkCrc = support::endian::read32le(data->data() + crcAt);
  }
  if (!loc.inBinary && loc.buildId.empty() && loc.debugLink.empty() && opts.explicitFile.empty())
    return loc; // nothing says there is debug info
  loc.kind = DebugLocation::Kind::Dwarf;
  if (!opts.explicitFile.empty()) {
    s.add(opts.explicitFile);
    return loc;
  }
  if (loc.inBinary) {
    s.add(abs);
    return loc;
  }
  std::vector<std::string> dirs = opts.debugDirs;
  if (opts.systemPaths)
    dirs.push_back("/usr/lib/debug");
  if (loc.buildId.size() > 2) {
    std::string rest = loc.buildId.substr(2) + ".debug";
    for (const std::string &d : dirs)
      if (s.add(pathJoin(d, ".build-id", loc.buildId.substr(0, 2), rest)))
        return loc;
    if (opts.systemPaths)
      if (std::string cache = debuginfodCacheDir(); !cache.empty())
        if (s.add(pathJoin(cache, loc.buildId, "debuginfo")))
          return loc;
  }
  if (!loc.debugLink.empty()) {
    if (sys::path::filename(abs) != loc.debugLink && s.add(pathJoin(dir, loc.debugLink)))
      return loc;
    if (s.add(pathJoin(dir, ".debug", loc.debugLink)))
      return loc;
    for (const std::string &d : dirs)
      if (s.add(pathJoin(d, dir.drop_front(sys::path::root_path(dir).size()), loc.debugLink)))
        return loc;
  }
  return loc;
}
