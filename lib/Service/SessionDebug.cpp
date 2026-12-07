//===- SessionDebug.cpp - The session's debug info -------------------------===//
//
// Session's debug info state (docs/debuginfo-design.md): where it is
// (DebugInfo.h) and what the user decided, kept in the project database as
// extra "debug_info": {"state": "declined" | "loaded", "path": ...}.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Service/Session.h"

#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

using namespace kraftwerk;
using namespace kraftwerk::service;
namespace json = llvm::json;

namespace {
std::mutex optionsMu;
Session::DebugOptions &options() {
  static Session::DebugOptions o;
  return o;
}

struct Stored {
  std::string state, path;
  bool force = false;
};
Stored stored(const Session &s) {
  Stored r;
  auto v = json::parse(s.extra("debug_info"));
  if (!v) {
    llvm::consumeError(v.takeError());
    return r;
  }
  if (const json::Object *o = v->getAsObject()) {
    r.state = o->getString("state").value_or("").str();
    r.path = o->getString("path").value_or("").str();
    r.force = o->getBoolean("force").value_or(false);
  }
  return r;
}

void store(Session &s, json::Object o) {
  std::string t;
  llvm::raw_string_ostream os(t);
  os << json::Value(std::move(o));
  s.setExtra("debug_info", os.str());
}
} // namespace

void Session::setDebugOptions(const DebugOptions &o) {
  std::lock_guard<std::mutex> g(optionsMu);
  options() = o;
}

Session::DebugOptions Session::debugOptions() {
  std::lock_guard<std::mutex> g(optionsMu);
  return options();
}

void Session::locateDebug() {
  DebugOptions o = debugOptions();
  DebugLocation loc = o.mode == DebugMode::Off && o.locate.explicitFile.empty()
                          ? DebugLocation()
                          : locateDebugInfo(filePath, o.locate);
  std::lock_guard<std::mutex> g(debugMu);
  debugLoc = std::move(loc);
}

DebugLocation Session::debugLocation() const {
  std::lock_guard<std::mutex> g(debugMu);
  return debugLoc;
}

DebugLocation Session::relocateDebugInfo(const std::string &file) {
  DebugOptions o = debugOptions();
  o.locate.explicitFile = file;
  DebugLocation loc = locateDebugInfo(filePath, o.locate);
  std::lock_guard<std::mutex> g(debugMu);
  debugLoc = loc;
  return loc;
}

std::string Session::debugState() const {
  DebugLocation loc = debugLocation();
  if (debugOptions().mode == DebugMode::Off && debugOptions().locate.explicitFile.empty())
    return "off";
  if (loc.kind == DebugLocation::Kind::None)
    return "none";
  if (debugLayer())
    return "loaded";
  if (stored(*this).state == "declined")
    return "declined";
  return loc.found ? "available" : "missing";
}

void Session::declineDebugInfo() { store(*this, json::Object{{"state", "declined"}}); }

std::shared_ptr<const Session::DebugLayer> Session::debugLayer() const {
  std::lock_guard<std::mutex> g(debugMu);
  return debugLay;
}

std::shared_ptr<const DebugImport> Session::debugImport() const {
  auto l = debugLayer();
  return l ? l->imp : nullptr;
}

std::optional<DebugImport::Symbol> Session::debugSymbolAt(uint64_t addr) const {
  auto l = debugLayer();
  if (!l)
    return std::nullopt;
  auto it = l->byAddr.find(addr);
  if (it == l->byAddr.end())
    return std::nullopt;
  return l->imp->symbols[it->second];
}

std::string Session::debugError() const {
  std::lock_guard<std::mutex> g(debugMu);
  return debugErr;
}

std::string Session::loadDebugInfo(const std::string &path, bool force, bool remember) {
  std::string err = loadDebugInfoImpl(path, force, remember);
  std::lock_guard<std::mutex> g(debugMu);
  debugErr = err;
  return err;
}

std::string Session::loadDebugInfoImpl(const std::string &path, bool force, bool remember) {
  DebugLocation loc = path.empty() ? debugLocation() : relocateDebugInfo(path);
  if (loc.kind == DebugLocation::Kind::None)
    return "the binary names no debug info";
  std::string file;
  if (loc.found) {
    file = *loc.found;
  } else if (!path.empty() && force) {
    file = path; // another build's file, loaded anyway
  } else if (!path.empty()) {
    const DebugCandidate *c = loc.candidate(path);
    return path + " does not belong to the binary (" + (c ? c->note : std::string("not checked")) +
           "); load it anyway with force";
  } else {
    return "no matching debug file found";
  }
  std::string error;
  auto img = image();
  auto imp = importDebugInfo(loc, file, *img, error, filePath);
  if (!imp)
    return error;
  if (!loc.found)
    imp->warnings.insert(imp->warnings.begin(),
                         "loaded with force: the file belongs to another build");
  auto layer = std::make_shared<DebugLayer>();
  for (size_t i = 0; i < imp->symbols.size(); ++i) {
    layer->byAddr.emplace(imp->symbols[i].addr, i);
    layer->byName.emplace(imp->symbols[i].name, imp->symbols[i].addr);
  }
  layer->imp = std::make_shared<const DebugImport>(std::move(*imp));
  std::string entries = layer->imp->entries;
  {
    std::lock_guard<std::mutex> g(debugMu);
    debugLay = std::move(layer);
  }
  setDebugLibrary(entries);
  if (remember) {
    json::Object o{{"state", "loaded"}};
    if (!path.empty())
      o["path"] = path;
    if (force)
      o["force"] = true;
    store(*this, std::move(o));
  }
  clearLifts();
  clearSummaries();
  std::lock_guard<std::mutex> g(indexMu);
  functionsBuilt = xrefsBuilt = false;
  return "";
}

void Session::unloadDebugInfo(bool remember) {
  {
    std::lock_guard<std::mutex> g(debugMu);
    debugLay.reset();
  }
  setDebugLibrary("");
  if (remember)
    declineDebugInfo();
  clearLifts();
  clearSummaries();
  std::lock_guard<std::mutex> g(indexMu);
  functionsBuilt = xrefsBuilt = false;
}

void Session::autoLoadDebug() {
  DebugOptions o = debugOptions();
  DebugLocation loc = debugLocation();
  if (loc.kind == DebugLocation::Kind::None)
    return;
  Stored st = stored(*this);
  std::string error;
  if (!o.locate.explicitFile.empty()) {
    // --pdb / --debug-file: what the user named on the command line.
    error = loadDebugInfo("", false, /*remember=*/false);
  } else if (o.mode == DebugMode::Off || st.state == "declined") {
    return;
  } else if (st.state == "loaded") {
    error = loadDebugInfo(st.path, st.force, /*remember=*/false);
  } else if (loc.found && (o.mode == DebugMode::Auto || loc.kind == DebugLocation::Kind::Dwarf)) {
    // DWARF that provably belongs to the binary loads without asking; a PDB
    // only with --debug-info=auto (Studio asks).
    error = loadDebugInfo("", false, /*remember=*/false);
  }
  (void)error; // the status (debugState, the dialog) shows what happened
}
