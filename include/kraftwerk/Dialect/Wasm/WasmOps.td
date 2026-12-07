//===- WasmOps.td - WebAssembly SSA dialect ------------------*- tablegen -*-===//
//
// `wasm` models WebAssembly-specific operations (linear memory with explicit
// `!wasm.mem` token chains, globals, tables, direct/indirect calls, exact
// trapping arithmetic/conversions, and IEEE-754 edge-case float ops), while
// non-trapping integer/float/SIMD/control-flow ops use MLIR's standard `arith`,
// `math`, `vector`, and `cf` dialects directly.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_DIALECT_WASM_WASMOPS_TD
#define KRAFTWERK_DIALECT_WASM_WASMOPS_TD

include "mlir/IR/OpBase.td"
include "mlir/IR/AttrTypeBase.td"
include "mlir/IR/BuiltinAttributes.td"
include "mlir/IR/CommonAttrConstraints.td"
include "mlir/Interfaces/SideEffectInterfaces.td"

def Wasm_Dialect : Dialect {
  let name = "wasm";
  let summary = "WebAssembly SSA lifting dialect";
  let cppNamespace = "::kraftwerk::wasmir";
  let useDefaultTypePrinterParser = 1;
  let extraClassDeclaration = [{
    void registerTypes();
  }];
}

class Wasm_Op<string mnemonic, list<Trait> traits = []>
    : Op<Wasm_Dialect, mnemonic, traits>;

def Wasm_MemType : TypeDef<Wasm_Dialect, "Mem"> {
  let mnemonic = "mem";
  let summary = "linear memory and global state token";
}
def Wasm_Mem : Type<CPred<"::llvm::isa<::kraftwerk::wasmir::MemType>($_self)">,
                    "Wasm memory token", "::kraftwerk::wasmir::MemType">,
               BuildableType<"::kraftwerk::wasmir::MemType::get($_builder.getContext())">;

def Wasm_FuncRefType : TypeDef<Wasm_Dialect, "FuncRef"> {
  let mnemonic = "funcref";
  let summary = "WebAssembly function reference";
}
def Wasm_FuncRef : Type<CPred<"::llvm::isa<::kraftwerk::wasmir::FuncRefType>($_self)">,
                        "Wasm funcref", "::kraftwerk::wasmir::FuncRefType">,
                   BuildableType<"::kraftwerk::wasmir::FuncRefType::get($_builder.getContext())">;

def Wasm_ExternRefType : TypeDef<Wasm_Dialect, "ExternRef"> {
  let mnemonic = "externref";
  let summary = "WebAssembly external reference";
}
def Wasm_ExternRef : Type<CPred<"::llvm::isa<::kraftwerk::wasmir::ExternRefType>($_self)">,
                          "Wasm externref", "::kraftwerk::wasmir::ExternRefType">,
                     BuildableType<"::kraftwerk::wasmir::ExternRefType::get($_builder.getContext())">;

//===----------------------------------------------------------------------===//
// Linear memory ops
//===----------------------------------------------------------------------===//

def Wasm_LoadOp : Wasm_Op<"load", [Pure]> {
  let summary = "load from linear memory with explicit memory token";
  let arguments = (ins Wasm_Mem:$mem, AnySignlessInteger:$addr,
                       I32Attr:$memIdx, I64Attr:$offset,
                       I32Attr:$loadWidth, BoolAttr:$isSigned);
  let results = (outs AnyType:$result);
  let assemblyFormat = "$mem `,` $addr attr-dict `:` type($addr) `->` type($result)";
}

def Wasm_StoreOp : Wasm_Op<"store", [Pure]> {
  let summary = "store to linear memory producing a new memory token";
  let arguments = (ins Wasm_Mem:$mem, AnySignlessInteger:$addr, AnyType:$value,
                       I32Attr:$memIdx, I64Attr:$offset, I32Attr:$storeWidth);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $addr `,` $value attr-dict `:` type($addr) `,` type($value)";
}

