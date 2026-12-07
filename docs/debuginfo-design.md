# Debug info: PDB and DWARF (plan)

Status: phases 1-6 done (2026-12-07). Read
`docs/HANDOVER.md`, then `docs/types-design.md` (Phase 7: overlays, applied
types), then this. What was built differs from the plan below in a few
places; see the "Phase N as built" sections.

## Goal

When a binary comes with debug info, use it the way Phase 7 uses the
user's types:
- function names and starts, global names;
- types: structs, unions, enums, typedefs, function types;
- prototypes of the binary's own functions;
- types and names of globals and stack variables;
- source lines (later phase).

The user's own types and names still win over debug info.

PE: the PDB the CodeView record names is **offered, not loaded silently**.
Studio asks once per project, and debug info can also be loaded later at
any time. ELF and Mach-O: DWARF in the file, or in a local debug file that
provably belongs to it (build id or UUID), is **loaded automatically**.
Anything that needs the network is opt-in.

## What exists to build on

- **The overlay** (`TypeLibrary::overlay`, `setTypeLibraryFor`,
  `Session::rebuildUserTypes` in `lib/Service/SessionTypes.cpp`):
  - a library of extra lines over a base library, registered under its
    own name and routed to the session's images;
  - "applied" entries (`func:ADDR`, `global:ADDR`, `local:FUNC:OFF`) that
    `PrototypeDB::functionAt` / `appliedGlobals` / `appliedLocals` serve;
  - `ownPrototype` in `LiftPipeline.cpp` prefers `functionAt`;
  - `nameStructArgs` turns record globals and locals into named objects.

  Debug info becomes **one more layer**: platform ← debug ← user.
- **`libraryLine`** (`CDecl.h`) writes a library line with the key order
  the loader needs. `parseCTypeName` / `parseCFunction` exist for C text.
