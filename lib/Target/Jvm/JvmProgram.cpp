//===- JvmProgram.cpp - Loaded Java (.class/.jar) program -----------------===//

#include "kraftwerk/Target/Jvm/JvmProgram.h"
#include "kraftwerk/Dialect/JIR/JIROps.h"
#include "kraftwerk/Jvm/Bytecode.h"
#include "kraftwerk/Target/Dalvik/LiftJIR.h"
#include "kraftwerk/Target/Jvm/LiftJvm.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Transforms/Passes.h"
#ifdef KRAFTWERK_HAVE_SIMBA
#include "kraftwerk/MBA/MBA.h"
#endif

#include <atomic>
#include <thread>

using namespace mlir;
using namespace kraftwerk::jvm;
using namespace kraftwerk::dex;

llvm::Expected<std::unique_ptr<JvmProgram>>
JvmProgram::open(llvm::StringRef path, MLIRContext &ctx, llvm::StringRef frameworkJar) {
  ctx.loadDialect<jir::JIRDialect, arith::ArithDialect, cf::ControlFlowDialect,
                  func::FuncDialect>();
  auto loaded = loadJavaInput(path);
  if (!loaded)
    return loaded.takeError();

  std::unique_ptr<JvmProgram> p(new JvmProgram(ctx));
  p->filePath = path.str();
  p->archive = std::move(*loaded);
  p->library = ModuleOp::create(UnknownLoc::get(&ctx));

  OpBuilder b(&ctx);
  for (const LoadedClass &lc : p->archive.classes) {
    const ClassFile *cf = lc.cls.get();
    std::string cdesc = cf->descriptor();
    p->classMap[cdesc] = cf;
    for (const MethodInfo &m : cf->methods) {
      std::string sym = cdesc + "->" + m.name + m.descriptor;
      p->methodMap[sym] = {cf, &m};
    }
    for (const FieldInfo &f : cf->fields) {
      if (!f.constValueIdx)
        continue;
      const CpEntry *ce = cf->cpAt(f.constValueIdx);
      if (!ce)
        continue;
      std::string fref = cdesc + "->" + f.name + ":" + f.descriptor;
      if (ce->tag == CpTag::Integer)
        p->staticInit[fref] = b.getI32IntegerAttr(static_cast<int32_t>(ce->bits));
      else if (ce->tag == CpTag::Long)
        p->staticInit[fref] = b.getI64IntegerAttr(static_cast<int64_t>(ce->bits));
      else if (ce->tag == CpTag::Float)
        p->staticInit[fref] = b.getFloatAttr(
            b.getF32Type(), llvm::APFloat(llvm::APFloat::IEEEsingle(),
                                          llvm::APInt(32, static_cast<uint32_t>(ce->bits))));
      else if (ce->tag == CpTag::Double)
        p->staticInit[fref] = b.getFloatAttr(
            b.getF64Type(), llvm::APFloat(llvm::APFloat::IEEEdouble(), llvm::APInt(64, ce->bits)));
      else if (ce->tag == CpTag::String)
        p->staticInit[fref] = b.getStringAttr(cf->cpUtf8(ce->idx1));
    }
  }

  // Detect static fields written outside their own class's <clinit>.
  for (const auto &kv : p->methodMap) {
    llvm::StringRef sym = kv.getKey();
    llvm::StringRef selfCls = sym.split("->").first;
    bool clinit = sym.ends_with("-><clinit>()V");
    const MethodRef &mr = kv.getValue();
    if (!mr.method->code)
      continue;
    auto decoded = decodeBytecode(mr.method->code->code);
    if (!decoded) {
      llvm::consumeError(decoded.takeError());
      continue;
    }
    for (const JvmInsn &ins : *decoded) {
      if (ins.opcode != 0xB3) // putstatic
        continue;
      std::string o, n, d;
      if (mr.cls->cpMemberRef(static_cast<uint16_t>(ins.imm), o, n, d)) {
        std::string odesc = internalToDescriptor(o);
        if (!(clinit && odesc == selfCls))
          p->mutableStatics.insert(odesc + "->" + n + ":" + d);
      }
    }
  }

  std::string jar = frameworkJar.empty() ? ClassPath::defaultAndroidJar() : frameworkJar.str();
  if (!jar.empty()) {
    auto cp = ClassPath::openJar(jar);
    if (cp)
      p->framework = std::move(*cp);
    else
      llvm::consumeError(cp.takeError());
  }

  JvmProgram *self = p.get();
  p->prog.framework = p->framework.get();
  p->prog.isAppClass = [self](llvm::StringRef c) { return self->isAppClass(c); };
  p->prog.staticInitial = [self](llvm::StringRef f) -> Attribute { return self->staticInit.lookup(f); };
  p->prog.method = [self](llvm::StringRef sym) { return self->lifted(sym); };
  p->prog.staticMutable = [self](llvm::StringRef f) { return self->mutableStatics.contains(f); };
  return std::move(p);
}

