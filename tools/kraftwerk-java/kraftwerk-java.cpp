//===- kraftwerk-java.cpp - Java (.class/.jar) command line ---------------===//
//
//   kraftwerk-java FILE...                     list classes and methods
//   kraftwerk-java --emit=bytecode FILE...     javap-style bytecode listing
//   kraftwerk-java --emit=jir|jir-raw FILE...  jir MLIR (simplified / raw)
//   kraftwerk-java --emit=java FILE...         structured Java pseudocode
//   kraftwerk-java --emit=jni FILE...          JNI C (--difftest-dispatch)
//   kraftwerk-java --emit=llvm FILE...         LLVM IR
//   kraftwerk-java --deobfuscate ...           run jir deobfuscation passes
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Conversion/JIRToC.h"
#include "kraftwerk/Dialect/JIR/JIROps.h"
#include "kraftwerk/Jvm/Bytecode.h"
#include "kraftwerk/Jvm/JarLoader.h"
#include "kraftwerk/Support/Copyright.h"
#include "kraftwerk/Target/Dalvik/LiftJIR.h"
#include "kraftwerk/Target/Jvm/JvmProgram.h"
#include "kraftwerk/Target/Jvm/LiftJvm.h"

#include "mlir/IR/MLIRContext.h"
#include "mlir/IR/Verifier.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;
using namespace kraftwerk::jvm;

static cl::list<std::string> inputs(cl::Positional, cl::desc("<.class/.jar files>"), cl::OneOrMore);
enum class Emit { List, Bytecode, JIR, JIRRaw, JNI, Java, LLVM };
static cl::opt<Emit> emit("emit", cl::desc("Output"), cl::init(Emit::List),
                          cl::values(clEnumValN(Emit::List, "list", "classes and methods"),
                                     clEnumValN(Emit::Bytecode, "bytecode", "javap-style bytecode"),
                                     clEnumValN(Emit::JIR, "jir", "jir (simplified)"),
                                     clEnumValN(Emit::JIRRaw, "jir-raw", "jir as lifted"),
                                     clEnumValN(Emit::JNI, "jni", "JNI C"),
                                     clEnumValN(Emit::Java, "java", "structured pseudocode"),
                                     clEnumValN(Emit::LLVM, "llvm", "LLVM IR")));
static cl::opt<bool> difftestDispatch(
    "difftest-dispatch", cl::desc("With --emit=jni: add the JVM difftest entry points"));
static cl::list<std::string> classes("class", cl::desc("Class descriptor or internal name (repeatable)"));
static cl::list<std::string> methods("method", cl::desc("Method name or name(proto) (repeatable)"));
static cl::opt<bool> deobf("deobfuscate", cl::desc("Run the deobfuscation passes on jir"));
static cl::opt<unsigned> threads("threads", cl::desc("Threads for lifting (0: all cores)"), cl::init(0));
static cl::opt<std::string> frameworkJar("framework-jar",
                                         cl::desc("Optional framework jar for reflection resolution"));

static bool classSelected(const ClassFile &cf) {
  if (classes.empty())
    return true;
  std::string desc = cf.descriptor();
  for (const std::string &c : classes)
    if (c == desc || c == cf.thisClass || internalToDescriptor(c) == desc)
      return true;
  return false;
}

static bool methodSelected(const ClassFile &cf, const MethodInfo &m) {
  if (!classSelected(cf))
    return false;
  if (methods.empty())
    return true;
  std::string full = m.name + m.descriptor;
  for (const std::string &q : methods)
    if (q == m.name || q == full)
      return true;
  return false;
}

