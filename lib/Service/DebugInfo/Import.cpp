//===- Import.cpp - Debug info into a DebugImport --------------------------===//
//
// docs/debuginfo-design.md: the PDB or DWARF reader by kind, and what both
// share.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Service/DebugInfo.h"
#include "TypeSink.h"
#include "kraftwerk/Service/CDecl.h"
#include "kraftwerk/Service/TypeLibrary.h"

#include "kraftwerk/Support/BinaryImage.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;
using namespace kraftwerk;
using namespace kraftwerk::service;
namespace json = llvm::json;

unsigned DebugImport::functions() const {
  return unsigned(count_if(symbols, [](const Symbol &s) { return s.isFunction; }));
}

unsigned DebugImport::globals() const {
  return unsigned(symbols.size()) - functions();
}

std::string DebugImport::toJson() const {
  json::Array syms;
  for (const Symbol &sy : symbols)
    syms.push_back(json::Array{int64_t(sy.addr), int64_t(sy.size), sy.name, sy.isFunction});
  json::Array warns;
  for (const std::string &w : warnings)
    warns.push_back(w);
  json::Array fileNames;
  for (const std::string &f : files)
    fileNames.push_back(f);
  // Lines as one flat array: address delta, file, line per row.
  json::Array rows;
  uint64_t prev = 0;
  for (const Line &l : lines) {
    rows.push_back(int64_t(l.addr - prev));
    rows.push_back(int64_t(l.file));
    rows.push_back(int64_t(l.line));
    prev = l.addr;
  }
  json::Array ins;
  for (const auto &[p, st] : inputs)
    ins.push_back(json::Array{p, st});
  json::Array vars;
  for (const VarLoc &v : varLocs)
    vars.push_back(json::Array{int64_t(v.lo), int64_t(v.hi - v.lo), v.name, v.where});
  json::Object o{{"inputs", std::move(ins)}, {"vars", std::move(vars)}, {"source", source},   {"identity", identity}, {"kind", kind},
                 {"path", path},       {"entries", entries},   {"symbols", std::move(syms)},
                 {"warnings", std::move(warns)}, {"files", std::move(fileNames)},
                 {"lines", std::move(rows)}};
  std::string out;
  raw_string_ostream os(out);
  os << json::Value(std::move(o));
  return out;
}

std::optional<DebugImport> DebugImport::fromJson(StringRef text) {
  auto v = json::parse(text);
  if (!v) {
    consumeError(v.takeError());
    return std::nullopt;
  }
  const json::Object *o = v->getAsObject();
  if (!o)
    return std::nullopt;
  DebugImport imp;
  auto str = [&](const char *k) { return o->getString(k).value_or("").str(); };
  imp.source = str("source");
  imp.identity = str("identity");
  imp.kind = str("kind");
  imp.path = str("path");
  imp.entries = str("entries");
  if (const json::Array *a = o->getArray("symbols"))
    for (const json::Value &e : *a) {
      const json::Array *t = e.getAsArray();
      if (!t || t->size() != 4)
        return std::nullopt;
      Symbol sy;
      sy.addr = uint64_t((*t)[0].getAsInteger().value_or(0));
      sy.size = uint64_t((*t)[1].getAsInteger().value_or(0));
      sy.name = (*t)[2].getAsString().value_or("").str();
      sy.isFunction = (*t)[3].getAsBoolean().value_or(false);
      imp.symbols.push_back(std::move(sy));
    }
  if (const json::Array *a = o->getArray("warnings"))
    for (const json::Value &w : *a)
      imp.warnings.push_back(w.getAsString().value_or("").str());
  if (const json::Array *a = o->getArray("inputs"))
    for (const json::Value &e : *a)
      if (const json::Array *t = e.getAsArray(); t && t->size() == 2)
        imp.inputs.push_back({(*t)[0].getAsString().value_or("").str(),
                              (*t)[1].getAsString().value_or("").str()});
  if (const json::Array *a = o->getArray("vars"))
    for (const json::Value &e : *a)
      if (const json::Array *t = e.getAsArray(); t && t->size() == 4) {
        VarLoc v;
        v.lo = uint64_t((*t)[0].getAsInteger().value_or(0));
        v.hi = v.lo + uint64_t((*t)[1].getAsInteger().value_or(0));
        v.name = (*t)[2].getAsString().value_or("").str();
        v.where = (*t)[3].getAsString().value_or("").str();
        imp.varLocs.push_back(std::move(v));
      }
  if (const json::Array *a = o->getArray("files"))
    for (const json::Value &f : *a)
      imp.files.push_back(f.getAsString().value_or("").str());
  if (const json::Array *a = o->getArray("lines")) {
    if (a->size() % 3)
      return std::nullopt;
    uint64_t addr = 0;
    for (size_t i = 0; i < a->size(); i += 3) {
      addr += uint64_t((*a)[i].getAsInteger().value_or(0));
      imp.lines.push_back({addr, uint32_t((*a)[i + 1].getAsInteger().value_or(0)),
                           uint32_t((*a)[i + 2].getAsInteger().value_or(0))});
    }
  }
  return imp;
}

