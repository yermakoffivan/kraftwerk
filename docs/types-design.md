# Type libraries and the Types window (design)

Goal: every lifted view reads like source. Platform headers are parsed once
into per-platform type libraries checked into the repo; the lifter, the
pseudo C, the disassembly and a new Studio pane use them.

## Starting point (what exists)

- `scripts/gen-protos.py` (libclang) writes `data/protos/win64.json.gz` (Wine
  headers) and `linux64.json.gz` (glibc): ~12,100 functions, ~6,650 records,
  typedefs, enums. Embedded through `lib/Service/PrototypeData.c.in`.
- `PrototypeDB` (`include/kraftwerk/Service/Prototypes.h`) types import calls,
  own prototypes, struct arguments and fields (docs/webui.md, "Prototypes
  from the platform headers"); `lookup_prototype` / `lookup_type` agent
  tools; DWARF layouts in `lib/Service/DebugTypes.cpp`; Darwin is a
  hand-written table in `Prototypes.cpp`.

Gaps this design closes:

| Gap | Consequence |
| --- | --- |
| Windows parameter names are empty (Wine headers omit them) | no `lpFileName` labels |
| Types are flat (`spelling`, `class`, `size`, `pointer`) | no type graph: nested structs, arrays, function pointers, pointee chains |
| No declaring header | no `#include` lines |
| No `#define` constants, no parameter -> constant-set links | no `GENERIC_READ \| GENERIC_WRITE` |
| Library chosen by calling convention (`forConvention`) | Mach-O, AArch64, i386 get glibc/Win64 data and x86-64 layouts |
| No Types pane, no argument annotations in the disassembly | the feature itself |

## Decisions (settled with the user, 2026-12-07)

1. Windows: the **Windows SDK and MSVC headers** (names, types, layouts)
   annotated from Microsoft's **win32metadata** (in/out/optional, DLL names,
   enum/flag groups attached to parameters, returns and struct fields,
   does-not-return, sets-last-error). The win32metadata NuGet package is under
   the Windows SDK licence (`sdk_license.txt`, licence acceptance required),
   not MIT: the `.winmd` stays out of the repo (`third_party/win32metadata/`
   is gitignored); whether the generated Windows `.types` files are committed
   is the user's call (open question below).
2. Format: **JSON Lines text** in the repo (diffable), compressed and embedded
   at build time.
3. macOS: generated from the SDK and **checked in** like the others.
4. Libraries beyond libc / Win32: **OpenSSL, zlib, libcurl**. No Qt.
5. Pseudo C default: **`#include` lines** (a self-contained mode that emits the
   used definitions is an option).

## Phase 1: format v2

One file per platform and architecture (layouts differ):

```
data/types/windows-x64.types   windows-x86.types   windows-arm64.types
data/types/linux-x64.types     linux-x86.types     linux-arm64.types
data/types/macos-arm64.types   macos-x64.types
(later) android-arm64.types
```

Each file is JSON Lines, sorted by (kind, name), one declaration per line,
first line a header. Every line starts with `"kind"` and `"name"` (the
loader indexes lines by them without parsing JSON), the rest sorted. The
exact grammar is the docstring of `scripts/types/typelib.py`:

```json
{"kind":"header","arch":"x64","format":2,"platform":"windows","pointer":8,"sources":["Windows SDK 10.0.26100.0","MSVC 14.44.35207"]}
{"kind":"umbrella","name":"windows.h","covers":["fileapi.h","processthreadsapi.h","winnt.h",...]}
{"kind":"type","name":"STARTUPINFOW","def":{"typedef":"struct _STARTUPINFOW"},"header":"processthreadsapi.h"}
{"kind":"type","name":"struct _STARTUPINFOW","def":{"struct":{"align":8,"consts":{"dwFlags":"STARTUPINFOW_FLAGS"},"fields":[["cb","DWORD",0],["lpReserved","LPWSTR",64],...],"size":104}},"header":"processthreadsapi.h"}
{"kind":"consts","name":"FILE_SHARE_MODE","flags":true,"type":"unsigned int","values":[["FILE_SHARE_NONE",0],["FILE_SHARE_DELETE",4],...]}
{"kind":"func","name":"CreateFileW","header":"fileapi.h","lasterror":true,"lib":"kernel32.dll","params":[{"dir":"in","name":"lpFileName","type":"LPCWSTR"},{"consts":"FILE_SHARE_MODE","dir":"in","name":"dwShareMode","type":"DWORD"},...],"ret":"HANDLE","variadic":false}
```

