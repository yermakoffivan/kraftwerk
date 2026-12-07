//===- JarLoader.h - Load .class and .jar/.war inputs ------------*- C++ -*-===//

#ifndef KRAFTWERK_JVM_JARLOADER_H
#define KRAFTWERK_JVM_JARLOADER_H

#include "kraftwerk/Jvm/ClassFile.h"

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <memory>
#include <string>
#include <vector>

namespace kraftwerk::jvm {

struct LoadedClass {
  std::string entryName; // archive entry path ("com/foo/Bar.class"), empty for loose .class
  std::unique_ptr<ClassFile> cls;
};

struct LoadedArchive {
  bool isJar = false;
  std::string mainClass; // from META-INF/MANIFEST.MF if present
  std::vector<LoadedClass> classes;
  std::vector<std::string> warnings;
};

/// True if `path` is a `.class` file (0xCAFEBABE with major_version 45..80)
/// or a zip/jar/war archive containing at least one `.class` entry (and no
/// `classes.dex`, which belongs to the DEX loader).
bool looksLikeJava(llvm::StringRef path);

/// Loads a loose `.class` file or every `.class` entry in a `.jar`/`.war`/`.zip`.
llvm::Expected<LoadedArchive> loadJavaInput(llvm::StringRef path);

} // namespace kraftwerk::jvm

#endif
