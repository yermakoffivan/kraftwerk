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

std::string storedState(const Session &s) {
  auto v = json::parse(s.extra("debug_info"));
  if (!v) {
    llvm::consumeError(v.takeError());
    return "";
  }
  if (const json::Object *o = v->getAsObject())
    return o->getString("state").value_or("").str();
  return "";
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
  std::string stored = storedState(*this);
  if (stored == "declined")
    return "declined";
  return loc.found ? "available" : "missing";
}

void Session::declineDebugInfo() {
  json::Object o{{"state", "declined"}};
  std::string s;
  llvm::raw_string_ostream os(s);
  os << json::Value(std::move(o));
  setExtra("debug_info", os.str());
}