- Type expressions: a name, or `ptr`, `const`, `array` (element, `n`),
  `fn` (ret, params, variadic), or an inline `struct` / `union` / `enum`
  for untagged definitions. Definitions: `builtin` (size, class, signed),
  `typedef`, `struct` / `union` (size, align, fields: name, type, bit
  offset, optional bit width; anonymous members have an empty name and an
  inline record type), `enum`, `opaque` (declared, never defined).
- Functions: named, typed parameters with direction (`in`, `out`, `inout`),
  `opt` and an optional constant set; `noreturn`; `lasterror`;
  `ret_consts`; `format` (index of a printf/scanf format string); `lib`
  (dll/so/dylib); `cc` where it is not the platform default; `header`.
- Constant sets: enum or `#define` groups, `flags` (OR-able) or plain values,
  used for parameters, returns and struct fields.
- Umbrella headers: what `#include` to print for a declaring header.
- The build gzips each file into the embedded data (same `.incbin` path as
  today); building needs neither libclang nor the SDKs.

## Phase 2: generators

`scripts/types/` (one script per source, a shared writer):

`scripts/types/generate.py` drives them; `--only windows-x64` and
`--headers "a.h b.h"` narrow a run for testing. A full run takes ~6 minutes.

- **Shared** (`gen_headers.py`, libclang): one translation unit per header
  (so one broken header costs only itself), declaring header from the
  cursor's file, layouts from clang (`get_field_offsetof`), object-like
  macros that evaluate to integers, umbrella coverage from the include graph.
- **Windows**: the Windows SDK (newest version under `Windows Kits/10/Include`
  with `um`, now 10.0.26100.0) and MSVC (`VC/Tools/MSVC/*/include`) headers,
  parsed as `{x86_64,i686,aarch64}-pc-windows-msvc` with `-fms-compatibility`.
  On Linux the SDK sits on a case-sensitive mount while its `#include`s mix
  case: a clang VFS overlay with `"case-sensitive": "false"` fixes that.
  `scripts/types/extra/msvc_runtime_exports.h` adds MSVC runtime exports no
  header declares (frame handlers, `_CxxThrowException`, ...); it is parsed
  last and its functions get no header. Then `gen_win32.py` annotates from
  `third_party/win32metadata/Windows.Win32.winmd` (NuGet
  `Microsoft.Windows.SDK.Win32Metadata`, unpacked; read by `winmd.py`, a
  dependency-free ECMA-335 reader, since only the .NET runtime, not the SDK,
  is installed): functions matched by name. `OVERRIDES` there adds bindings
  the metadata lacks (`CreateFile*` access = `GENERIC_*` | `FILE_*` rights).
- **Linux**: glibc (wide header list), pthread, OpenSSL, zlib, libcurl; run
  per `-target` (x86_64, i686; aarch64 needs a sysroot, `--arm64-sysroot`,
  e.g. Arch's `aarch64-linux-gnu-glibc`). Constant sets come from
  `linux_consts.py` (open/mmap/socket/fcntl/signal/... flags, values taken
  from the parsed macros), bound to parameters by name.
- **macOS** (same script, `-isysroot` the SDK): libc, libdispatch,
  CoreFoundation; arm64 and x86_64. Needs a Mac: a manually run CI job on
  the `macos-15` runner uploads the files as an artifact to commit.
- Test: `test/Types/` regenerates a small fixed header set and diffs it, and
  checks the loader on each checked-in file (counts, a few known entries).

Verified: every struct size, alignment and field offset in the generated
files was checked by compiling static assertions against the same headers
(Linux x64/x86 ~1,460 each, Windows x64/x86/arm64 ~35,500 each): 0
mismatches.

Generated (2026-12-07): linux-x64 8,150 functions / 1,742 types (3.0 MiB,
260 KiB gzipped); windows-x64 ~15,900 functions / ~20,300 types / ~1,130
constant sets (12 MiB, 1.3 MiB gzipped); x86 and arm64 similar.

The user decided (2026-12-07) that the generated Windows `.types` files are
committed; the `.winmd` itself stays out of the repo.

## Phase 3: runtime `TypeLibrary`

Started: `TypeLibrary` (`include/kraftwerk/Service/TypeLibrary.h`) loads the
embedded libraries (`TypeLibraryData.c`, gzipped at build time by
`cmake/GzipFile.cmake`), indexes lines by kind and name and parses an entry
on first use; it spells types and declarations, prints definitions with
offsets, finds the `#include` for a header and names constants and flag
combinations. `Session::typeLibraryName()` picks the library; the
`type_library` tool exposes it (`test/Service/type-library.test`).

Done: `PrototypeDB` is a view of the binary's library
(`PrototypeDB::forImage` / `forLibrary`, entries converted on first use;
`forConvention` remains as a fallback that knows only windows-x64 and
linux-x64). Every lifter, analysis, server and tool lookup uses the binary's
library, so i386 PE gets windows-x86 layouts and Windows on ARM
windows-arm64. Inline record members are flattened (`Misc.VirtualSize`).
`data/protos`, `scripts/gen-protos.py` and `PrototypeData.c.in` are gone.
Windows prototypes now carry parameter names, which name lifted arguments
(`GetStartupInfoW(LPSTARTUPINFOW lpStartupInfo)`). Still to do:

- Loads the library for the binary's platform (format: PE / ELF / Mach-O;
  Android from ELF notes) and architecture, instead of by calling
  convention. Lazy, indexed by name.
