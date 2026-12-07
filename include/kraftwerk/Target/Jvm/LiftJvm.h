//===- LiftJvm.h - JVM bytecode to `jir` SSA lifter --------------*- C++ -*-===//

#ifndef KRAFTWERK_TARGET_JVM_LIFTJVM_H
#define KRAFTWERK_TARGET_JVM_LIFTJVM_H

#include "kraftwerk/Jvm/ClassFile.h"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"

#include <string>

namespace kraftwerk::jvm {

/// Lifts one JVM method (with a `Code` attribute) into a `func.func` inside
/// `into` using the `jir` + `arith` + `cf` dialects, ready for `simplifyJIR`,
/// `dex::deobfuscate`, `jir::printPseudoJava`, `jir::printJNIC`, and
/// `jir::translateToLLVMIR`.
mlir::FailureOr<mlir::func::FuncOp>
liftMethod(const ClassFile &cls, const MethodInfo &method,
           mlir::ModuleOp into, std::string &error);

} // namespace kraftwerk::jvm

#endif
