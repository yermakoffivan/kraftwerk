//===- SessionTypes.cpp - The project's user types -------------------------===//
//
// Session's user types (Session.h, docs/types-design.md Phase 7): the C
// declarations and the applied types are kept as source text in the project
// database and compiled into a TypeLibrary overlay of the platform library
// whenever they change. Applied types become "applied" entries:
//
//   {"kind":"applied","name":"func:401000","func":{name, params, ret, variadic}}
//   {"kind":"applied","name":"global:402010","type":T,"var":"g_config"}
//   {"kind":"applied","name":"local:401000:-58","type":T,"var":"buf"}
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Service/Session.h"
#include "kraftwerk/Service/CDecl.h"
#include "kraftwerk/Service/TypeLibrary.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

#include <atomic>

using namespace kraftwerk;
using namespace kraftwerk::service;
namespace json = llvm::json;

namespace {

std::string jsonText(json::Value v) {
  std::string s;
  llvm::raw_string_ostream os(s);
  os << v;
  return os.str();
}

// The applied types as stored: key -> {"decl", "var"}.
std::map<std::string, Session::AppliedType> parseApplied(const std::string &text) {
  std::map<std::string, Session::AppliedType> out;
  auto v = json::parse(text);
  if (!v) {
    llvm::consumeError(v.takeError());
    return out;
  }
  if (const json::Object *o = v->getAsObject())
    for (const auto &[k, e] : *o)
      if (const json::Object *eo = e.getAsObject())
        out[k.str()] = {eo->getString("decl").value_or("").str(),
                        eo->getString("var").value_or("").str()};
  return out;
}

std::string storeApplied(const std::map<std::string, Session::AppliedType> &m) {
  json::Object o;
  for (const auto &[k, a] : m) {
    json::Object e{{"decl", a.decl}};
    if (!a.var.empty())
      e["var"] = a.var;
    o[k] = std::move(e);
  }
  return jsonText(std::move(o));
}

// The library line of one applied type, parsed against `lib`; `extra` gets
// lines for builtins the library lacks.
std::optional<std::string> appliedLine(const std::string &key, const Session::AppliedType &a,
                                       const TypeLibrary &lib, std::string &extra,
                                       std::string &error, std::string *funcName = nullptr) {
  if (llvm::StringRef(key).starts_with("func:")) {
    auto f = parseCFunction(a.decl, lib, error, &extra);
    if (!f)
      return std::nullopt;
    if (funcName)
      *funcName = f->getString("name").value_or("").str();
    return libraryLine("applied", key, json::Object{{"func", std::move(*f)}});
  }
  if (llvm::StringRef(key).starts_with("global:") || llvm::StringRef(key).starts_with("local:")) {
    auto t = parseCTypeName(a.decl, lib, error, &extra);
    if (!t)
      return std::nullopt;
    if (lib.layout(*t).size == 0) {
      error = "'" + a.decl + "' has no size";
      return std::nullopt;
    }
    json::Object o{{"type", std::move(*t)}};
    if (!a.var.empty())
      o["var"] = a.var;
    return libraryLine("applied", key, o);
  }
  error = "unknown key '" + key + "' (func:ADDR, global:ADDR or local:FUNC:OFFSET)";
  return std::nullopt;
}

// The platform library of an image, whatever it is routed to. A platform
// without an embedded library (linux-arm64, macOS) gets one of the C
// builtins only, "PLATFORM-builtins", as the base of the debug and user
// overlays (the image itself keeps no library until they exist).
const TypeLibrary *platformLibrary(const BinaryImage &img) {
  std::string name = platformLibraryName(img);
  if (const TypeLibrary *lib = TypeLibrary::get(name))
    return lib;
  std::string bname = name + "-builtins";
  if (const TypeLibrary *lib = TypeLibrary::get(bname))
    return lib;
  bool p32 = img.arch() == BinaryImage::Arch::X86_32 || img.arch() == BinaryImage::Arch::ARM;
  bool longIs8 = !p32 && !img.isPE();
  auto [plat, arch] = llvm::StringRef(name).split('-');
  std::string text = "{\"kind\":\"header\",\"arch\":\"" + arch.str() +
                     "\",\"format\":2,\"platform\":\"" + plat.str() + "\",\"pointer\":" +
                     (p32 ? "4" : "8") + ",\"sources\":[\"C builtins\"]}\n";
  auto builtin = [&](const char *n, const char *cls, int sign, unsigned size) {
    text += std::string("{\"kind\":\"type\",\"name\":\"") + n + "\",\"def\":{\"builtin\":{\"class\":\"" +
            cls + "\"" + (sign < 0 ? "" : sign ? ",\"signed\":true" : ",\"signed\":false") +
            ",\"size\":" + std::to_string(size) + "}}}\n";
  };
  // Sorted by name, as the loader expects.
  builtin("_Bool", "int", 0, 1);
  builtin("char", "int", img.arch() == BinaryImage::Arch::AArch64 || img.arch() == BinaryImage::Arch::ARM ? 0 : 1, 1);
  builtin("double", "fp", -1, 8);
  builtin("float", "fp", -1, 4);
  builtin("int", "int", 1, 4);
  builtin("long", "int", 1, longIs8 ? 8 : 4);
  builtin("long long", "int", 1, 8);
  builtin("short", "int", 1, 2);
  builtin("signed char", "int", 1, 1);
  builtin("unsigned char", "int", 0, 1);
  builtin("unsigned int", "int", 0, 4);
  builtin("unsigned long", "int", 0, longIs8 ? 8 : 4);
  builtin("unsigned long long", "int", 0, 8);
  builtin("unsigned short", "int", 0, 2);
  builtin("void", "void", -1, 0);
  return TypeLibrary::add(TypeLibrary::fromText(std::move(text), bname));
}

} // namespace