- Layers, highest first: project types (user edits, project database) >
  debug info (DWARF; PDB later) > platform library. DWARF types move into
  the same model.
- `PrototypeDB`'s API stays as a facade over it, so import typing, own
  prototypes, struct naming and signatures keep working;
  `test/Service/imports.test` and `signatures.test` guard that.

## Phase 4: Types window (Studio)

Done (2026-12-07): `web/src/components/TypesPane.tsx`, a tab beside the
disassembly; `GET /api/types`, `GET /api/types/entry` (name as a query
parameter: names contain spaces). Layers (project types, DWARF) are not
there yet: it shows the platform library. "Used here" covers imports, not
yet the binary's own functions (needs phase 5's per-call typing).

- New pane: search over functions, types, constant sets of the active
  layers; a detail view with the C definition (field offsets as comments),
  the declaring header and library.
- "Used here": imports and functions of this binary that use the entry,
  linked to the disassembly and the C view.
- API: `GET /api/types?filter=&kind=`, `GET /api/types/{name}`; the agent's
  `lookup_type` / `lookup_prototype` read the same data.

## Phase 5: typed call arguments in the disassembly

Done (2026-12-07): `lib/Service/ArgNotes.cpp`, computed per request over
the listing window or the function's instructions (no cache needed: at
most 40 instructions back per call). Differences from the plan below: no
search along a single predecessor (straight-line code only; a branch target
in between stops the scan, so does a gap in the listing window); the call's
prototype stays its comment. Variadic arguments are not named. The values
of pointer constants other than 0 (SIG_IGN) are not named.

- For calls to a function with a prototype: find, backwards in the block
  (and along a single predecessor), the instruction that sets each argument
  register or outgoing stack slot (Win64, SysV, AAPCS64, i386 cdecl/stdcall)
  and attach a comment:
  `mov r8d, 3          ; dwShareMode = FILE_SHARE_READ | FILE_SHARE_WRITE`
  `lea rcx, [rbp-40h]  ; lpStartupInfo (STARTUPINFOW *)`
- Computed per function on the server, cached, sent in the instruction JSON
  (`argNote`); the call's hover shows the full prototype. Graph view too.

## Phase 6: pseudo C

- `#include` lines for the used functions and types (umbrella-mapped,
  minimal, sorted) instead of only `stdbool.h` / `stdint.h`; a
  self-contained option emits the used definitions instead (done).
- Type propagation on the LLVM IR of the C view: types flow from typed call
  results and arguments, typed parameters and struct fields, forward and
  backward; conflicting evidence falls back to the integer type. Names and
  types change the printing only, never the semantics.
- `p->field`, `p->arr[i]`, nested structs (generalizes `nameStructArgs`).
- Symbolic constants for parameters, returns and comparisons with a
  constant set: `GENERIC_READ | GENERIC_WRITE`, `h == INVALID_HANDLE_VALUE`;
  bits outside the set stay hex.