- **`lib/Service/DebugTypes.cpp`** (the CVE matcher's field layouts)
  already finds DWARF in the binary, or a separate file through
  `.note.gnu.build-id` under `/usr/lib/debug/.build-id/xx/rest.debug`. Its
  lookup moves into the shared locator below and DebugTypes uses that.
- **`registerBtfTypes`** (`Prototypes.cpp`) is an older, global way to add
  records and prototypes (eBPF BTF). Don't copy it: it is process-global,
  not per project.
- **LLVM 23.1.6** builds `DebugInfoPDB` (native reader, no DIA),
  `DebugInfoCodeView`, `DebugInfoMSF`, `DebugInfoDWARF`, `Debuginfod`
  and `Symbolize`. `lib/Service` links `DebugInfoDWARF` already; add
  `DebugInfoPDB DebugInfoCodeView DebugInfoMSF` to
  `LLVM_LINK_COMPONENTS` in `lib/Service/CMakeLists.txt`.
- **Test inputs build locally** (checked):
  - PE + PDB:
    ```
    clang --target=x86_64-pc-windows-msvc -O1 -g -gcodeview -c x.c -o x.obj
    lld-link /nologo /debug /entry:mainCRTStartup /subsystem:console /nodefaultlib x.obj /out:x.exe /pdb:x.pdb
    ```
    The exe gets an RSDS record (GUID, age, absolute PDB path), and
    `llvm-pdbutil dump --types` shows the records.
  - ELF with split DWARF:
    ```
    clang -g ... -o x.so
    llvm-objcopy --only-keep-debug x.so x.debug
    llvm-objcopy --strip-debug --add-gnu-debuglink=x.debug x.so x-stripped.so
    ```
    It keeps the build id.

## Architecture

```
lib/Service/DebugInfo/
  Locate.cpp      where debug info is (PE: RSDS; ELF: sections, build id,
                  debuglink; Mach-O: dSYM by UUID), with match checks
  PdbImport.cpp   PDB -> DebugImport (LLVM native PDB reader)
  DwarfImport.cpp DWARF -> DebugImport (DWARFContext)
  Import.cpp      DebugImport -> type library lines; shared type conversion
include/kraftwerk/Service/DebugInfo.h
```

**The import result.** The format is independent of PDB or DWARF and
cacheable:

```cpp
struct DebugImport {
  std::string source;       // "pdb: C:\...\x.pdb", "DWARF: /usr/lib/debug/.build-id/..."
  std::string identity;     // PDB GUID+age, build id, UUID (what the cache is keyed by)
  std::string entries;      // type library lines: types, consts, func, applied
  struct Symbol { uint64_t addr, size; std::string name; bool isFunction; };
  std::vector<Symbol> symbols;   // functions and globals (names, starts, extents)
  struct Line { uint64_t addr; uint32_t file, line; };
  std::vector<Line> lines;       // later phase
  std::vector<std::string> files;
  std::vector<std::string> warnings;  // unconvertible types, skipped records
};
std::optional<DebugImport> importDebugInfo(const DebugLocation &, const BinaryImage &, std::string &error);
```

**Layering.**
- `Session` gains a debug layer:
  - `TypeLibrary::overlay(import.entries, platform, PLATFORM+debug.N)`,
    registered with `TypeLibrary::add`;
  - `rebuildUserTypes` uses the debug library (if loaded) as the user
    overlay's base instead of the platform library.
- The applied entries of the debug layer are found because overlay lookups
  fall through the chain (`entry()` checks own, then base). A user's
  `func:ADDR` shadows the debug one.
- `PrototypeDB::functionAt` and the applied-variable accessors check
  `lib->baseLibrary()` today to mean "is an overlay". Keep that meaning,
  but note a two-level chain.
- `names(Applied, prefix)` merges levels: `appliedVars` must take the
  topmost entry per key. It does already, because `entry()` resolves from
  the top.
- **Origin of an entry.** Add `TypeLibrary::origin(Kind, name)` →
  `"user" | "debug" | "platform"`, walking the chain. Use it for:
  - the Types pane marks (`user`, `debug`);
  - `makeSelfContained(userOnly)`: define everything not from the
    platform library, debug types included, since they have no headers
    either. Rename the flag to `nonPlatformOnly`.

**Names and function starts.**
- `Session::nameAt` / `displayName` resolve in this order: user name >
  debug symbol > image symbol > `sub_`.
- `buildFunctions` adds the debug function starts, with their extents,
  like `user_functions`. PDB procedure lengths and DWARF
  `low_pc`/`high_pc` give exact extents, which helps stripped,
  `.pdata`-less or thunk-heavy code.
- Debug names do **not** go into the `names` table: unloading must undo
  them, and renames by the user stay separate.
- C++ names: use the linkage or decorated name as the symbol when there
  is one (the demangler and prototype-from-mangling keep working); the
  pretty name is for display only. The existing demangled-name view
  handles both.

**Persistence and cost.**
- Project database:
  - extra `debug_info`:
    `{state: "loaded"|"declined"|"none", kind, path, identity}`;
  - new table `debug_import(identity TEXT PRIMARY KEY, json BLOB)` caches
    the converted `DebugImport`. Converting a 100 MB PDB takes seconds;
    reopening the project should not. Drop the cache when the identity no
    longer matches the file.
- Loading or unloading clears stored lifts and summaries, like
  `setUserTypes`.
- Bump `kLiftFormat` once when this lands.
- Scale (Qt5Core-sized PDBs: ~100k symbols, ~50k types):
  - The overlay indexes lines lazily per entry, as the 12 MiB
    windows-x64 library already does.
  - Convert all named UDTs, enums and typedefs; skip duplicate forward
    references.
  - Convert procedure prototypes only for functions inside the image.
  - Skip names with characters the loader can't index (`"` or `\`); count
    them in `warnings`.

## PE: PDB

**Locating** (`Locate.cpp`, PE):
- Read the debug directory for IMAGE_DEBUG_TYPE_CODEVIEW with an RSDS
  record: GUID, age and PDB path. COFF exposes it via
  `COFFObjectFile::getDebugPDBInfo`; check how `BinaryImage` loads PE (it
  may not keep the `COFFObjectFile`) and add
  `BinaryImage::pdbReference() -> {path, guid, age}` at load.
- Candidates, in order:
  1. the path in the record (absolute, or relative to the binary);
  2. `<binary dir>/<pdb basename>`;
  3. `<binary dir>/<binary stem>.pdb`;
  4. local symbol stores from `_NT_SYMBOL_PATH`, or a configured
     directory: `DIR/<name>.pdb/<GUID><age>/<name>.pdb` (the symsrv
     layout). Read local directories only.
- **Match check:** open the PDB (`pdb::PDBFile` via `NativeSession`) and
  compare the PDB Info Stream GUID and age with the RSDS values.
  - A mismatch is reported ("built from another build"). It can be loaded
    anyway with `force`, with a warning, because types are often still
    right while addresses are not.
- **Symbol server download** (msdl.microsoft.com or a company server):
  later and opt-in only. It is a network fetch: off by default, enabled in
  settings with an explicit server URL. Store into the local symbol store
  layout. Leave it out of the first cut.

**Importing** (`PdbImport.cpp`, LLVM native reader):
- **Section map:** the DBI stream's section headers map segment:offset to
  RVA, then add the image base.
- **Publics** (`PublicsStream` + symbol records `S_PUB32`): names of
  functions and data. Decorated names are kept as symbols.
- **Modules** (`DbiStream` modules → `ModuleDebugStreamRef`):
  - `S_GPROC32` / `S_LPROC32` (start, length, type index, name);
  - `S_GDATA32` / `S_LDATA32` (globals: type index, name);
  - inside procedures, `S_FRAMEPROC` (frame size, flags) and locals
    `S_REGREL32` (register-relative: RSP or RBP on x64, ESP or EBP on x86)
    and `S_BPREL32` (x86 EBP-relative).
  - Later phase: `S_LOCAL` + `S_DEFRANGE_*` (optimized code, ranges).
- **Types (TPI):** walk with `LazyRandomTypeCollection` / `TypeVisitor`.
  - `LF_STRUCTURE` / `LF_CLASS` / `LF_UNION` with `LF_FIELDLIST`
    (`LF_MEMBER` with offsets; `LF_BITFIELD`). Skip forward references
    and use the definition by name. Base classes become a member named
    after the base at its offset; no vtables or methods.
  - `LF_ENUM` (`LF_ENUMERATE`), `LF_POINTER`, `LF_MODIFIER` (const),
    `LF_ARRAY` (total size → `n`), `LF_PROCEDURE` / `LF_MFUNCTION` +
    `LF_ARGLIST`.
  - Simple types (`T_INT4`, `T_64PUCHAR`, ...) map to the library's
    builtin names.
  - Unnamed records (`<unnamed-tag>`, `<anonymous-...>`) become inline
    record expressions, which format v2 allows.
- **Prototypes:**
  - an `S_GPROC32`'s `LF_PROCEDURE` gives the ret and parameter types;
  - parameter names come from the `S_REGREL32` children marked as
    parameters (or `S_LOCAL` with the param flag);
  - written as `applied func:ADDR {func: {name, params, ret, variadic}}`;
  - `LF_MFUNCTION` with a `this`: the first parameter is `this`. The
    convention follows `hasThis`, as the mangling path does.
- **Globals:** `applied global:ADDR {type, var}`. For non-record globals,
  see the open point below.
- **Stack variables:**
  - `applied local:FUNC:OFF {type, var}`, with OFF relative to the
    **entry stack pointer** (the key Phase 7 uses);
  - x64: `S_REGREL32` on RSP is relative to RSP **after the prolog**, so
    entry-relative = `off - (frame allocation + pushed registers + 8 for
    the return address)`. Take the prolog size from the function's unwind
    info (`.pdata` / `UNWIND_INFO`: `UWOP_ALLOC_*`, `UWOP_PUSH_NONVOL`),
    which BinaryImage reads already for function starts, not from
    `S_FRAMEPROC` alone;
  - RBP-relative: the unwind info's frame register and offset give RBP in
    terms of the entry RSP;
  - x86 EBP frames: entry-relative = `off - 4 - 4` (saved EBP and return
    address) for the standard `push ebp; mov ebp, esp`; check the prolog
    bytes and skip the variable when it isn't standard.
  - Verify by lifting the test function: the pseudo C shows typed stack
    objects with `(local_N)`, which must match.

## ELF (and Mach-O): DWARF

**What's best:** DWARF that is in the file, or in a debug file that
provably belongs to it, carries no risk, so it is loaded **without
asking**. The user sees it, and can unload it, in the status bar and the
Debug info dialog. Nothing is fetched from the network unless the user
enables it.

**Locating** (`Locate.cpp`, ELF / Mach-O). Use the first that matches:
1. `.debug_info` in the binary (also `.zdebug_*` / SHF_COMPRESSED:
   `DWARFContext` handles compressed sections).
2. Build id (`.note.gnu.build-id`): `/usr/lib/debug/.build-id/xx/rest.debug`,
   and the same under a configured debug directory; the debuginfod
   client cache `$XDG_CACHE_HOME/debuginfod_client/<buildid>/debuginfo`
   (local cache only).
3. `.gnu_debuglink` (name + CRC32): `<dir>/name`, `<dir>/.debug/name`,
   `/usr/lib/debug/<dir>/name`. Accept only if the CRC32 of the file
   matches.
4. DWARF 5 split units (`.dwo` / `.dwp` beside the binary): later phase.
5. Mach-O: `X.dSYM/Contents/Resources/DWARF/X` beside the binary, with
   an `LC_UUID` match (this repo opens Mach-O since session 11).
6. debuginfod over the network (`llvm::getCachedOrDownloadDebuginfo`,
   `DEBUGINFOD_URLS`): opt-in setting, off by default. When enabled,
   Studio asks before the first download per binary.

**Importing** (`DwarfImport.cpp`, `DWARFContext`):
- **Functions:** `DW_TAG_subprogram` with `DW_AT_low_pc`/`high_pc`
  (start, extent), `DW_AT_linkage_name` (the symbol; mangled C++) or
  `DW_AT_name`, `DW_AT_type`, children `DW_TAG_formal_parameter` (names,
  types), `DW_AT_prototyped`, `DW_TAG_unspecified_parameters`
  (variadic).
  - Declarations (`DW_AT_declaration`) and abstract origins: follow
    `DW_AT_specification` / `DW_AT_abstract_origin` for names and types.
  - Inlined copies (`DW_TAG_inlined_subroutine`) are not functions.
- **Globals:** `DW_TAG_variable` with `DW_AT_location` `DW_OP_addr`
  (or `DW_OP_addrx`).
- **Stack variables:** `DW_TAG_variable` in a subprogram with a single
  `DW_OP_fbreg N` location, and the subprogram's `DW_AT_frame_base`:
  - `DW_OP_call_frame_cfa` (clang and gcc default on x86-64 and AArch64):
    entry-relative = `N + CFA offset at entry` (x86-64: CFA = entry RSP +
    8, so OFF = N + 8; AArch64 and ARM: CFA = entry SP, so OFF = N; i386:
    + 4);
  - `DW_OP_breg6 (rbp)` / `DW_OP_reg6`: needs RBP in terms of the entry
    SP. Take it from `.eh_frame` / `.debug_frame` CFI at the function's
    body (`DWARFContext::getEHFrame`, rows after the prolog). Skip if
    not found;
  - location lists (optimized code): skip in the first cut (no single
    stack home).
- **Types:** base types (by `DW_AT_encoding` + size → library builtins),
  `structure_type` / `class_type` / `union_type` (`DW_TAG_member`
  `DW_AT_data_member_location`, `DW_AT_data_bit_offset` or the DWARF 2-4
  bit offset, `DW_AT_bit_size`; `DW_TAG_inheritance` → a base member),
  `enumeration_type`, `typedef`, `pointer_type` / `reference_type`,
  `const_type`, `volatile_type` (dropped), `array_type` + `subrange_type`
  (`count` or `upper_bound + 1`, multi-dimensional), `subroutine_type`.
  - Declarations resolve to the definition by name, as `DebugTypes.cpp`'s
    `definition()` does.
  - Names: C tags as `struct X`; C++ qualified names (`ns::X`) from
    `DW_TAG_namespace` parents; templates keep their `DW_AT_name`.

## User interface

**PE with a PDB reference:**
- `sessionJson` gains:
  ```
  debugInfo: {kind: "pdb", name, guid, age, state, found: [{path, matches}], source?}
  ```
  `state` is one of `available`, `missing`, `loaded`, `declined`, `none`.
- **On open:** if `state` is `available` (a matching file was found) or
  `missing` (the binary names a PDB that wasn't found), and the project
  has no stored decision, Studio opens a **Debug info** dialog:
  - "x.exe was built with debug info: x.pdb (GUID …, age 1).";
  - found: [Load] [Not now] [Choose file…];
  - missing: [Choose file…] [Not now], plus where it looked.
  
  "Not now" stores `declined`, so no further prompts for this project.
  The decision is per project, not per session.
- **Load later:**
  - the status bar shows "PDB: not loaded" (or "PDB: x.pdb"); clicking it
    opens the same dialog;
  - a toolbar or menu entry "Debug info…" also opens it, at any time:
    status, Load / Unload / Reload, Choose file (a server-side path, like
    the Open dialog; a recent list).
  - Deep link `?dialog=debuginfo`.
- Loading runs as a **server job** (progress, like lifts): big PDBs take
  seconds. Then: refresh names and functions, bump `typesVersion`, re-lift
  the shown function. The same steps as `userTypesChanged`, plus
  functions.

**ELF / Mach-O:** loaded automatically on open, through the same job
when it's big.
- The status bar shows "DWARF: in binary" or "DWARF: /usr/lib/debug/…".
- The dialog offers Unload, Choose file (a debug file for a binary whose
  file lives elsewhere; checked by build id or UUID, `force` to override)
  and, if enabled in settings, "Fetch from debuginfod".

**Types pane:** entries from debug info are marked `debug`. The library
selector shows "windows-x64 + debug info (+ project types)".

**Agent tools:**
- `debug_info` (status: where, what was imported, counts, warnings);
- `load_debug_info {path?, force?}` and `unload_debug_info`.

The agent can't silently load a PDB the user declined: `load_debug_info`
without a path, after `declined`, answers that the user declined and how
to load it. An explicit request by the user through the agent is fine.

**CLI:**
- `kraftwerk-server BINARY --debug-info=auto|ask|off`. The default is
  `ask`: Studio prompts for PDBs, and DWARF loads.
- `--pdb=PATH` / `--debug-file=PATH`.
- In `--tool` / `--survey` runs, `ask` means a PDB is not loaded (no
  one to ask) and DWARF is loaded. Tests pass `--debug-info=auto` or
  `--pdb=`.

**API:**
- `GET /api/debuginfo` (status + candidates);
- `POST /api/debuginfo/load {path?, force?}` (returns a job id);
- `POST /api/debuginfo/unload`;
- `POST /api/debuginfo/decline`.

## Phases

1. **Locate + status, no import.**
   - `BinaryImage::pdbReference`, build id, debuglink, dSYM;
   - candidate search and match checks;
   - `sessionJson.debugInfo`, `/api/debuginfo`, the dialog with Load
     disabled.
   - Test: an RSDS exe reports its PDB path, GUID and age and finds a PDB
     beside it; a mismatched PDB is reported; a stripped ELF finds its
     debuglink file (CRC checked) and its build id file under a debug
     dir passed by option (no `/usr/lib/debug` in tests).
2. **Names and function starts** from PDB publics and procedures, and
   from DWARF subprograms. Session name resolution order, `buildFunctions`
   starts, unload.
   - Test: a stripped-of-symbols PE (lld-link without exports) gets
     `check` named from the PDB; `list_functions` shows it with its
     extent.
3. **Types and prototypes.** The conversion to library lines; the debug
   overlay layer under the user overlay; origin marks; self-contained
   output defining debug types.
   - Test: `check(struct config *c, int i)` from both PDB and DWARF; the
     pseudo C shows `c->name[i & 0xf]`; `lookup_type config` from debug
     info; user types still win over debug types.
4. **Globals and stack variables.** Applied entries; the PDB prolog maths
   from unwind info; DWARF fbreg / CFA.
   - Test: `g_cfg.flags` and a local `struct config local` show as typed
     objects at the right `local_N` on x64 PE, x86 PE (EBP), x86-64 ELF
     and AArch64 ELF.
5. **Caching and scale.** The `debug_import` table, jobs with progress,
   and a big real PDB (Qt5Core's, if available locally) for timing.
6. **Later:** source lines (C13 line tables, `.debug_line`) as
   disassembly comments and `file:line` in the pseudo C gutter; optimized
   locals (`S_DEFRANGE`, location lists); `.dwo` / `.dwp`; symbol server
   and debuginfod downloads (opt-in); Mach-O dSYM if not done in phase 1.

## Phase 1 as built (2026-12-07)

- `include/kraftwerk/Service/DebugInfo.h`, `lib/Service/DebugInfo/Locate.cpp`:
  `locateDebugInfo(path, LocateOptions)` → `DebugLocation` (kind, the RSDS
  record or build id / debuglink + CRC / UUID, `inBinary`, every
  candidate looked at with `exists`, `matches` and a `note`, the first
  match, `identity()`), `checkDebugFile` for one file, `pdbStoreKey`.
- **Deviation:** the locator reads the file itself (llvm::object) instead
  of a `BinaryImage::pdbReference()`; it runs once on open and BinaryImage
  stays as it was. For a universal Mach-O file a dSYM matches if any
  slice's UUID does.
- PDB match: GUID from the PDB info stream, age from the DBI stream (the
  info stream's can be ahead), through `pdb::NativeSession`. Candidates:
  the record's path (skipped when it is a Windows drive path), its file
  name beside the binary, `<stem>.pdb`, then the symbol stores
  (`--symbol-store`, `_NT_SYMBOL_PATH`'s local directories).
- DWARF debug files: build id compare when both have one, else the
  debuglink CRC32; a match also needs `.debug_info` in the file. Order:
  build id under the debug dirs (`--debug-dir`, `/usr/lib/debug`), the
  debuginfod client cache, then the debuglink places.
- `DebugTypes.cpp` (the CVE matcher) uses the locator.
- `Session`: `setDebugOptions` (process-wide, from the server's flags),
  `debugLocation`, `debugState` (`none`, `off`, `available`, `missing`,
  `declined`), `declineDebugInfo` (extra `debug_info`
  `{"state":"declined"}`), `relocateDebugInfo(file)`
  (`lib/Service/SessionDebug.cpp`).
- Server flags: `--debug-info=auto|ask|off`, `--pdb`, `--debug-file`,
  `--debug-dir` and `--symbol-store` (repeatable), and
  `--no-system-debug-paths` (tests: no `/usr/lib/debug`, debuginfod cache
  or `_NT_SYMBOL_PATH`).
- API: `sessionJson.debugInfo` and `GET /api/debuginfo`
  (`{kind, state, found: [{path, exists, matches, note}], source, name,
  path, guid, age | inBinary, buildId, debugLink, uuid, identity}`);
  `GET /api/debuginfo?path=FILE` checks one file; `POST
  /api/debuginfo/decline`; `POST /api/debuginfo/load` answers 501 until
  phase 2.
- Agent tool `debug_info` (status text; `path` checks a file).
- Studio: `DebugInfoDialog.tsx` (summary, where it looked, Choose file +
  Check, Not now; Load disabled), opened on load for a PE whose PDB is
  `available` or `missing`, from the status bar entry ("PDB: not
  loaded", "DWARF: not found"), the toolbar's "Debug info…" and
  `?dialog=debuginfo`.
- Tests: `test/Service/debuginfo-locate.test` (PE: record, GUID against
  llvm-pdbutil, another build's PDB, `--pdb`, `/pdbaltpath` beside the
  binary, a symbol store; ELF: in the file, debuglink, build id under
  `--debug-dir`, CRC without build id, another build, none) and
  `debuginfo-macho.test` (dSYM by UUID; needs `dsymutil`, a new lit
  feature). Input: `test/Inputs/debuginfo.c` (`-DVARIANT` makes another
  build).

## Phase 2 as built (2026-12-07)

- `DebugImport` (`DebugInfo.h`; symbols, warnings, `entries` still empty)
  from `importDebugInfo(loc, path, image, error)`:
  - `DebugInfo/PdbImport.cpp`: section map from the DBI section headers
    (segment:offset → image base + RVA); procedures (`S_GPROC32`,
    `S_LPROC32` and the `_ID` forms) and `S_LDATA32` from the module
    streams; `S_GDATA32` from the **symbol record stream** (linkers keep
    global data there, not in the modules); `S_PUB32` publics. A
    procedure or global takes its public's name when that is a decorated
    C++ name (`?f@...`); C decorations (`_check`, `_f@8`) are not used.
    Publics with no procedure or data record are added as they are.
  - `DebugInfo/DwarfImport.cpp`: subprogram definitions with
    `low_pc`/`high_pc` (linkage name, else name; `getLinkageName` /
    `getShortName` follow specification and abstract origin), variables
    with a single `DW_OP_addr` / `DW_OP_addrx` location (size from the
    type). The slice of a universal dSYM for the image's architecture.
    **Relocatable objects are refused** (their DWARF addresses are section
    offsets; the eBPF objects are ET_REL).
  - `DebugInfo/Import.cpp`: symbols outside the image are dropped (a
    warning counts them); one symbol per address, functions first.
- `Session` (`SessionDebug.cpp`): `loadDebugInfo(path, force, remember)`,
  `unloadDebugInfo(remember)`, `debugImport`, `debugSymbolAt`,
  `debugError` (why the last load failed; shown by `debug_info` and the
  dialog). The debug layer is a separate map, not the `names` table:
  `nameAt` is user name > debug symbol > image symbol > import, and
  `addressOf` looks up debug names after user names. `buildFunctions`
  adds the debug function starts and uses their sizes as extents.
  Loading or unloading drops stored lifts and summaries and rebuilds the
  function and xref indexes.
- On open (`autoLoadDebug`): `--pdb` / `--debug-file` load that file;
  `off` or a stored "declined" load nothing; a stored "loaded"
  (`{"state":"loaded","path","force"}`, written by explicit loads) loads
  again; otherwise a matching DWARF file loads, and a PDB only with
  `--debug-info=auto`. Unload stores "declined".
- Agent tools `load_debug_info {path?, force?, user_asked?}` (after
  "declined" it refuses unless `path` or `user_asked`) and
  `unload_debug_info`; `debug_info` adds the loaded source, counts and
  warnings.
- API: `POST /api/debuginfo/load {path?, force?}` (synchronous for now;
  a job in phase 5), `POST /api/debuginfo/unload`; `debugInfo.loaded`
  `{source, path, functions, globals, warnings}` and `debugInfo.error`.
- Studio: Load, Reload, Unload; Check then "Load this file" or "Load
  anyway" (force); the status bar shows "PDB: x.pdb"; afterwards the same
  refresh as `userTypesChanged`.
- Test: `test/Service/debuginfo-names.test` (PE without symbols named from
  the PDB with the procedures' code sizes as extents; kept across opens;
  user names win; unload and "declined"; another build refused, then
  forced; an ELF stripped of all symbols and exports, which knows no
  function without DWARF, named from its debuglink file), and the dSYM
  case in `debuginfo-macho.test`.
- Not done yet: the Functions pane does not tag where a name came from;
  data references into a global (`[g_cfg+0xb]`) still show as
  `loc_ADDR` (only exact starts are named).

## Phase 3 as built (2026-12-07)

- `DebugInfo/TypeSink.h` (in `Import.cpp`): the lines of the debug layer,
  shared by both readers. A named type the **platform library defines is
  not redefined** (its headers, constant sets and #includes stay; only an
  `opaque` platform declaration is replaced). Builtins map to the
  platform's names by class, sign and size (`long` stays `long` on
  Windows); missing ones (`_Bool` on Linux) are added as builtin lines.
  Names with `"`, `\` or newlines are skipped and counted.
- DWARF (`DwarfTypes` in `DwarfImport.cpp`): base types, pointers and
  references, const (volatile, restrict, atomic dropped), typedefs,
  structs / classes / unions (members, DWARF 4-5 `data_bit_offset` and
  DWARF 2-3 `bit_offset`, `DW_OP_plus_uconst` locations, inheritance as a
  member named after the base, static members skipped, align from
  `DW_AT_alignment` or the members), enums, multi-dimensional arrays,
  subroutine types; C++ names qualified through namespace and class
  parents; declarations resolved to the definition by (kind, qualified
  name). Prototypes for subprograms in the image: parameters from the
  DIE or its abstract origin / specification, unspecified parameters →
  variadic. Every named type is converted, used or not.
- PDB (`PdbTypes` in `PdbImport.cpp`): simple types (`T_INT4`,
  `T_64PUCHAR`, `wchar_t`, `HRESULT` through the platform typedef),
  `LF_POINTER` (pointers to members → `void *`), `LF_MODIFIER` (const),
  `LF_ARRAY` (total size / element size), `LF_PROCEDURE`,
  `LF_MFUNCTION` (this first), `LF_STRUCTURE` / `LF_CLASS` /
  `LF_UNION` (forward references through `findFullDeclForForwardRef`;
  `LF_BITFIELD`; base classes), `LF_ENUM` (values signed by the
  underlying type). Typedefs from `S_UDT` (global and module streams)
  unless they only repeat the record's name. Prototypes: the procedure's
  type (through the IPI `LF_FUNC_ID` for the `_ID` forms); parameter
  names from `S_LOCAL` with the parameter flag, else from the first
  `S_REGREL32` / `S_BPREL32` whose types line up with the arguments.
- **CodeView limits seen:** clang emits no `S_UDT` for a typedef only used
  in a parameter (`config_t` comes out as `struct config`), and an
  anonymous union's members are listed in the enclosing struct.
- Layering (`SessionTypes.cpp`): `setDebugLibrary` registers
  `PLATFORM+debug.N`; `rebuildUserTypes` parses the user's declarations
  over it and names the user overlay `PLATFORM+debug.N+user.M`; with no
  user types the images are routed to the debug overlay. Prototypes,
  applied variables and typed calls see the chain through the existing
  overlay lookups.
- `TypeLibrary::origin(kind, name)` → `user` / `debug` / `platform` (by
  the last part of the owning overlay's name) and `platformBase()`. Used
  by the Types pane (`debug` mark, "linux-x64 + debug info + project
  types"), `Prototype::source` of applied prototypes, and
  `makeSelfContained(..., nonPlatformOnly)`, which defines user and debug
  types after the #includes under "// types from debug info" (or "the
  project's types and types from debug info").
- Fixed on the way: a function with an applied prototype but no symbol
  crashed `rewriteStateCalls` (also reachable with Phase 7's
  `apply_type` on stripped code); `lookup_type` printed `enum enum X` and
  a record reached through a typedef under the typedef's name.
- `kLiftFormat` 6.
- Test: `test/Service/debuginfo-types.test` (check's prototype and fields
  from PDB and DWARF; enum with a negative value, bit-fields, the
  anonymous union, a const pointer parameter, the typedef from DWARF;
  `lookup_type`; user declarations and a user prototype win; unload).
- Open: the printer names the last union member at an offset (`p->f` for
  an int load of `p->i`); choosing by the access's type needs the type at
  the `fieldAt` call sites. C++ classes (methods, `this`, templates) are
  converted but not tested yet.

## Phase 4 as built (2026-12-07)

- Globals: `applied global:ADDR {type, var}` from DWARF `DW_OP_addr` /
  `addrx` variables and from PDB `S_GDATA32` / `S_LDATA32` (modules and
  the symbol record stream).
- Stack variables: `applied local:FUNC:-OFF {type, var}`, OFF from the
  entry stack pointer (pointing at the return address), parameters and
  anything at or above the return address skipped.
  - DWARF: a single `DW_OP_fbreg N` (frame base `DW_OP_call_frame_cfa`,
    `DW_OP_regN` or `DW_OP_bregN`) or `DW_OP_bregN`. CFA = entry SP +
    8 (x86-64), + 4 (i386), + 0 (AArch64, ARM); a register R comes from
    the FDE rows "CFA = R + k" (the largest k: the body's), so
    R = entry + bias - k. CFI from the debug file, else the binary's
    `.eh_frame` (`importDebugInfo` takes the binary's path). Location
    lists are skipped (no single home); counted in a warning when the
    base register has no CFI row.
  - PDB: `S_REGREL32`, `S_BPREL32`, and `S_LOCAL` followed by
    `S_DEFRANGE_FRAMEPOINTER_REL(_FULL_SCOPE)` / `S_DEFRANGE_REGISTER_REL`
    (all ranges the same home; any register range drops it); inline site
    locals skipped. x64: RSP and RBP from the procedure's `UNWIND_INFO`
    (`BinaryImage::unwindInfoFor`; pushes, `ALLOC_*`, `SET_FPREG`),
    a leaf without unwind info and an empty `S_FRAMEPROC` has RSP at
    entry. x86: `VFRAME` (clang without a frame pointer) is ESP on entry;
    EBP after a standard `push ebp; mov ebp, esp` is entry - 4; ESP
    without VFRAME is not followed (warning).
- Non-record applied types (the handover todo; also `apply_type`):
  - globals: a load or store of the whole variable prints its name
    (`g_count`), or `*(TYPE *)ADDR` without one;
  - stack scalars with a name become objects in `nameStructArgs`
    (`kraftwerk.scalar` = type, size on the slot's address): declared as
    `int n;  // at stack + 0xffac (local_c)`, their address `&n`, whole
    accesses `n`; a slot the printer already made a local takes the type
    and name instead (`ApplyDeclaredLocals`, rare after promotion).
- Fixed on the way: the printer named slots `local_N` from the x86-64
  entry SP on every architecture; LiftPipeline now passes its own
  (`kraftwerk.entry_sp`), so i386 and AArch64 `local_N` match what
  `apply_type` places. A platform without an embedded library
  (linux-arm64, macOS) gets a builtins-only base ("PLATFORM-builtins")
  for the debug and user overlays: AArch64 ELF now gets debug types and
  prototypes at all.
- Test: `test/Service/debuginfo-vars.test` (x64 PE, x86 PE with and
  without a frame pointer, x86-64 ELF, AArch64 ELF; user applied types
  win; `apply_type` int global and stack int without debug info;
  `test/Inputs/apply-local.py` reads the local_N from a listing).
- Open: the i386 C view keeps stack addresses as 32-bit integers, so
  `&local` and record elements at variable indexes stay arithmetic there;
  a constant address stored into a pointer variable prints as a number
  (`p = 0x3528`, not `g_cfg.name`).

## Phase 5 as built (2026-12-07)

- Cache: table `debug_import(identity TEXT PRIMARY KEY, key TEXT, json
  BLOB)`, one row per identity (`DebugImport::toJson` / `fromJson`). The
  key is the debug file's path and stamp (size, mtime), the binary's
  stamp, the Kraftwerk version, `kDebugImportFormat` (1; bump when the
  converters change their output) and whether it was forced; a different
  key converts again and replaces the row. `DebugImport::cached` marks a
  cached load ("(from the project's cache)" in `debug_info`, `cached` in
  `debugInfo.loaded`).
- Stored lifts and summaries are cleared only when the loaded debug info
  changes: extra `debug_lifts` holds the key they were made with ("" for
  none), so reopening a project keeps its lifts (before, every open with
  debug info cleared them).
- Progress: `DebugProgress` (phase, done/total, cancel) through
  `importDebugInfo`; phases reading, symbols, modules (PDB module
  streams), functions and types (DWARF units), types (TPI records),
  caching, indexing. Cancelling returns the error "cancelled" and leaves
  nothing loaded.
- Server job: `POST /api/debuginfo/load {path?, force?}` returns
  `{job: true}` (a running load of the same session is joined);
  `GET /api/debuginfo/job` gives `{done: false, phase, current, total,
  elapsed}` and then `{done: true, error?, debugInfo}`;
  `DELETE /api/debuginfo/job` cancels. Studio's dialog polls it, shows
  the phase and counts and has Cancel. The agent tools and the automatic
  load on open stay synchronous (cached reopen: fractions of a second).
- Scale, measured on a generated program (20 files, 50k records with
  typedefs, 12.5k enums, 100k functions with a stack record each, 2k
  globals; no third-party input): PE + 50 MB PDB: 1.7 s cold, 0.18 s
  cached reopen, about 790 MB peak while converting; ELF with 34 MB of
  DWARF: 1.6 s cold (10.7 s before the CFI lookup was indexed: it
  scanned every FDE per function), 0.24 s cached, about 880 MB peak.
  Listing a function, a type lookup and a lift with it loaded: 0.2-0.6 s.
- Fixed on the way: `lookup_type` printed array and pointer fields as
  `int [5] f3` / `struct s *  p`; now C declarators (`RecordType::text`).
- Test: `test/Service/debuginfo-cache.test` (PDB and DWARF: converted,
  then cached; a touched PDB is converted again). The job API was
  checked by hand with curl (no HTTP tests in the suite).
- Open: peak memory of a cold load (the whole DWARF context and the type
  lines are held at once); the first automatic DWARF load blocks opening
  the binary for that long; no Qt5Core-sized real PDB was available
  locally to time.

## Phase 6 as built (2026-12-07)

- **Source lines.** `DebugImport::files` and `lines` (rows by address;
  line 0 = no source line), from the PDB's C13 line subsections (file
  names through each module's checksums and the PDB string table;
  0xfeefee / 0xf00f00 = no line; an end row after each contribution)
  and from each DWARF unit's line table (absolute paths; end-of-sequence
  rows). `finishLines` sorts and joins runs. `Session::sourceLineAt`.
  Shown where the line changes: `; debuginfo.c:34` in the `disassemble`
  tool, `src`/`srcPath` on `/api/disasm` instructions (a comment row in
  the Disassembly pane), and `pseudoC.src` ("file.c:12" per line, from
  the line's address, added when the lift is sent, so stored lifts need
  no new format) as a gutter in the Pseudo C tab. `debug_info` counts
  the rows.
- **Optimized locals.** `DebugImport::varLocs` ({lo, hi, name, where}):
  variables and parameters in a register, from DWARF location lists and
  single `DW_OP_reg`/`DW_OP_regx` locations (over the enclosing scope)
  and from PDB `S_LOCAL` + `S_DEFRANGE_REGISTER` (less its gaps).
  Register names by arch (DWARF numbering; CodeView through
  `getRegisterNames`); 32-bit names for values of 4 bytes or less.
  Shown where a range starts: `; head in rdi, it in rdi, limit in esi`
  (`Session::registerVarsAt`, `regVars` on `/api/disasm`, a row in the
  pane). A DWARF location list now gives a stack home when every memory
  entry is the same slot and no entry is a register (the PDB rule of
  phase 4). Not done: register variables named in the pseudo C (the
  optimized LLVM IR keeps no register identity), variables of inlined
  code.
- **Split DWARF.** Each skeleton unit (DWARF 5 `DW_AT_dwo_name` or the
  GNU attribute) is replaced by its .dwo unit: `<debug file or
  binary>.dwp` when present, else `DW_AT_comp_dir/DW_AT_dwo_name`, else
  the .dwo's file name beside the binary; LLVM checks the DWO id.
  Missing ones are a warning ("1 of 1 split units not found (x.dwo): put
  the .dwo files or the .dwp beside the binary"); the source says
  "+ 1 .dwo" or "+ x.so.dwp". Clang gives split subprograms
  `DW_AT_ranges` instead of low/high pc: functions take their first
  range (`entryRange`). `DebugImport::inputs` records the .dwo/.dwp
  places with their stamps; a cached import is used only while they are
  the same (a .dwo or .dwp added later is read).
- **Downloads (opt-in).** Only with `--symbol-server=URL` (PDB:
  `URL/name.pdb/KEY/name.pdb`) or `--debuginfod=URL` (`env`:
  `DEBUGINFOD_URLS`; `URL/buildid/ID/debuginfo`), into `--download-dir`
  (default `~/.cache/kraftwerk/debug`) in the symsrv and `.build-id`
  layouts, which the locator then searches (`debugDownloads`,
  `Session::downloadDebugInfo`). The file is fetched to `.part`, checked
  against the binary (GUID/age, build id) and only then kept and loaded.
  The HTTP client is the server's (httplib; curl for https in builds
  without OpenSSL), passed in as `DebugOptions::fetch`. Triggered only on
  request: Studio's Download button (the dialog lists the URLs),
  `POST /api/debuginfo/download` (the load job), and the agent tool
  `download_debug_info`, which needs `user_asked`. `debug_info` lists
  "can download: URL". Not done: compressed `.pd_` (CAB) files from
  symbol servers, `file.ptr` redirections, authentication.
- Cache: `kDebugImportFormat` 3 (lines, register ranges, inputs). Bump it
  whenever a converter's output changes: the key has the Kraftwerk
  version, not the build.
- Timing on the phase 5 program: PDB 1.9 s cold, 0.27 s cached (390k
  line rows); DWARF 1.8 s / 0.29 s (300k rows).
- Tests (our own C files only): `debuginfo-lines.test` (PE and ELF,
  cached), `debuginfo-optimized.test` (`Inputs/optimized.c` at -O2, PE
  and ELF), `debuginfo-split.test` (.dwo beside, cached, missing, moved
  with the binary, .dwp), `debuginfo-download.test` (a local HTTP
  server, `Inputs/serve.py`: nothing offered without a server, the
  agent must ask, 404, another build's file refused, the PDB stored and
  found again, DWARF by build id). Fixed on the way: a dangling `else`
  in the `S_FRAMEPROC` case.

## Open points to settle while implementing

- Non-record types on globals and stack variables: done in phase 4.
- **Where debug names show up:** the disassembly and functions list use
  them, so it must be clear where a name came from. The Functions pane
  could tag the source (`pdb`, `dwarf`).
- **NDA:** test inputs are built from our own C files only. Never commit a
  PDB or debug file of a third-party binary.