int main(int argc, char **argv) {
  InitLLVM init(argc, argv);
  kraftwerk::installCopyrightVersion();
  cl::ParseCommandLineOptions(
      argc, argv, kraftwerk::withCopyright("Kraftwerk Java (.class/.jar) lifter\n").c_str());

  int rc = 0;
  for (const std::string &path : inputs) {
    mlir::MLIRContext ctx;
    if (threads == 1)
      ctx.disableMultithreading();
    auto progOrErr = JvmProgram::open(path, ctx, frameworkJar);
    if (!progOrErr) {
      errs() << path << ": " << toString(progOrErr.takeError()) << "\n";
      rc = 1;
      continue;
    }
    JvmProgram &prog = **progOrErr;
    for (const std::string &w : prog.warnings())
      errs() << path << ": warning: " << w << "\n";

    if (emit == Emit::List) {
      for (const LoadedClass &lc : prog.classes()) {
        const ClassFile &cf = *lc.cls;
        if (!classSelected(cf))
          continue;
        outs() << cf.descriptor();
        if (!cf.superClass.empty())
          outs() << " extends " << internalToDescriptor(cf.superClass);
        outs() << "\n";
        for (const MethodInfo &m : cf.methods) {
          if (!methodSelected(cf, m))
            continue;
          outs() << "  " << m.name << m.descriptor;
          if (m.code)
            outs() << " (code=" << m.code->code.size() << "B)";
          else
            outs() << " (no code)";
          outs() << "\n";
        }
      }
      continue;
    }

    if (emit == Emit::Bytecode) {
      for (const LoadedClass &lc : prog.classes()) {
        const ClassFile &cf = *lc.cls;
        if (!classSelected(cf))
          continue;
        if (methods.empty()) {
          outs() << printClassBytecode(cf);
        } else {
          for (const MethodInfo &m : cf.methods)
            if (methodSelected(cf, m))
              outs() << printMethodBytecode(cf, m) << "\n";
        }
      }
      continue;
    }

    std::vector<std::string> syms;
    for (const LoadedClass &lc : prog.classes()) {
      const ClassFile &cf = *lc.cls;
      for (const MethodInfo &m : cf.methods) {
        if (!m.code || !methodSelected(cf, m))
          continue;
        syms.push_back(cf.descriptor() + "->" + m.name + m.descriptor);
      }
    }

    mlir::OwningOpRef<mlir::ModuleOp> outMod =
        mlir::ModuleOp::create(mlir::UnknownLoc::get(&ctx));

    if (emit == Emit::JIRRaw) {
      for (const std::string &sym : syms) {
        auto mr = prog.method(sym);
        std::string err;
        if (failed(liftMethod(*mr.cls, *mr.method, *outMod, err))) {
          errs() << sym << ": " << err << "\n";
          rc = 1;
        }
      }
      if (failed(mlir::verify(*outMod))) {
        errs() << path << ": raw jir failed verification\n";
        rc = 1;
        continue;
      }
      outMod->print(outs());
      outs() << "\n";
      continue;
    }

    kraftwerk::dex::DeobfuscateStats ds;
    std::vector<std::string> failures;
    if (syms.size() <= 4 || threads == 1) {
      std::string err;
      if (failed(prog.liftInto(syms, *outMod, deobf, err, &ds))) {
        errs() << path << ": " << err << "\n";
        rc = 1;
        continue;
      }
    } else {
      (void)prog.liftParallel(syms, *outMod, deobf, failures, &ds, threads);
      for (const std::string &f : failures)
        errs() << "lift failed: " << f << "\n";
    }

    if (emit == Emit::JIR) {
      outMod->print(outs());
      outs() << "\n";
    } else if (emit == Emit::Java) {
      for (auto f : outMod->getOps<mlir::func::FuncOp>()) {
        kraftwerk::jir::printPseudoJava(f, outs(), nullptr, /*markDecrypted=*/false);
        outs() << "\n";
      }
    } else if (emit == Emit::JNI) {
      std::string err;
      kraftwerk::jir::JNIOptions jopts;
      jopts.difftestDispatch = difftestDispatch;
      if (failed(kraftwerk::jir::printJNIC(*outMod, outs(), err, jopts))) {
        errs() << path << ": " << err << "\n";
        rc = 1;
      }
    } else if (emit == Emit::LLVM) {
      llvm::LLVMContext llctx;
      std::unique_ptr<llvm::Module> llmod;
      std::string err;
      if (failed(kraftwerk::jir::translateToLLVMIR(*outMod, llctx, llmod, err))) {
        errs() << path << ": " << err << "\n";
        rc = 1;
      } else {
        llmod->print(outs(), nullptr);
      }
    }
  }
  return rc;
}