Done so far (`printPseudoC(..., types, readString)`, test
`test/Service/typed-c.test`): calls of functions the library declares add
their header's umbrella `#include` (`stddef.h` when `NULL` is used outside
`windows.h`); constant arguments print through the parameter's constant set
(flags as ORs), null pointers as `NULL`, `BOOL` constants as `TRUE`/`FALSE`,
negative values of signed parameters in decimal (`-1`), constant char and
wide-char pointers as literals (`L"..."`); `==`/`!=` against a call result
with `ret_consts` is named (`GetLastError() == ERROR_ALREADY_EXISTS`);
constants stored to struct fields with a constant set are named
(`dwFlags = STARTF_USESHOWWINDOW`, via `kraftwerk.field` metadata). Stored
lifts are invalidated (lift-format 2).

Type propagation (first step, `Printer::InferTypes`): a call result takes
the function's return type, a value passed to a library function the
parameter's type (through no-op casts); the result type wins over uses,
uses must agree. Only types spelled as a name (`HANDLE`, `DWORD`, `int`,
`size_t`) of the value's size; pointer-class types only for values never
used in arithmetic (`void *` stays an integer). Signed types only if no use
reads them as unsigned (lshr, udiv, urem, unsigned compares); a zext of an
`int` prints through the unsigned type, a returned pointer variable through
a cast. A value passed as one parameter name only is named after it
(`HANDLE hObject = CreateFileW(...)`); pointer variables compare with
`NULL` and a `HANDLE` with `INVALID_HANDLE_VALUE`.

