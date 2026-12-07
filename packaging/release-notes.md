Kraftwerk™ 0.2.0 — an MLIR-based lifter and deobfuscator for obfuscated code.

## What's new in 0.2.0

**New front ends**
- **WebAssembly**: decoder, WAT, a `wasm` dialect and SSA lifter with the full opcode set (SIMD, Relaxed SIMD, atomics, exception handling, bulk memory), an interpreter, deobfuscation and VM devirtualization, JavaScript extraction, and a Studio UI; new `kraftwerk-wasm` tool.
- **Java class files and JARs**, lifted end to end through `jir` to Java pseudocode, JNI C and LLVM IR; new `kraftwerk-java` tool, and `.class`/`.jar` files open in Studio.
- **eBPF** (RFC 9669 v1–v4, little- and big-endian, BTF types).

**Deobfuscation and lifting**
- Resolution is much faster on giant functions (about 5.6x), with stack spills tracked across calls, correlated value sets, loop-carried bool/mask jumps and deterministic results.
- More folds: read-only loads over binary/select addresses and byte-table compositions, constant-returning MBA callees, bitmask tables, specialized encrypted-thunk callers.
- AArch64: ARMv8 Crypto Extension (AES, PMULL), SHA-3, arm64e pointer authentication (PAC), FP call returns and d8–d15 preservation.
- AES-NI instruction selection fixed, and MBA simplification no longer blows up on hash functions.
- Pseudo C: saturating arithmetic (`llvm.usub.sat` and friends), `ctlz`/`cttz` and `bitreverse` print as small helpers instead of `UNSUPPORTED(...)`.

**Kraftwerk Studio**
- **Demangle** (Functions pane) now shows C++ names demangled in every view: disassembly, graph, pseudo C, assembly, LLVM IR, headers and status bar. Links, search and renames keep working on the mangled names.
- Function feature tags, Darwin runtime prototypes, clickable calls in the pseudo C, a per-lift snapshot option and a Deobfuscation menu; Pseudo C is the default view.
- HTTPS LLM endpoints for the agent.

**Fixes**
- macOS (Apple Silicon): the 0.1.0 package could not lift anything ("no x86-64 target machine"). Studio now sets up the x86-64 code generator on every host, and every release package must pass a lift smoke test before it is published.

## About Kraftwerk

**Lifting**: x86-64, i386, AArch64, ARMv7 and eBPF machine code (ELF, PE, Mach-O) to the `mach` dialect, LLVM IR, pseudo C and recompiled assembly, differentially tested against Unicorn and real hardware; Android DEX/APK and Java class files/JARs to typed Java SSA (`jir`) and Java; WebAssembly to the `wasm` dialect; JavaScript and inline HTML `<script>` blocks to the `js` dialect and deobfuscated JavaScript.

**Deobfuscation**: exact resolution of jump tables and computed jumps, opaque predicates, MBA simplification (SiMBA++), DEX string decryption and control-flow un-flattening, JavaScript deobfuscation (string arrays/base64/RC4, proxy objects, control-flow unflattening, `eval`/`Function`/JSFuck unpacking, anti-debug guards, int32 MBA and Z3 opaque predicates), native and JavaScript VM devirtualization (`vm` dialect), and CVE fix matching with Z3.

**Kraftwerk Studio**: a local web UI (`kraftwerk-server BINARY`, then http://127.0.0.1:8765) with disassembly, graph, hex, xrefs, synced output views, DEX/APK and JavaScript sessions, background lifts, a project database and a local LLM agent.

Packages: `linux-x64` (glibc 2.35+, Ubuntu 22.04 or later), `windows-x64` (Windows 10+), and `macos-arm64` (Apple Silicon, macOS 14+). See README.txt inside. Checksums in SHA256SUMS.txt.

Release builds leave out the CPU emulator (Unicorn, GPL-2.0-only): the emulate tool and PE loader emulation are not available; build from source with `--unicorn` for them.

Build it yourself: `scripts/build.sh --package` (Linux / macOS) or `scripts\build.ps1 -Package` (Windows).

This is a pre-release: expect rough edges.