JvmProgram::MethodRef JvmProgram::method(llvm::StringRef sym) const {
  return methodMap.lookup(sym);
}

const ClassFile *JvmProgram::classOf(llvm::StringRef descriptor) const {
  return classMap.lookup(descriptor);
}

func::FuncOp JvmProgram::lifted(llvm::StringRef sym, std::string *error) {
  std::lock_guard<std::recursive_mutex> g(liftMu);
  auto it = liftCache.find(sym);
  if (it != liftCache.end()) {
    if (error && !it->second)
      *error = liftErrors.lookup(sym);
    return it->second;
  }
  func::FuncOp f;
  std::string err;
  MethodRef mr = method(sym);
  if (!mr.cls || !mr.method)
    err = "no such method";
  else if (!mr.method->code)
    err = "no code";
  else {
    auto r = liftMethod(*mr.cls, *mr.method, *library, err);
    if (succeeded(r)) {
      if (succeeded(dex::simplifyJIR(*r)) && succeeded(verify(*r)))
        f = *r;
      else {
        err = "simplification failed";
        r->erase();
      }
    }
  }
  liftCache[sym] = f;
  if (!f)
    liftErrors[sym] = err;
  if (error && !f)
    *error = err;
  return f;
}

LogicalResult JvmProgram::liftInto(llvm::ArrayRef<std::string> syms, ModuleOp into,
                                   bool deobfuscate, std::string &error,
                                   DeobfuscateStats *stats) {
  bool ok = true;
  for (const std::string &sym : syms) {
    MethodRef mr = method(sym);
    if (!mr.cls || !mr.method || !mr.method->code)
      continue;
    std::string err;
    if (failed(liftMethod(*mr.cls, *mr.method, into, err))) {
      if (error.empty())
        error = sym + ": " + err;
      ok = false;
    }
  }
  if (failed(verify(into)) || failed(dex::simplifyJIR(into)) || failed(verify(into))) {
    error = "lift produced invalid IR";
    return failure();
  }
  if (deobfuscate) {
    DeobfuscateOptions opts;
    DeobfuscateStats local;
    if (failed(kraftwerk::dex::deobfuscate(into, prog, opts, stats ? *stats : local)) ||
        failed(verify(into))) {
      error = "deobfuscation failed";
      return failure();
    }
  }
  return success(ok);
}

LogicalResult JvmProgram::liftParallel(llvm::ArrayRef<std::string> syms, ModuleOp into,
                                       bool deobfuscate, std::vector<std::string> &failures,
                                       DeobfuscateStats *stats, unsigned threads) {
  if (!threads)
    threads = std::max(1u, std::thread::hardware_concurrency());
  threads = std::min<unsigned>(threads, std::max<size_t>(1, syms.size()));
  {
    PassManager pm(&ctx);
    pm.addPass(createCanonicalizerPass());
    pm.addPass(createCSEPass());
#ifdef KRAFTWERK_HAVE_SIMBA
    pm.addNestedPass<func::FuncOp>(mba::createSimplifyMBAPass());
#endif
    DialectRegistry reg;
    pm.getDependentDialects(reg);
    ctx.appendDialectRegistry(reg);
    ctx.loadAllAvailableDialects();
  }
  std::vector<OwningOpRef<ModuleOp>> results(syms.size());
  std::vector<std::string> errors(syms.size());
  std::atomic<size_t> next{0};
  std::mutex statsMu;
  auto worker = [&]() {
    for (size_t i = next++; i < syms.size(); i = next++) {
      OwningOpRef<ModuleOp> m = ModuleOp::create(UnknownLoc::get(&ctx));
      DeobfuscateStats ds;
      std::string err;
      if (succeeded(liftInto({syms[i]}, *m, deobfuscate, err, &ds)))
        results[i] = std::move(m);
      else
        errors[i] = err.empty() ? "failed" : err;
      if (stats) {
        std::lock_guard<std::mutex> g(statsMu);
        stats->strings += ds.strings;
        stats->threaded += ds.threaded;
        stats->predicates += ds.predicates;
        stats->mbaSimplified += ds.mbaSimplified;
        stats->reflective += ds.reflective;
        stats->rounds += ds.rounds;
      }
    }
  };
  if (threads <= 1) {
    worker();
  } else {
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t)
      pool.emplace_back(worker);
    for (auto &t : pool)
      t.join();
  }
  for (size_t i = 0; i < syms.size(); ++i) {
    if (results[i]) {
      for (Operation &op : llvm::make_early_inc_range(results[i]->getBody()->getOperations()))
        op.moveBefore(into.getBody(), into.getBody()->end());
    } else if (!errors[i].empty()) {
      failures.push_back(syms[i] + ": " + errors[i]);
    }
  }
  return success();
}