std::string service::fileStamp(StringRef path) {
  sys::fs::file_status stat;
  if (sys::fs::status(path, stat) || !sys::fs::exists(stat))
    return std::string();
  return std::to_string(stat.getSize()) + ":" +
         std::to_string(stat.getLastModificationTime().time_since_epoch().count());
}

std::optional<DebugImport::Line> DebugImport::lineAt(uint64_t addr) const {
  auto it = std::upper_bound(lines.begin(), lines.end(), addr,
                             [](uint64_t a, const Line &l) { return a < l.addr; });
  if (it == lines.begin())
    return std::nullopt;
  --it;
  if (!it->line || it->file >= files.size())
    return std::nullopt;
  return *it;
}

void dbg::finishVarLocs(DebugImport &imp) {
  using V = DebugImport::VarLoc;
  std::stable_sort(imp.varLocs.begin(), imp.varLocs.end(), [](const V &a, const V &b) {
    return std::tie(a.name, a.where, a.lo) < std::tie(b.name, b.where, b.lo);
  });
  std::vector<V> out;
  for (V &v : imp.varLocs) {
    if (v.hi <= v.lo || v.name.empty())
      continue;
    if (!out.empty() && out.back().name == v.name && out.back().where == v.where &&
        v.lo <= out.back().hi) {
      out.back().hi = std::max(out.back().hi, v.hi);
      continue;
    }
    out.push_back(std::move(v));
  }
  std::stable_sort(out.begin(), out.end(), [](const V &a, const V &b) {
    return std::tie(a.lo, a.name) < std::tie(b.lo, b.name);
  });
  imp.varLocs = std::move(out);
}

using Line = DebugImport::Line;
void dbg::finishLines(DebugImport &imp) {
  std::stable_sort(imp.lines.begin(), imp.lines.end(),
                   [](const Line &a, const Line &b) { return a.addr < b.addr; });
  std::vector<DebugImport::Line> out;
  for (const DebugImport::Line &l : imp.lines) {
    if (!out.empty() && out.back().addr == l.addr) {
      // A sequence's end marker yields to code starting at that address.
      if (l.line || !out.back().line)
        out.back() = l;
      continue;
    }
    if (!out.empty() && out.back().file == l.file && out.back().line == l.line)
      continue;
    out.push_back(l);
  }
  imp.lines = std::move(out);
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
                                                    const BinaryImage &image, std::string &error,
                                                    StringRef binaryPath, DebugProgress *progress) {
  std::optional<DebugImport> imp;
  const TypeLibrary *platform = TypeLibrary::get(platformLibraryName(image));
  if (loc.kind == DebugLocation::Kind::Pdb)
    imp = dbg::importPdb(path, image, platform, error, progress);
  else if (loc.kind == DebugLocation::Kind::Dwarf)
    imp = dbg::importDwarf(path, image, platform, error, binaryPath, progress);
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
  dbg::finishLines(*imp);
  dbg::finishVarLocs(*imp);
  return imp;
}