Values that are one variable share their evidence and their type: a phi or
select and its operands, a no-op cast and its source, a stack local and the
values stored to and loaded from it (the local is declared with the type
and named after the parameter; this path has no test yet: the lifter keeps
such values in registers around typed calls). A typed value whose only use
is a phi of another block is computed into the phi's variable (no copy;
not when the phi is read in that block, by another phi of its block, or
around a loop). The lift pipeline turns off SimplifyCFG's common-code
sinking (`simplifycfg-sink-common`, process-wide): it merged the import
calls of two branches into one call through a phi of the IAT slots, which
no prototype matches. A value loaded from a named struct field
(`kraftwerk.field`, through inline records such as `Misc.VirtualSize`) is
defined with the field's type and named after it (`WORD wMonth =
lpSystemTime->wMonth;`); a value stored to one counts as a use of the
field's type. The field at offset 0 too: its loads and stores carry
`kraftwerk.field` themselves (the address is the object's).

Nested records and arrays: `RecordType::fields` flattens named records by
value like inline ones (`dwCursorPosition.Y`, `st_atim.tv_sec`), array
fields carry element size and count, and `RecordType::fieldAt(offset)`
gives the access path (`ColorTable[3]`; the last union member at an
offset) for every naming site. A load or store at `ptrtoint p + C + idx *
size` through a record pointer parameter prints as `p->arr[idx]` (index
forms `idx << k`, `idx * size`, `(idx << k) & mask`); address computations
used only by such accesses are folded away. Arrays of records carry their
element's fields (`RecordField::elemFields`): `DataDirectory[1].Size` at
constant offsets and `DataDirectory[i].VirtualAddress` at variable
indexes (scaled by the element size; the member must have the access's
size). Variable types may be pointers spelled with `*` (`void *ret =
mmap(...)`), declared one per line; arrays and function types stay
integers.

Calls of a shared object's own exported functions go through PLT entries
whose GOT slots hold those functions (preemptible symbols, no import).
`BinaryImage::pltAliasMap` now has them for x86-64, i386 and AArch64 too
(before only 32-bit ARM, and nothing without imports), and the lift
pipeline follows an alias at a constant call target: the call is the
function's, named and typed from its symbol (`checksum(rdi, rsi)` instead
of `sub_15e0(...)` with every argument register; `test/Service/
plt-alias.test`). Prototypes from C++ manglings take the platform's sizes
from the library (pointers, references, `int`, `long`): the Itanium path
made every integer 8 bytes and both assumed LP64, which read i386 stack
arguments wrong. Stored lifts: lift-format 3. PLT entries of aliases are
function starts (a jump to one is a tail call); a tail jump lifted through
the stub (`jmp [slot]` of an alias slot, `BinaryImage::pltSlotTarget`)
becomes the typed call of the function, like a jump through an import
slot.

Own functions' prototypes as evidence: a typed call whose prototype does
not come from the platform headers (C++ manglings) keeps it on the callee's
declaration (`kraftwerk.proto` attribute, the library's function form);
the printer's `LibFunc` falls back to it, so values passed to or returned
from such calls take the types the library can lay out (`long t1 = ...;
use(t1, ret)`).

Array elements at variable indexes extend from record pointer parameters
to record objects: globals (`inttoptr(idx * size + A)`) and stack objects
(`gep(gep(stack, idx * size), C)`), printed `g.ColorTable[i & 0xf]`. The
lift records each object's record (and a global's address) as
`kraftwerk.record`; the printer's `ElemBases` gives the three kinds of
base to `ArrayElement`. Lift-format 4.

Self-contained pseudo C (`makeSelfContained`, `lib/Service/SelfContainedC.cpp`;
the `lift` tool's `self_contained`, `POST /api/pseudo/self-contained`,
Studio's "self-contained" switch on the C tab, deep link
`?selfcontained=1`): the text is scanned for library names (functions,
types, constants, constant-set members of the used functions and
records); the non-standard #includes are replaced by `<stddef.h>`, forward
declarations of records used only through pointers, the type definitions
(dependencies first; records reached from a type the code names, through
typedef chains too, are defined since the code may read their fields),
`#define`s (`INVALID_HANDLE_VALUE` as a HANDLE) and the function
declarations. The test compiles the output with clang (`-Werror`, integer
arguments to pointer parameters aside). Still open: variable indexes
through stack and global objects, types of non-library calls in the
pseudo C (own functions' parameter types as evidence), pointer types with `*`, `p->arr[i]` and nested structs,
the self-contained option.

## Phase 7: editing (done)

- User types from C text (`lib/Service/CDecl.cpp`, `parseCDeclarations`): a
  recursive-descent parser for struct / union / enum (with `: type`) /
  typedef / prototype declarations and `#define NAME <integer expression>`
  (`sizeof`, casts, enumerators and library constants in expressions),
  `#pragma pack(push/pop/N)`, bit-fields (SysV packing; MSVC's on Windows),
  anonymous members, arrays, function pointers, SAL annotations, calling
  conventions and attributes skipped. Types resolve against the library
  (and `<stdint.h>` names or builtins it lacks); layouts use its sizes and
  match clang's (`test/Inputs/user-types-layout.c`). Each entry is added to
  an overlay at once, so later declarations see it. A declaration with an
  error is skipped to its `;` and reported with its line.
- The overlay (`TypeLibrary::overlay`): a library of user lines over the
  platform library (own entries first, then the base's; `names`, `count`,
  `includeFor` merged), registered under `PLATFORM+user.N` and routed to
  the session's images (`setTypeLibraryFor`), so `typeLibraryName(image)`,
  `PrototypeDB::forImage`, the Types pane, the pseudo C and the
  self-contained view all see it without further plumbing.
  `platformLibraryName` gives the platform's.
- Applied types (`Session::applyType`, kind `applied` in the overlay):
  `func:ADDR` a prototype (`PrototypeDB::functionAt`; `ownPrototype`
  prefers it, so the function's signature, its callers' typed calls and
  their pseudo C follow; a name in it renames the function),
  `global:ADDR` / `local:FUNC:OFFSET` a type and a variable name
  (`appliedGlobals`, `appliedLocals`; the offset from the entry stack
  pointer, as the printer's `local_30` is -30). Record types become the
  objects `nameStructArgs` names (like those passed to typed calls; the
  user's type wins at the same place): fields, array elements at variable
  indexes, and integer uses of the address (`(uint64_t)&cfg`).
- Kept in the project database as source text (extra `user_types`,
  `applied_types`) and compiled again on open and on every change, so
  applied types follow edited declarations; a change drops stored lifts
  and summaries. Agent tools `define_types` and `apply_type`; API
  `/api/types/user` (GET, POST) and `/api/types/apply`; Studio `y` (Set
  type) and the User types editor.
- The pseudo C defines the project's types it uses after the #includes
  (`makeSelfContained(..., userOnly)`: the overlay's own entries; the full
  self-contained view skips what the text defines already). Stack objects
  with a record are declared (`config_t cfg;  // at stack + 0xff88
  (local_30)`), which names the offset to apply.
- Test: `test/Service/user-types.test`. Lift-format 5.

## Order and milestones

1. Phases 1-3 (foundation): Linux first (no external input needed), then
   Windows once the winmd is in place, then macOS through CI.
2. Phase 4: the first visible result.
3. Phases 5-6: the readability payoff.
4. Phase 7.
