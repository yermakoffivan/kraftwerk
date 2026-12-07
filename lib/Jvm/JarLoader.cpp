//===- JarLoader.cpp - Load .class and .jar/.war inputs -------------------===//

#include "kraftwerk/Jvm/JarLoader.h"
#include "kraftwerk/Dex/Apk.h"

#include "llvm/Support/MemoryBuffer.h"

#include <algorithm>
#include <set>

using namespace kraftwerk::jvm;
using namespace kraftwerk::dex;
using llvm::Expected;
using llvm::createStringError;

bool kraftwerk::jvm::looksLikeJava(llvm::StringRef path) {
  auto buf = llvm::MemoryBuffer::getFile(path, false, false);
  if (!buf)
    return false;
  llvm::ArrayRef<uint8_t> d(
      reinterpret_cast<const uint8_t *>((*buf)->getBufferStart()),
      (*buf)->getBufferSize());
  if (ClassFile::hasClassMagic(d))
    return true;
  if (!ZipArchive::hasZipMagic(d))
    return false;
  auto z = ZipArchive::open(std::vector<uint8_t>(d.begin(), d.end()));
  if (!z) {
    llvm::consumeError(z.takeError());
    return false;
  }
  // APKs contain classes.dex and belong to the DEX loader.
  if (z->find("classes.dex") != nullptr)
    return false;
  for (const ZipArchive::Entry &e : z->entries())
    if (llvm::StringRef(e.name).ends_with(".class"))
      return true;
  return false;
}

Expected<LoadedArchive> kraftwerk::jvm::loadJavaInput(llvm::StringRef path) {
  auto buf = llvm::MemoryBuffer::getFile(path, false, false);
  if (!buf)
    return createStringError(buf.getError(), "cannot read %s", path.str().c_str());
  llvm::ArrayRef<uint8_t> raw(
      reinterpret_cast<const uint8_t *>((*buf)->getBufferStart()),
      (*buf)->getBufferSize());

  LoadedArchive out;
  if (ClassFile::hasClassMagic(raw)) {
    auto cf = ClassFile::parse(raw);
    if (!cf)
      return cf.takeError();
    out.isJar = false;
    out.classes.push_back({"", std::move(*cf)});
    return out;
  }

  if (!ZipArchive::hasZipMagic(raw))
    return createStringError(llvm::inconvertibleErrorCode(),
                             "%s: not a Java .class or .jar file", path.str().c_str());

  auto z = ZipArchive::open(std::vector<uint8_t>(raw.begin(), raw.end()));
  if (!z)
    return z.takeError();
  out.isJar = true;

  // Read Main-Class from META-INF/MANIFEST.MF if present.
  if (const ZipArchive::Entry *mf = z->find("META-INF/MANIFEST.MF")) {
    if (auto data = z->extract(*mf)) {
      llvm::StringRef txt(reinterpret_cast<const char *>(data->data()), data->size());
      while (!txt.empty()) {
        auto [line, rest] = txt.split('\n');
        txt = rest;
        line = line.rtrim('\r');
        if (line.consume_front("Main-Class:")) {
          out.mainClass = line.trim().str();
          break;
        }
      }
    } else {
      llvm::consumeError(data.takeError());
    }
  }

  // Collect .class entries; load base classes before META-INF/versions/ overrides.
  std::vector<const ZipArchive::Entry *> entries;
  for (const ZipArchive::Entry &e : z->entries()) {
    llvm::StringRef nm(e.name);
    if (!nm.ends_with(".class"))
      continue;
    if (nm.ends_with("module-info.class"))
      continue;
    entries.push_back(&e);
  }
  std::stable_sort(entries.begin(), entries.end(),
                   [](const ZipArchive::Entry *a, const ZipArchive::Entry *b) {
                     bool amr = llvm::StringRef(a->name).starts_with("META-INF/versions/");
                     bool bmr = llvm::StringRef(b->name).starts_with("META-INF/versions/");
                     if (amr != bmr)
                       return !amr;
                     return a->name < b->name;
                   });

  std::set<std::string> seen;
  for (const ZipArchive::Entry *e : entries) {
    auto data = z->extract(*e);
    if (!data) {
      out.warnings.push_back(e->name + ": " + llvm::toString(data.takeError()));
      continue;
    }
    auto cf = ClassFile::parse(*data);
    if (!cf) {
      out.warnings.push_back(e->name + ": " + llvm::toString(cf.takeError()));
      continue;
    }
    if (!seen.insert((*cf)->thisClass).second)
      continue;
    out.classes.push_back({e->name, std::move(*cf)});
  }

  if (out.classes.empty())
    return createStringError(llvm::inconvertibleErrorCode(),
                             "%s: no valid .class entries found", path.str().c_str());
  return out;
}