//===----------------------------------------------------------------------===//
// TypeSink
//===----------------------------------------------------------------------===//

bool dbg::goodName(StringRef name) {
  return !name.empty() && name.find_first_of("\"\\\n") == StringRef::npos;
}

bool dbg::TypeSink::claimedOrPlatform(StringRef name) const {
  if (claimed.count(name.str()))
    return true;
  if (!plat)
    return false;
  const json::Value *d = plat->definition(name);
  const json::Object *o = d ? d->getAsObject() : nullptr;
  return o && !o->get("opaque");
}

bool dbg::TypeSink::wants(StringRef name) {
  if (!goodName(name)) {
    ++badNames;
    return false;
  }
  return !claimedOrPlatform(name);
}

void dbg::TypeSink::defineType(StringRef name, json::Value def) {
  claimed.insert(name.str());
  lines[{"type", name.str()}] = libraryLine("type", name, json::Object{{"def", std::move(def)}});
}

void dbg::TypeSink::addApplied(StringRef key, json::Object rest) {
  lines[{"applied", key.str()}] = libraryLine("applied", key, rest);
}

unsigned dbg::TypeSink::pointerSize() const { return plat ? plat->pointerSize() : 8; }

std::string dbg::TypeSink::builtin(Class cls, bool isSigned, uint64_t size, StringRef preferred) {
  auto matches = [&](StringRef name) {
    if (!plat)
      return false;
    const json::Value *d = plat->definition(name);
    const json::Object *o = d ? d->getAsObject() : nullptr;
    const json::Object *b = o ? o->getObject("builtin") : nullptr;
    if (!b)
      return false;
    StringRef c = b->getString("class").value_or("");
    bool wantInt = cls == Class::Int || cls == Class::Char || cls == Class::Bool;
    if (uint64_t(b->getInteger("size").value_or(-1)) != size)
      return false;
    if (cls == Class::Void)
      return c == "void";
    if (cls == Class::FP)
      return c == "fp";
    return wantInt && c == "int" &&
           (cls == Class::Char || cls == Class::Bool || b->getBoolean("signed").value_or(false) == isSigned);
  };
  if (!preferred.empty() && matches(preferred))
    return preferred.str();
  std::string name;
  switch (cls) {
  case Class::Void: name = "void"; break;
  case Class::Bool: name = "_Bool"; break;
  case Class::Char: name = "char"; break;
  case Class::FP:
    name = size == 4 ? "float" : size == 8 ? "double" : size == 2 ? "_Float16" : "long double";
    if (size > 8 && !matches(name))
      name = "__float128";
    break;
  case Class::Int: {
    static const char *s[] = {"signed char", "short", "int", "long long", "__int128"};
    static const char *u[] = {"unsigned char", "unsigned short", "unsigned int",
                              "unsigned long long", "unsigned __int128"};
    unsigned i = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : size == 8 ? 3 : 4;
    name = isSigned ? s[i] : u[i];
    break;
  }
  }
  if (!matches(name) && !claimed.count(name)) {
    json::Object b{{"class", cls == Class::FP ? "fp" : cls == Class::Void ? "void" : "int"},
                   {"size", int64_t(size)}};
    if (cls != Class::FP && cls != Class::Void)
      b["signed"] = cls == Class::Bool ? false : isSigned;
    if (!plat || !plat->definition(name))
      defineType(name, json::Object{{"builtin", std::move(b)}});
  }
  return name;
}

std::string dbg::TypeSink::finish() {
  if (badNames)
    warn(std::to_string(badNames) + " type names the type library cannot hold skipped");
  std::string out;
  for (const auto &[k, line] : lines)
    out += line + "\n";
  return out;
}
