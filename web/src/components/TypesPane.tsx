// The platform type library of the open binary (data/types): search over
// functions, types and constant sets; an entry's C text with links to the
// types it names, its header and DLL, parameter notes, constant values, and
// the binary's imports that use it.

import { useEffect, useMemo, useRef, useState } from 'react';
import { api, big, type TypeEntry, type TypeKind, type TypeSearch } from '../api';
import { navigate, setState, useStore } from '../store';
import { showPane } from '../App';
import { VirtualList } from './VirtualList';

const KINDS: { id: '' | TypeKind; label: string }[] = [
  { id: '', label: 'All' }, { id: 'func', label: 'Functions' }, { id: 'type', label: 'Types' }, { id: 'consts', label: 'Constants' },
];
const KIND_MARK: Record<TypeKind, string> = { func: 'f', type: 't', consts: 'c' };

type Ref = { kind: TypeKind; name: string };

/** "windows-x64 + debug info + project types" for PLATFORM+debug.N+user.M. */
function overlayLabel(name: string): string {
  const parts = name.split('+');
  return [parts[0], ...parts.slice(1).map((p) => p.startsWith('debug.') ? 'debug info' : 'project types')].join(' + ');
}

/** The entry's C text, the names of library entries in it clickable. */
function LinkedText({ entry, open }: { entry: TypeEntry; open: (r: Ref) => void }) {
  const parts = useMemo(() => {
    const byText = new Map<string, Ref>();
    for (const l of entry.links) if (!byText.has(l.text)) byText.set(l.text, { kind: l.kind, name: l.name });
    const out: (string | { text: string; ref: Ref })[] = [];
    const re = /[A-Za-z_][A-Za-z0-9_]*/g;
    let last = 0;
    let prev = '';
    for (let m; (m = re.exec(entry.text)); ) {
      const w = m[0];
      // "struct X": the link is the tag's entry.
      const tagged = (prev === 'struct' || prev === 'union' || prev === 'enum')
        ? entry.links.find((l) => l.name === `${prev} ${w}`) : undefined;
      const ref = tagged ? { kind: tagged.kind, name: tagged.name } : byText.get(w);
      prev = w;
      if (!ref) continue;
      out.push(entry.text.slice(last, m.index), { text: w, ref });
      last = m.index + w.length;
    }
    out.push(entry.text.slice(last));
    return out;
  }, [entry]);
  return (
    <pre className="types-text">
      {parts.map((p, i) => typeof p === 'string' ? p
        : <span key={i} className={'types-link types-' + p.ref.kind} title={`${p.ref.name} (click to open)`}
                onClick={() => open(p.ref)}>{p.text}</span>)}
    </pre>
  );
}