def Wasm_MemorySizeOp : Wasm_Op<"memory_size", [Pure]> {
  let summary = "current linear memory size in 64 KiB pages";
  let arguments = (ins Wasm_Mem:$mem, I32Attr:$memIdx);
  let results = (outs I32:$pages);
  let assemblyFormat = "$mem attr-dict";
}

def Wasm_MemoryGrowOp : Wasm_Op<"memory_grow"> {
  let summary = "grow linear memory by delta pages";
  let arguments = (ins Wasm_Mem:$mem, I32:$delta, I32Attr:$memIdx);
  let results = (outs I32:$oldPages, Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $delta attr-dict";
}

def Wasm_MemoryCopyOp : Wasm_Op<"memory_copy"> {
  let summary = "bulk copy within/across linear memory";
  let arguments = (ins Wasm_Mem:$mem, I32:$dst, I32:$src, I32:$len,
                       I32Attr:$dstMem, I32Attr:$srcMem);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $dst `,` $src `,` $len attr-dict";
}

def Wasm_MemoryFillOp : Wasm_Op<"memory_fill"> {
  let summary = "bulk fill linear memory range";
  let arguments = (ins Wasm_Mem:$mem, I32:$dst, I32:$val, I32:$len,
                       I32Attr:$memIdx);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $dst `,` $val `,` $len attr-dict";
}

def Wasm_MemoryInitOp : Wasm_Op<"memory_init"> {
  let summary = "initialize linear memory range from passive data segment";
  let arguments = (ins Wasm_Mem:$mem, I32:$dst, I32:$src, I32:$len,
                       I32Attr:$dataIdx, I32Attr:$memIdx);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $dst `,` $src `,` $len attr-dict";
}

def Wasm_DataDropOp : Wasm_Op<"data_drop"> {
  let summary = "drop a passive data segment";
  let arguments = (ins Wasm_Mem:$mem, I32Attr:$dataIdx);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem attr-dict";
}

//===----------------------------------------------------------------------===//
// Threads / Atomic memory ops (0xFE)
//===----------------------------------------------------------------------===//

def Wasm_AtomicFenceOp : Wasm_Op<"atomic_fence"> {
  let summary = "sequentially consistent memory fence";
  let arguments = (ins Wasm_Mem:$mem);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem attr-dict";
}

def Wasm_AtomicNotifyOp : Wasm_Op<"atomic_notify"> {
  let summary = "notify threads waiting on an address";
  let arguments = (ins Wasm_Mem:$mem, AnySignlessInteger:$addr, I32:$count,
                       I32Attr:$memIdx, I64Attr:$offset);
  let results = (outs I32:$woken, Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $addr `,` $count attr-dict `:` type($addr)";
}

def Wasm_AtomicWaitOp : Wasm_Op<"atomic_wait"> {
  let summary = "wait on an i32 or i64 memory location";
  let arguments = (ins Wasm_Mem:$mem, AnySignlessInteger:$addr,
                       AnySignlessInteger:$expected, I64:$timeout,
                       I32Attr:$memIdx, I64Attr:$offset);
  let results = (outs I32:$status, Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $addr `,` $expected `,` $timeout attr-dict `:` type($addr) `,` type($expected)";
}

def Wasm_AtomicLoadOp : Wasm_Op<"atomic_load"> {
  let summary = "atomic sequentially-consistent load from linear memory";
  let arguments = (ins Wasm_Mem:$mem, AnySignlessInteger:$addr,
                       I32Attr:$memIdx, I64Attr:$offset, I32Attr:$loadWidth);
  let results = (outs AnySignlessInteger:$result, Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $addr attr-dict `:` type($addr) `->` type($result)";
}

def Wasm_AtomicStoreOp : Wasm_Op<"atomic_store"> {
  let summary = "atomic sequentially-consistent store to linear memory";
  let arguments = (ins Wasm_Mem:$mem, AnySignlessInteger:$addr,
                       AnySignlessInteger:$value, I32Attr:$memIdx,
                       I64Attr:$offset, I32Attr:$storeWidth);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $addr `,` $value attr-dict `:` type($addr) `,` type($value)";
}

def Wasm_AtomicRmwOp : Wasm_Op<"atomic_rmw"> {
  let summary = "atomic read-modify-write (add/sub/and/or/xor/xchg)";
  let arguments = (ins Wasm_Mem:$mem, AnySignlessInteger:$addr,
                       AnySignlessInteger:$value, I32Attr:$memIdx,
                       I64Attr:$offset, I32Attr:$width, StrAttr:$rmwOp);
  let results = (outs AnySignlessInteger:$oldVal, Wasm_Mem:$newMem);
  let assemblyFormat = "$rmwOp $mem `,` $addr `,` $value attr-dict `:` type($addr) `,` type($value) `->` type($oldVal)";
}

def Wasm_AtomicCmpxchgOp : Wasm_Op<"atomic_cmpxchg"> {
  let summary = "atomic compare-exchange on linear memory";
  let arguments = (ins Wasm_Mem:$mem, AnySignlessInteger:$addr,
                       AnySignlessInteger:$expected,
                       AnySignlessInteger:$replacement,
                       I32Attr:$memIdx, I64Attr:$offset, I32Attr:$width);
  let results = (outs AnySignlessInteger:$oldVal, Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $addr `,` $expected `,` $replacement attr-dict `:` type($addr) `,` type($expected) `,` type($replacement) `->` type($oldVal)";
}

//===----------------------------------------------------------------------===//
// Globals, tables, and references
//===----------------------------------------------------------------------===//

def Wasm_GlobalGetOp : Wasm_Op<"global_get", [Pure]> {
  let summary = "read a WebAssembly global";
  let arguments = (ins Wasm_Mem:$mem, I32Attr:$globalIdx);
  let results = (outs AnyType:$result);
  let assemblyFormat = "$mem `,` $globalIdx attr-dict `:` type($result)";
}

def Wasm_GlobalSetOp : Wasm_Op<"global_set", [Pure]> {
  let summary = "write a WebAssembly mutable global";
  let arguments = (ins Wasm_Mem:$mem, I32Attr:$globalIdx, AnyType:$value);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $globalIdx `,` $value attr-dict `:` type($value)";
}

def Wasm_TableGetOp : Wasm_Op<"table_get", [Pure]> {
  let summary = "read an element from a table";
  let arguments = (ins Wasm_Mem:$mem, I32:$index, I32Attr:$tableIdx);
  let results = (outs AnyType:$result);
  let assemblyFormat = "$mem `,` $index attr-dict `:` type($result)";
}

def Wasm_TableSetOp : Wasm_Op<"table_set"> {
  let summary = "write an element into a table";
  let arguments = (ins Wasm_Mem:$mem, I32:$index, AnyType:$value, I32Attr:$tableIdx);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $index `,` $value attr-dict `:` type($value)";
}

def Wasm_TableSizeOp : Wasm_Op<"table_size", [Pure]> {
  let summary = "current table size";
  let arguments = (ins Wasm_Mem:$mem, I32Attr:$tableIdx);
  let results = (outs I32:$size);
  let assemblyFormat = "$mem attr-dict";
}

def Wasm_TableGrowOp : Wasm_Op<"table_grow"> {
  let summary = "grow a table by delta elements initialized to initVal";
  let arguments = (ins Wasm_Mem:$mem, AnyType:$initVal, I32:$delta,
                       I32Attr:$tableIdx);
  let results = (outs I32:$oldSize, Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $initVal `,` $delta attr-dict `:` type($initVal)";
}

def Wasm_TableFillOp : Wasm_Op<"table_fill"> {
  let summary = "fill a range of table entries with a reference value";
  let arguments = (ins Wasm_Mem:$mem, I32:$dst, AnyType:$val, I32:$len,
                       I32Attr:$tableIdx);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $dst `,` $val `,` $len attr-dict `:` type($val)";
}

def Wasm_TableCopyOp : Wasm_Op<"table_copy"> {
  let summary = "copy elements within or across tables";
  let arguments = (ins Wasm_Mem:$mem, I32:$dst, I32:$src, I32:$len,
                       I32Attr:$dstTable, I32Attr:$srcTable);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $dst `,` $src `,` $len attr-dict";
}

def Wasm_TableInitOp : Wasm_Op<"table_init"> {
  let summary = "initialize table entries from an element segment";
  let arguments = (ins Wasm_Mem:$mem, I32:$dst, I32:$src, I32:$len,
                       I32Attr:$elemIdx, I32Attr:$tableIdx);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem `,` $dst `,` $src `,` $len attr-dict";
}

def Wasm_ElemDropOp : Wasm_Op<"elem_drop"> {
  let summary = "drop a passive element segment";
  let arguments = (ins Wasm_Mem:$mem, I32Attr:$elemIdx);
  let results = (outs Wasm_Mem:$newMem);
  let assemblyFormat = "$mem attr-dict";
}

def Wasm_RefEqOp : Wasm_Op<"ref_eq", [Pure]> {
  let summary = "compare two references for equality";
  let arguments = (ins AnyType:$lhs, AnyType:$rhs);
  let results = (outs I32:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($lhs) `,` type($rhs)";
}

def Wasm_RefNullOp : Wasm_Op<"ref_null", [Pure]> {
  let summary = "null reference constant";
  let results = (outs AnyType:$result);
  let assemblyFormat = "attr-dict `:` type($result)";
}

def Wasm_RefFuncOp : Wasm_Op<"ref_func", [Pure]> {
  let summary = "function reference constant";
  let arguments = (ins I32Attr:$funcIdx);
  let results = (outs Wasm_FuncRef:$result);
  let assemblyFormat = "$funcIdx attr-dict";
}

def Wasm_RefIsNullOp : Wasm_Op<"ref_is_null", [Pure]> {
  let summary = "check whether a reference is null";
  let arguments = (ins AnyType:$ref);
  let results = (outs I32:$result);
  let assemblyFormat = "$ref attr-dict `:` type($ref)";
}

//===----------------------------------------------------------------------===//
// Calls
//===----------------------------------------------------------------------===//

def Wasm_CallOp : Wasm_Op<"call"> {
  let summary = "direct WebAssembly function call";
  let arguments = (ins Wasm_Mem:$mem, StrAttr:$callee, I32Attr:$funcIdx,
                       Variadic<AnyType>:$args);
  let results = (outs Wasm_Mem:$newMem, Variadic<AnyType>:$results);
  let assemblyFormat = "$callee `(` $mem (`,` $args^)? `)` attr-dict `:` functional-type($args, $results)";
}

def Wasm_CallIndirectOp : Wasm_Op<"call_indirect"> {
  let summary = "indirect call through a funcref table";
  let arguments = (ins Wasm_Mem:$mem, I32:$elemIdx, I32Attr:$typeIdx,
                       I32Attr:$tableIdx, Variadic<AnyType>:$args);
  let results = (outs Wasm_Mem:$newMem, Variadic<AnyType>:$results);
  let assemblyFormat = "$elemIdx `(` $mem (`,` $args^)? `)` attr-dict `:` functional-type($args, $results)";
}

//===----------------------------------------------------------------------===//
// Exact trapping arithmetic, rotates, and float edge cases
//===----------------------------------------------------------------------===//

def Wasm_DivSOp : Wasm_Op<"div_s", [Pure, AllTypesMatch<["lhs", "rhs", "result"]>]> {
  let summary = "signed integer division with Wasm trap on 0 or INT_MIN/-1";
  let arguments = (ins AnySignlessInteger:$lhs, AnySignlessInteger:$rhs);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($result)";
  let hasFolder = 1;
}

def Wasm_DivUOp : Wasm_Op<"div_u", [Pure, AllTypesMatch<["lhs", "rhs", "result"]>]> {
  let summary = "unsigned integer division with Wasm trap on 0";
  let arguments = (ins AnySignlessInteger:$lhs, AnySignlessInteger:$rhs);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($result)";
  let hasFolder = 1;
}

def Wasm_RemSOp : Wasm_Op<"rem_s", [Pure, AllTypesMatch<["lhs", "rhs", "result"]>]> {
  let summary = "signed integer remainder with Wasm semantics (INT_MIN%-1 == 0)";
  let arguments = (ins AnySignlessInteger:$lhs, AnySignlessInteger:$rhs);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($result)";
  let hasFolder = 1;
}

def Wasm_RemUOp : Wasm_Op<"rem_u", [Pure, AllTypesMatch<["lhs", "rhs", "result"]>]> {
  let summary = "unsigned integer remainder with Wasm trap on 0";
  let arguments = (ins AnySignlessInteger:$lhs, AnySignlessInteger:$rhs);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($result)";
  let hasFolder = 1;
}

def Wasm_RotlOp : Wasm_Op<"rotl", [Pure, AllTypesMatch<["lhs", "rhs", "result"]>]> {
  let summary = "bit rotate left (count masked to width)";
  let arguments = (ins AnySignlessInteger:$lhs, AnySignlessInteger:$rhs);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($result)";
  let hasFolder = 1;
}

def Wasm_RotrOp : Wasm_Op<"rotr", [Pure, AllTypesMatch<["lhs", "rhs", "result"]>]> {
  let summary = "bit rotate right (count masked to width)";
  let arguments = (ins AnySignlessInteger:$lhs, AnySignlessInteger:$rhs);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($result)";
  let hasFolder = 1;
}

def Wasm_TruncOp : Wasm_Op<"trunc", [Pure]> {
  let summary = "float-to-int conversion (trapping or saturating)";
  let arguments = (ins AnyFloat:$input, BoolAttr:$isSigned, BoolAttr:$saturating);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat = "$input attr-dict `:` type($input) `to` type($result)";
}

def Wasm_FMinOp : Wasm_Op<"fmin", [Pure, AllTypesMatch<["lhs", "rhs", "result"]>]> {
  let summary = "Wasm IEEE-754 min (NaN-propagating, -0 < +0)";
  let arguments = (ins AnyFloat:$lhs, AnyFloat:$rhs);
  let results = (outs AnyFloat:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($result)";
}

def Wasm_FMaxOp : Wasm_Op<"fmax", [Pure, AllTypesMatch<["lhs", "rhs", "result"]>]> {
  let summary = "Wasm IEEE-754 max (NaN-propagating, -0 < +0)";
  let arguments = (ins AnyFloat:$lhs, AnyFloat:$rhs);
  let results = (outs AnyFloat:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($result)";
}

def Wasm_TrapOp : Wasm_Op<"trap", [Terminator]> {
  let summary = "WebAssembly unreachable / runtime trap";
  let assemblyFormat = "attr-dict";
}

def Wasm_ThrowOp : Wasm_Op<"throw", [Terminator]> {
  let summary = "WebAssembly exception throw";
  let arguments = (ins Wasm_Mem:$mem, I32Attr:$tagIdx, Variadic<AnyType>:$args);
  let assemblyFormat = "$tagIdx `(` $mem (`,` $args^)? `)` attr-dict `:` type($args)";
}

def Wasm_RethrowOp : Wasm_Op<"rethrow", [Terminator]> {
  let summary = "WebAssembly exception rethrow";
  let arguments = (ins Wasm_Mem:$mem, I32Attr:$depth);
  let assemblyFormat = "$depth `(` $mem `)` attr-dict";
}

#endif
