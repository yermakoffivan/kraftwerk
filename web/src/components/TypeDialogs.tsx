// User types (docs/types-design.md, Phase 7): the project's C declarations
// (User types dialog, from the Types pane) and types applied to a function,
// a global or a stack variable (Set type, y).
import { useEffect, useState } from 'react';
import { api, big, hex, type AppliedType } from '../api';
import { getState, navigate, setState, shownName, displayName, userTypesChanged } from '../store';
import { Modal } from './Dialogs';

const close = () => setState({ dialog: null });

type Target = 'func' | 'global' | 'local';

/** "local_30", "-30", "-0x30" -> "-30" (hex, from the entry stack pointer). */
function offsetOf(s: string): string | null {
  const t = s.trim();
  let m = /^local_([0-9a-f]+)$/i.exec(t);
  if (m) return '-' + m[1].toLowerCase();
  m = /^arg_([0-9a-f]+)$/i.exec(t);
  if (m) return m[1].toLowerCase();
  m = /^(-?)(?:0x)?([0-9a-f]+)$/i.exec(t);
  return m ? m[1] + m[2].toLowerCase() : null;
}

/** The function's signature line in the shown pseudo C ("int check(char *key) {"). */
function shownSignature(func: bigint): string {
  const lift = getState().lift;
  if (!lift || lift.addr !== func) return '';
  const text = lift.result?.pseudoC?.text ?? '';
  for (const line of text.split('\n'))
    if (/^[A-Za-z_].*\(.*\)\s*\{$/.test(line)) return line.replace(/\s*\{$/, '');
  return '';
}

export function SetTypeDialog({ addr }: { addr: bigint }) {
  const s = getState();
  const func = s.func ? big(s.func.addr) : null;
  const [target, setTarget] = useState<Target>(func !== null ? 'func' : 'global');
  const [decl, setDecl] = useState('');
  const [v, setV] = useState('');
  const [offset, setOffset] = useState('');
  const [applied, setApplied] = useState<AppliedType[]>([]);
  const [err, setErr] = useState('');

  const key = (): string | null => {
    if (target === 'func') return func === null ? null : `func:${hex(func)}`;
    if (target === 'global') return `global:${hex(addr)}`;
    const o = offsetOf(offset);
    return func === null || o === null ? null : `local:${hex(func)}:${o}`;
  };
  const canon = (k: string) => k.replace(/0x/g, '');
  const existing = applied.find((a) => a.key === canon(key() ?? ''));

  useEffect(() => { api.userTypes().then((u) => setApplied(u.applied)).catch(() => {}); }, []);
  // Prefill from what is applied, else (a function) the shown signature.
  useEffect(() => {
    const k = key();
    const a = k ? applied.find((x) => x.key === canon(k)) : undefined;
    if (a) { setDecl(a.decl); setV(a.var); return; }
    setDecl(target === 'func' && func !== null ? shownSignature(func) : '');
    setV('');
  }, [target, applied, offset]); // eslint-disable-line react-hooks/exhaustive-deps

  const apply = async (remove = false) => {
    const k = key();
    if (!k) { setErr(target === 'local' ? 'Give the stack offset (-30 or local_30).' : 'The cursor is not in a function.'); return; }
    try {
      await api.applyType(k, remove ? '' : decl.trim(), v.trim());
      close();
      await userTypesChanged();
    } catch (e: any) { setErr(String(e.message ?? e)); }
  };

  const fname = func !== null ? shownName(displayName(func)) : '';
  return (
    <Modal title="Set type" onClose={close}>
      <div className="row">
        <label>Target</label>
        <select value={target} onChange={(e) => { setTarget(e.target.value as Target); setErr(''); }}>
          <option value="func" disabled={func === null}>prototype of {fname || 'the function'}</option>
          <option value="global">global at {hex(addr)}</option>
          <option value="local" disabled={func === null}>stack variable of {fname || 'the function'}</option>
        </select>
      </div>
      {target === 'local' &&
        <div className="row"><label>Offset</label>
          <input type="text" value={offset} onChange={(e) => setOffset(e.target.value)} placeholder="local_30 or -30" /></div>}
      <div className="row"><label>{target === 'func' ? 'Prototype' : 'Type'}</label>
        <input type="text" autoFocus className="mono" value={decl} onChange={(e) => setDecl(e.target.value)}
               onKeyDown={(e) => { if (e.key === 'Enter') apply(); }}
               placeholder={target === 'func' ? 'int check(const char *key, unsigned n)' : 'struct config'} /></div>
      {target !== 'func' &&
        <div className="row"><label>Name</label>
          <input type="text" value={v} onChange={(e) => setV(e.target.value)} onKeyDown={(e) => { if (e.key === 'Enter') apply(); }}
                 placeholder="optional" /></div>}
      <div className="hint">
        {target === 'func'
          ? 'C prototype; a name in it renames the function. Platform types and the project\'s user types can be used.'
          : target === 'global'
            ? 'A record type names the object and its fields in the pseudo C.'
            : 'Offset from the stack pointer on entry, as in local_30 (a typed object\'s line shows it). A record type names its fields.'}
        {' '}Saved in the project; lifts are redone.
      </div>
      {err && <div className="error-box">{err}</div>}
      <div className="actions">
        <button className="btn" onClick={() => setState({ dialog: { kind: 'userTypes' } })}>User types…</button>
        <span style={{ flex: 1 }} />
        {existing && <button className="btn" onClick={() => apply(true)}>Remove</button>}
        <button className="btn" onClick={close}>Cancel</button>
        <button className="btn primary" onClick={() => apply()}>OK</button>
      </div>
    </Modal>
  );
}

export function UserTypesDialog() {
  const [text, setText] = useState<string | null>(null);
  const [applied, setApplied] = useState<AppliedType[]>([]);
  const [result, setResult] = useState<{ declared: string[]; errors: { line: number; message: string }[] } | null>(null);
  const [err, setErr] = useState('');
  const load = () => api.userTypes().then((u) => { setText((t) => t ?? u.text); setApplied(u.applied); })
    .catch((e: any) => setErr(String(e.message ?? e)));
  useEffect(() => { void load(); }, []);

  const save = async () => {
    try {
      const r = await api.setUserTypes(text ?? '');
      setResult(r);
      setErr('');
      await userTypesChanged();
      void load();
    } catch (e: any) { setErr(String(e.message ?? e)); }
  };
  const remove = async (a: AppliedType) => {
    try {
      await api.applyType(a.key, '');
      await userTypesChanged();
      void load();
    } catch (e: any) { setErr(String(e.message ?? e)); }
  };
  const go = (a: AppliedType) => {
    const m = /^(?:func|global|local):([0-9a-f]+)/i.exec(a.key);
    if (m) { close(); void navigate(BigInt('0x' + m[1])); }
  };

  return (
    <Modal title="User types" onClose={close}>
      <div className="hint">The project's C declarations: struct, union, enum, typedef, function prototypes,
        <code> #define NAME value</code>, <code>#pragma pack</code>. They extend the platform types (which they can use)
        in lifts, the pseudo C, Set type (y) and the Types pane.</div>
      <textarea className="mono user-types" spellCheck={false} rows={18} value={text ?? ''}
                onChange={(e) => setText(e.target.value)}
                onKeyDown={(e) => { if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) { e.preventDefault(); void save(); } }}
                placeholder={'struct config {\n  int version;\n  unsigned flags;\n  char name[16];\n};\ntypedef struct config config_t;'} />
      {result && (result.errors.length
        ? <div className="error-box">{result.errors.map((e) => `line ${e.line}: ${e.message}`).join('\n')}</div>
        : <div className="hint">Declared {result.declared.length}: {result.declared.join(', ')}</div>)}
      {err && <div className="error-box">{err}</div>}
      {applied.length > 0 && <>
        <div className="hint" style={{ marginTop: 8 }}>Applied types</div>
        <div className="applied-types mono">
          {applied.map((a) => (
            <div key={a.key} className="applied-row">
              <a onClick={() => go(a)} title="go there">{a.key}</a>
              <span>{a.decl}{a.var ? ' ' + a.var : ''}</span>
              <button className="btn" onClick={() => remove(a)} title="remove">✕</button>
            </div>))}
        </div>
      </>}
      <div className="actions">
        <button className="btn" onClick={close}>Close</button>
        <button className="btn primary" onClick={save} title="Ctrl+Enter">Apply</button>
      </div>
    </Modal>
  );
}
