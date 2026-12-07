//===- JvmProgram.h - Loaded Java (.class/.jar) program ----------*- C++ -*-===//

#ifndef KRAFTWERK_TARGET_JVM_JVMPROGRAM_H
#define KRAFTWERK_TARGET_JVM_JVMPROGRAM_H

#include "kraftwerk/Dex/ClassPath.h"
#include "kraftwerk/Jvm/JarLoader.h"
#include "kraftwerk/Target/Dalvik/Deobfuscate.h"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/OwningOpRef.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Error.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace kraftwerk::jvm {

class JvmProgram {
public:
  struct MethodRef {
    const ClassFile *cls = nullptr;
    const MethodInfo *method = nullptr;
  };

  static llvm::Expected<std::unique_ptr<JvmProgram>>
  open(llvm::StringRef path, mlir::MLIRContext &ctx, llvm::StringRef frameworkJar = "");

  mlir::MLIRContext &context() { return ctx; }
  llvm::StringRef path() const { return filePath; }
  bool isJar() const { return archive.isJar; }
  llvm::StringRef mainClass() const { return archive.mainClass; }
  const std::vector<LoadedClass> &classes() const { return archive.classes; }
  const std::vector<std::string> &warnings() const { return archive.warnings; }

  /// "Lcls;->name(args)ret" -> {cls, method}, or {nullptr, nullptr}.
  MethodRef method(llvm::StringRef sym) const;
  const ClassFile *classOf(llvm::StringRef descriptor) const;
  bool isAppClass(llvm::StringRef descriptor) const { return classMap.count(descriptor); }

  /// Lifted + simplified jir FuncOp (cached in library module; do not mutate).
  mlir::func::FuncOp lifted(llvm::StringRef sym, std::string *error = nullptr);

  /// Lifts methods into `into`, simplifies, and optionally deobfuscates via
  /// the shared `jir` deobfuscator.
  mlir::LogicalResult liftInto(llvm::ArrayRef<std::string> syms, mlir::ModuleOp into,
                               bool deobfuscate, std::string &error,
                               dex::DeobfuscateStats *stats = nullptr);

  /// Multi-threaded liftInto for many methods.
  mlir::LogicalResult liftParallel(llvm::ArrayRef<std::string> syms, mlir::ModuleOp into,
                                   bool deobfuscate, std::vector<std::string> &failures,
                                   dex::DeobfuscateStats *stats = nullptr,
                                   unsigned threads = 0);

  dex::ProgramModel &model() { return prog; }

private:
  explicit JvmProgram(mlir::MLIRContext &ctx) : ctx(ctx) {}
  mlir::MLIRContext &ctx;
  std::string filePath;
  LoadedArchive archive;
  mlir::OwningOpRef<mlir::ModuleOp> library;
  llvm::StringMap<const ClassFile *> classMap;
  llvm::StringMap<MethodRef> methodMap;
  llvm::StringMap<mlir::Attribute> staticInit;
  llvm::StringSet<> mutableStatics;
  llvm::StringMap<mlir::func::FuncOp> liftCache;
  llvm::StringMap<std::string> liftErrors;
  std::recursive_mutex liftMu;
  std::unique_ptr<dex::ClassPath> framework;
  dex::ProgramModel prog;
};

} // namespace kraftwerk::jvm

#endif
