import { useEffect, useState } from 'react';
import { api, type DebugCandidate, type DebugInfo } from '../api';
import { getState, setState } from '../store';
import { Modal } from './Dialogs';

const close = () => setState({ dialog: null });

/** Keeps the session's copy (status bar) in step with the server's. */
function updateSession(d: DebugInfo) {
  const s = getState().session;
  if (s) setState({ session: { ...s, debugInfo: d } });
}

/** Debug info (docs/debuginfo-design.md): where the binary's PDB or DWARF
 *  is, every file looked at, and Load / Not now / Choose file. Opened once
 *  per project for a PE that names a PDB, from the status bar, the toolbar
 *  and ?dialog=debuginfo. Loading is not implemented yet (phase 2). */
export function DebugInfoDialog() {
  const [info, setInfo] = useState<DebugInfo | null>(null);
  const [path, setPath] = useState('');
  const [checked, setChecked] = useState<DebugCandidate | null>(null);
  const [err, setErr] = useState('');
  useEffect(() => {
    api.debugInfo().then((d) => { setInfo(d); updateSession(d); })
      .catch((e: any) => setErr(String(e.message ?? e)));
  }, []);

  const decline = async () => {
    try { updateSession(await api.declineDebugInfo()); close(); }
    catch (e: any) { setErr(String(e.message ?? e)); }
  };
  const check = async () => {
    if (!path.trim()) return;
    try { setChecked(await api.checkDebugFile(path.trim())); setErr(''); }
    catch (e: any) { setChecked(null); setErr(String(e.message ?? e)); }
  };

  const name = getState().session?.name ?? 'The binary';
  const pdb = info?.kind === 'pdb';
  let summary = '';
  if (info) {
    if (info.kind === 'none') summary = info.state === 'off' ? 'Debug info is turned off (--debug-info=off).' : `${name} names no debug info.`;
    else if (pdb) summary = `${name} was built with debug info: ${info.name} (GUID ${info.guid}, age ${info.age}).`;
    else if (info.inBinary) summary = `${name} has DWARF debug info in the file.`;
    else {
      const ids = [info.buildId && `build id ${info.buildId}`, info.debugLink && `debuglink ${info.debugLink}`,
                   info.uuid && `UUID ${info.uuid}`].filter(Boolean).join(', ');
      summary = `${name} has its DWARF debug info in a separate file${ids ? ` (${ids})` : ''}.`;
    }
  }
  const stateText: Record<string, string> = {
    available: 'Found a matching file; not loaded.',
    missing: 'No matching file found.',
    declined: 'Not loaded (you said not now for this project).',
    loaded: 'Loaded.',
  };

  return (
    <Modal title="Debug info" onClose={close}>
      {!info && !err && <div className="hint">Looking…</div>}
      {info && <>
        <div>{summary}</div>
        {info.kind !== 'none' && <div className="hint">{stateText[info.state] ?? info.state}{info.source ? ` ${info.source}` : ''}</div>}
        {info.found.length > 0 && <>
          <div className="hint" style={{ marginTop: 8 }}>Where it looked</div>
          <div className="applied-types mono">
            {info.found.map((c) => (
              <div key={c.path} className="applied-row">
                <span title={c.path}>{c.path}</span>
                <span>{c.matches ? 'matches' : c.note}</span>
              </div>))}
          </div>
        </>}
        {info.kind !== 'none' && <>
          <div className="row" style={{ marginTop: 8 }}>
            <label>Choose file</label>
            <input type="text" className="mono" value={path} placeholder={pdb ? '/path/to/x.pdb' : '/path/to/x.debug'}
                   onChange={(e) => { setPath(e.target.value); setChecked(null); }}
                   onKeyDown={(e) => { if (e.key === 'Enter') void check(); }} />
            <button className="btn" onClick={check} disabled={!path.trim()}>Check</button>
          </div>
          {checked && <div className={checked.matches ? 'hint' : 'error-box'}>{checked.path}: {checked.matches ? 'matches' : checked.note}</div>}
        </>}
      </>}
      {err && <div className="error-box">{err}</div>}
      <div className="actions">
        {info && info.kind !== 'none' && info.state !== 'declined' && info.state !== 'loaded' &&
          <button className="btn" onClick={decline} title="Don't ask again for this project">Not now</button>}
        <span style={{ flex: 1 }} />
        <button className="btn" onClick={close}>Close</button>
        <button className="btn primary" disabled title="Loading debug info comes in the next version">Load</button>
      </div>
    </Modal>
  );
}
