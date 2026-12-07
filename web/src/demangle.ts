// Demangled C++ names, as the server reports them (function list, imports,
// exports, disassembly targets and labels, lift views). With "demangle" on
// (Functions pane), names show demangled everywhere; the underlying text,
// links, search and renames keep the mangled name.

const table = new Map<string, string>();

/** Remembers `mangled` -> `demangled` (ignores empty or equal pairs). */
export function noteDemangled(mangled: string | undefined, demangled: string | undefined) {
  if (mangled && demangled && mangled !== demangled) table.set(mangled, demangled);
}

/** Remembers a server map {mangled: demangled}. */
export function noteDemangledMap(m: Record<string, string> | undefined) {
  if (m) for (const [k, v] of Object.entries(m)) noteDemangled(k, v);
}

/** The demangled form of `name`, if one is known. */
export function demangledOf(name: string): string | undefined {
  return table.get(name);
}

/** The known demangled forms, for the code views. */
export function demangledTable(): ReadonlyMap<string, string> {
  return table;
}