std::string Session::userTypes() const {
  auto v = json::parse(extra("user_types"));
  if (!v) {
    llvm::consumeError(v.takeError());
    return "";
  }
  return v->getAsString().value_or("").str();
}

std::map<std::string, Session::AppliedType> Session::appliedTypes() const {
  return parseApplied(extra("applied_types"));
}

void Session::rebuildUserTypes() {
  std::string text = userTypes();
  auto applied = appliedTypes();
  auto img = image();
  std::lock_guard<std::mutex> g(typesMu);
  // The chain: platform <- debug info (if loaded) <- user types.
  const TypeLibrary *plat = platformLibrary(*img);
  const TypeLibrary *base = debugLibrary.empty() ? plat : TypeLibrary::get(debugLibrary);
  if (text.empty() && applied.empty()) {
    userLibrary = debugLibrary;
    setTypeLibraryFor(&original, debugLibrary);
    setTypeLibraryFor(img.get(), debugLibrary);
    return;
  }
  if (!base)
    return;
  CDeclResult r = parseCDeclarations(text, *base);
  std::string entries = r.entries;
  auto user = TypeLibrary::overlay(entries, *base, "user");
  for (const auto &[key, a] : applied) {
    std::string extra, error;
    if (auto line = appliedLine(key, a, *user, extra, error))
      entries += extra + *line + "\n";
  }
  static std::atomic<unsigned> serial{0};
  std::string name = base->name() + "+user." + std::to_string(++serial);
  TypeLibrary::add(TypeLibrary::overlay(entries, *base, name));
  userLibrary = name;
  setTypeLibraryFor(&original, name);
  setTypeLibraryFor(img.get(), name);
}

void Session::setDebugLibrary(const std::string &entries) {
  auto img = image();
  {
    std::lock_guard<std::mutex> g(typesMu);
    debugLibrary.clear();
    if (const TypeLibrary *plat = platformLibrary(*img); plat && !entries.empty()) {
      static std::atomic<unsigned> serial{0};
      std::string name = plat->name() + "+debug." + std::to_string(++serial);
      TypeLibrary::add(TypeLibrary::overlay(entries, *plat, name));
      debugLibrary = name;
    }
  }
  rebuildUserTypes();
}

CDeclResult Session::setUserTypes(const std::string &text) {
  auto img = image();
  CDeclResult r;
  const TypeLibrary *base = nullptr;
  {
    std::lock_guard<std::mutex> g(typesMu);
    base = debugLibrary.empty() ? platformLibrary(*img) : TypeLibrary::get(debugLibrary);
  }
  if (base)
    r = parseCDeclarations(text, *base);
  setExtra("user_types", jsonText(text));
  rebuildUserTypes();
  clearLifts();
  clearSummaries();
  return r;
}

// "func:0x401000" -> "func:401000", "local:401000:-0x58" -> "local:401000:-58";
// empty if malformed.
static std::string canonicalKey(llvm::StringRef key) {
  auto hexOf = [](llvm::StringRef s, bool signedOk) -> std::optional<std::string> {
    bool neg = signedOk && s.consume_front("-");
    s.consume_front("0x");
    uint64_t v = 0;
    if (s.empty() || s.getAsInteger(16, v))
      return std::nullopt;
    return (neg ? "-" : "") + llvm::utohexstr(v, true);
  };
  auto [kind, rest] = key.split(':');
  if (kind == "func" || kind == "global") {
    if (auto a = hexOf(rest, false))
      return kind.str() + ":" + *a;
  } else if (kind == "local") {
    auto [f, off] = rest.split(':');
    auto a = hexOf(f, false), o = hexOf(off, true);
    if (a && o)
      return "local:" + *a + ":" + *o;
  }
  return "";
}

std::string Session::applyType(const std::string &rawKey, const std::string &decl,
                               const std::string &var) {
  std::string key = canonicalKey(rawKey);
  if (key.empty())
    return "malformed key '" + rawKey + "' (func:ADDR, global:ADDR or local:FUNC:OFFSET)";
  auto applied = appliedTypes();
  std::string funcName;
  if (decl.empty()) {
    if (!applied.erase(key))
      return "";
  } else {
    // Parsed against the user types now in effect.
    auto img = image();
    const TypeLibrary *lib = TypeLibrary::get(service::typeLibraryName(*img));
    if (!lib)
      return "no type library for this binary";
    std::string extra, error;
    if (!appliedLine(key, {decl, var}, *lib, extra, error, &funcName))
      return error;
    applied[key] = {decl, var};
  }
  setExtra("applied_types", storeApplied(applied));
  rebuildUserTypes();
  clearLifts();
  clearSummaries();
  // A prototype's name renames the function.
  if (!funcName.empty() && !llvm::StringRef(funcName).starts_with("sub_")) {
    uint64_t addr = 0;
    if (!llvm::StringRef(key).drop_front(5).getAsInteger(16, addr) && displayName(addr) != funcName)
      setName(addr, funcName);
  }
  return "";
}