function Detail({ entry, open }: { entry: TypeEntry; open: (r: Ref) => void }) {
  const notes: string[] = [];
  if (entry.lib) notes.push(`exported by ${entry.lib}`);
  if (entry.noreturn) notes.push('does not return');
  if (entry.lasterror) notes.push('sets the last error');
  if (entry.cc) notes.push(entry.cc);
  if (entry.kind === 'consts') notes.push(entry.flags ? 'flags (OR-able)' : 'values');
  const annotated = entry.params?.filter((p) => p.dir || p.opt || p.consts) ?? [];
  return (
    <div className="types-detail">
      <div className="types-head">
        {entry.include && <span className="types-include" title={entry.header !== entry.include ? `declared in ${entry.header}` : undefined}>
          #include &lt;{entry.include}&gt;</span>}
        {entry.header && entry.header !== entry.include && <span className="types-dim">declared in {entry.header}</span>}
        {notes.map((n) => <span key={n} className="types-note">{n}</span>)}
      </div>
      <LinkedText entry={entry} open={open} />
      {entry.ret_consts && (
        <div className="types-section">Returns values from{' '}
          <span className="types-link types-consts" onClick={() => open({ kind: 'consts', name: entry.ret_consts! })}>{entry.ret_consts}</span>
        </div>)}
      {annotated.length > 0 && (
        <table className="types-table">
          <thead><tr><th>Parameter</th><th>Direction</th><th>Values</th></tr></thead>
          <tbody>
            {entry.params!.map((p, i) => (
              <tr key={i}>
                <td title={p.type}>{p.name}</td>
                <td>{[p.dir, p.opt ? 'optional' : ''].filter(Boolean).join(', ')}</td>
                <td>{p.consts && <span className="types-link types-consts" onClick={() => open({ kind: 'consts', name: p.consts! })}>{p.consts}</span>}</td>
              </tr>))}
          </tbody>
        </table>)}
      <div className="types-section">
        {entry.used.length
          ? <>Used by this binary:
              {entry.used.map((u) => (
                <div key={u.slot} className="types-used" title="click: references · double-click: go to the import slot"
                     onClick={() => { setState({ xrefsFor: big(u.slot) }); showPane('xrefs'); }}
                     onDoubleClick={() => navigate(big(u.slot))}>
                  <span className="imp-name">{u.name}</span>
                  {u.why && <span className="types-dim">{u.why}</span>}
                  <span className="types-dim">{u.refs} ref{u.refs === 1 ? '' : 's'}</span>
                </div>))}
            </>
          : <span className="types-dim">Not used by the imports of this binary.</span>}
      </div>
    </div>
  );
}

export function TypesPane() {
  const session = useStore((s) => s.session);
  const focus = useStore((s) => s.typeFocus);
  const typesVersion = useStore((s) => s.typesVersion);
  const [filter, setFilter] = useState('');
  const [kind, setKind] = useState<'' | TypeKind>('');
  const [library, setLibrary] = useState('');
  const [search, setSearch] = useState<TypeSearch | null>(null);
  const [entry, setEntry] = useState<TypeEntry | null>(null);
  const [history, setHistory] = useState<Ref[]>([]);
  const [error, setError] = useState('');
  const seq = useRef(0);

  // A new binary: its own library again.
  useEffect(() => { setLibrary(''); setEntry(null); setHistory([]); }, [session]);
  // New user types: the overlay has a new name.
  useEffect(() => { setLibrary((l) => (l.includes('+user.') || l.includes('+debug.') ? '' : l)); }, [typesVersion]);

  useEffect(() => {
    const n = ++seq.current;
    const t = setTimeout(() => {
      api.types(filter, kind, library)
        .then((r) => { if (n === seq.current) { setSearch(r); setError(r.error ?? ''); } })
        .catch((e: any) => { if (n === seq.current) setError(String(e.message ?? e)); });
    }, filter ? 150 : 0);
    return () => clearTimeout(t);
  }, [filter, kind, library, session, typesVersion]);

  const open = (r: Ref, push = true) => {
    api.typeEntry(r.kind, r.name, library)
      .then((e) => {
        setEntry((cur) => {
          if (push && cur) setHistory((h) => [...h, { kind: cur.kind, name: cur.name }].slice(-50));
          return e;
        });
        setError('');
      })
      .catch((e: any) => setError(String(e.message ?? e)));
  };

  // Opened from another pane.
  useEffect(() => {
    if (!focus) return;
    open(focus);
    setState({ typeFocus: null });
  }, [focus]); // eslint-disable-line react-hooks/exhaustive-deps

  const back = () => {
    const h = history[history.length - 1];
    if (!h) return;
    setHistory(history.slice(0, -1));
    open(h, false);
  };

  const items = search?.items ?? [];
  const counts = search?.counts;
  return (
    <div className="pane types-pane">
      <div className="pane-header types-bar">
        <input type="text" placeholder="Search functions, types, constant sets…" value={filter}
               onChange={(e) => setFilter(e.target.value)} />
        <select value={kind} onChange={(e) => setKind(e.target.value as any)} title="kind">
          {KINDS.map((k) => <option key={k.id} value={k.id}>{k.label}</option>)}
        </select>
        <select value={library || search?.library || ''} onChange={(e) => setLibrary(e.target.value)}
                title={search?.sources?.join(', ') ?? 'type library'}>
          {/* The project's overlay (platform + user types) under its own name. */}
          {search && !search.available.includes(search.library) &&
            <option value={search.library}>{overlayLabel(search.library)}</option>}
          {(search?.available ?? []).map((l) => <option key={l} value={l}>{l}</option>)}
        </select>
        <button className="btn" onClick={() => setState({ dialog: { kind: 'userTypes' } })}
                title="The project's own C declarations (and the applied types)">User types…</button>
      </div>
      {error && <div className="error-box">{error}{/404|not found/i.test(error) && !search ? '\nRestart kraftwerk-server: it is older than this page.' : ''}</div>}
      <div className="types-split">
        <div className="types-list mono">
          <VirtualList count={items.length} render={(i, style) => {
            const it = items[i];
            const cur = entry && entry.name === it.name && entry.kind === it.kind;
            return (
              <div key={it.kind + it.name} style={style} className={'vrow frow' + (cur ? ' cursor' : '')}
                   onClick={() => open(it)}>
                <span className={'types-mark types-' + it.kind}>{KIND_MARK[it.kind]}</span>
                <span className={'types-name types-' + it.kind}>{it.name}</span>
                {it.imported && <span className="types-imported" title="imported by this binary">imported</span>}
                {it.user && <span className="types-imported" title="declared in the project's user types">user</span>}
                {it.debug && <span className="types-imported" title="from the binary's debug info (PDB or DWARF)">debug</span>}
              </div>
            );
          }} />
        </div>
        <div className="types-body">
          {entry
            ? <>
                <div className="types-title">
                  <button className="btn" disabled={!history.length} onClick={back} title="back">←</button>
                  <span className={'types-mark types-' + entry.kind}>{KIND_MARK[entry.kind]}</span>
                  <span className={'types-name types-' + entry.kind}>{entry.name}</span>
                </div>
                <Detail entry={entry} open={open} />
              </>
            : <div className="empty">Pick an entry</div>}
        </div>
      </div>
      <div className="pane-header types-foot">
        {search && <>{items.length}{search.more ? '+' : ''} shown · {search.library}
          {counts && <> · {counts.func.toLocaleString()} functions, {counts.type.toLocaleString()} types, {counts.consts.toLocaleString()} constant sets</>}
          {search.sources?.length ? <> · {search.sources.join(', ')}</> : null}</>}
      </div>
    </div>
  );
}
