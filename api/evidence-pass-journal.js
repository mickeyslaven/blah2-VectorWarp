'use strict';

// Append-only sidecar journal for immutable finalized passes and 24h pass
// history. Keeps the hot mutable snapshot compact (< few MB) and eliminates
// multi-megabyte full-history rewrites every persistence interval so nodes can
// run for years without excessive SSD write amplification.

const path = require('path');
const measuredCoverage = require('../html/js/measured_track_coverage');

const JOURNAL_SCHEMA = 'vectorwarp-pass-journal-v1';
const JOURNAL_COMPACT_MAX_BYTES = 24 * 1024 * 1024;
const JOURNAL_COMPACT_INTERVAL_MS = 6 * 60 * 60 * 1000;

function passJournalPath(filename) {
  const parsed = path.parse(filename);
  const base = parsed.ext === '.json' ? parsed.name : parsed.base;
  return path.join(parsed.dir, `${base}.passes.ndjson`);
}

function supportsPassJournal(fileSystem) {
  return Boolean(fileSystem && typeof fileSystem.appendFileSync === 'function' &&
    typeof fileSystem.writeFileSync === 'function' && typeof fileSystem.renameSync === 'function');
}

function encodePassForDisk(pass) {
  if (!pass || typeof pass !== 'object' || !pass.measuredCoverage) return pass;
  const compact = measuredCoverage.compactPassCoverage(pass.measuredCoverage);
  return compact === pass.measuredCoverage ? pass : {...pass, measuredCoverage: compact};
}

function decodePassFromDisk(pass) {
  if (!pass || typeof pass !== 'object' || !pass.measuredCoverage) return pass;
  if (pass.measuredCoverage.v !== 2) return pass;
  const expanded = measuredCoverage.expandPassCoverage(pass.measuredCoverage);
  if (expanded) pass.measuredCoverage = expanded;
  else pass.measuredCoverage = {complete: false, eligible: [], scored: [], measured: []};
  return pass;
}

function journalLine(type, pass) {
  return `${JSON.stringify({t: type, v: encodePassForDisk(pass)})}\n`;
}

function parseJournalContent(text) {
  const historyRows = [], passRows = [];
  let lines = 0;
  let start = 0;
  while (start < text.length) {
    let end = text.indexOf('\n', start);
    if (end < 0) end = text.length;
    const raw = text.slice(start, end).trim();
    start = end + 1;
    if (!raw) continue;
    lines += 1;
    let record;
    try { record = JSON.parse(raw); } catch (_) { continue; }
    if (!record || typeof record !== 'object' || !record.v || typeof record.v !== 'object') continue;
    const decoded = decodePassFromDisk(record.v);
    if (record.t === 'h') historyRows.push(decoded);
    else if (record.t === 'p') passRows.push(decoded);
  }
  return {historyRows, passRows, lines};
}

function dedupePasses(rows) {
  const order = [];
  const byId = new Map();
  for (const pass of rows) {
    const key = pass?.id || `${pass?.siteKey || ''}:${pass?.hex || ''}:${pass?.startedAt || 0}`;
    if (!byId.has(key)) order.push(key);
    byId.set(key, pass);
  }
  return order.map(key => byId.get(key));
}

// Reconstruct passHistory and passes from the append-only journal without
// double-counting passes already rolled into state.rollup at the last hot
// checkpoint. Passes appended after checkpointLastPassId (e.g., before an
// ungraceful crash) are replayed through archivePass if they overflow maxPasses.
function loadPassJournal(fileSystem, filename, state,
    {maxPasses, compactPassSummary, archivePass} = {}) {
  const journalFile = passJournalPath(filename);
  let text;
  let bytes = 0;
  try {
    const stat = fileSystem.statSync(journalFile);
    if (!stat.isFile()) return {loaded: false, lines: 0, bytes: 0, journalFile};
    bytes = stat.size;
    text = fileSystem.readFileSync(journalFile, 'utf8');
  } catch (error) {
    if (error.code === 'ENOENT') return {loaded: false, lines: 0, bytes: 0, journalFile};
    throw error;
  }
  const {historyRows, passRows, lines} = parseJournalContent(text);
  const storeMeta = state.passStore && state.passStore.schema === JOURNAL_SCHEMA ?
    state.passStore : null;
  const dedupedPasses = dedupePasses([...(state.passes || []), ...passRows]);
  const historySeed = [...(state.passHistory || []), ...historyRows];

  if (storeMeta && (storeMeta.checkpointFirstPassId || storeMeta.checkpointLastPassId)) {
    const firstIdx = storeMeta.checkpointFirstPassId ?
      dedupedPasses.findIndex(p => p.id === storeMeta.checkpointFirstPassId) : -1;
    const lastIdx = storeMeta.checkpointLastPassId ?
      dedupedPasses.findIndex(p => p.id === storeMeta.checkpointLastPassId) : -1;
    if (firstIdx >= 0 && lastIdx >= firstIdx) {
      // Passes before firstIdx were already folded into state.rollup before the
      // hot snapshot checkpoint; retain their compact summaries in passHistory
      // without double-counting state.rollup.
      for (let i = 0; i < firstIdx; ++i)
        historySeed.push(compactPassSummary ? compactPassSummary(dedupedPasses[i]) : dedupedPasses[i]);
      state.passHistory = dedupePasses(historySeed);
      state.passes = dedupedPasses.slice(firstIdx, lastIdx + 1);
      // Passes strictly after lastIdx were appended after the last hot snapshot
      // (e.g., crash recovery); append and archive any overflow into rollup.
      for (let i = lastIdx + 1; i < dedupedPasses.length; ++i) {
        state.passes.push(dedupedPasses[i]);
        while (state.passes.length > maxPasses && typeof archivePass === 'function')
          archivePass(state.passes.shift());
      }
      return {loaded: true, lines, bytes, journalFile};
    }
  }
  // Fallback when no checkpoint watermark matches: keep last maxPasses as
  // passes and put older rows into passHistory without double-counting rollup
  // if state.passStore already accounted for them.
  state.passHistory = dedupePasses(historySeed);
  if (storeMeta && dedupedPasses.length > maxPasses) {
    const overflow = dedupedPasses.slice(0, dedupedPasses.length - maxPasses);
    for (const pass of overflow)
      state.passHistory.push(compactPassSummary ? compactPassSummary(pass) : pass);
    state.passHistory = dedupePasses(state.passHistory);
    state.passes = dedupedPasses.slice(-maxPasses);
  } else {
    state.passes = dedupedPasses;
  }
  return {loaded: true, lines, bytes, journalFile};
}

function appendJournalLinesSync(fileSystem, filename, lines) {
  if (!lines.length) return 0;
  const journalFile = passJournalPath(filename);
  const payload = lines.join('');
  fileSystem.mkdirSync(path.dirname(journalFile), {recursive: true});
  fileSystem.appendFileSync(journalFile, payload, {mode: 0o640});
  return Buffer.byteLength(payload);
}

async function appendJournalLinesAsync(fileSystem, filename, lines) {
  if (!lines.length) return 0;
  const journalFile = passJournalPath(filename);
  const payload = lines.join('');
  await fileSystem.promises.mkdir(path.dirname(journalFile), {recursive: true});
  await fileSystem.promises.appendFile(journalFile, payload, {mode: 0o640});
  return Buffer.byteLength(payload);
}

function compactJournalSync(fileSystem, filename, passes, passHistory) {
  const journalFile = passJournalPath(filename);
  const parts = [];
  for (let i = 0; i < passHistory.length; ++i) parts.push(journalLine('h', passHistory[i]));
  for (let i = 0; i < passes.length; ++i) parts.push(journalLine('p', passes[i]));
  const payload = parts.join('');
  fileSystem.mkdirSync(path.dirname(journalFile), {recursive: true});
  const temporary = `${journalFile}.tmp-${process.pid}`;
  fileSystem.writeFileSync(temporary, payload, {mode: 0o640});
  fileSystem.renameSync(temporary, journalFile);
  return {lines: parts.length, bytes: Buffer.byteLength(payload)};
}

async function compactJournalAsync(fileSystem, filename, passes, passHistory, isClosed = () => false) {
  const yieldTurn = () => new Promise(resolve => setImmediate(resolve));
  const journalFile = passJournalPath(filename);
  const parts = new Array(passHistory.length + passes.length);
  let idx = 0;
  for (let i = 0; i < passHistory.length; ++i) {
    parts[idx++] = journalLine('h', passHistory[i]);
    if (idx % 64 === 0) await yieldTurn();
  }
  for (let i = 0; i < passes.length; ++i) {
    parts[idx++] = journalLine('p', passes[i]);
    if (idx % 64 === 0) await yieldTurn();
  }
  if (isClosed()) return null;
  const payload = parts.join('');
  await fileSystem.promises.mkdir(path.dirname(journalFile), {recursive: true});
  const temporary = `${journalFile}.tmp-${process.pid}-bg`;
  await fileSystem.promises.writeFile(temporary, payload, {mode: 0o640});
  if (isClosed()) {
    await fileSystem.promises.rm(temporary, {force: true}).catch(() => {});
    return null;
  }
  await fileSystem.promises.rename(temporary, journalFile);
  return {lines: parts.length, bytes: Buffer.byteLength(payload)};
}

function shouldCompactJournal({lines, bytes, compactedBytes = 0, retainedCount,
    lastCompactedAt, now, forceRewrite}) {
  if (forceRewrite) return true;
  if (lines <= retainedCount) return false;
  const byteThreshold = Math.max(JOURNAL_COMPACT_MAX_BYTES, compactedBytes * 2);
  if (bytes > byteThreshold) return true;
  if (lines > Math.max(1000, retainedCount * 2)) return true;
  if (Number.isFinite(lastCompactedAt) && now - lastCompactedAt >= JOURNAL_COMPACT_INTERVAL_MS)
    return true;
  return false;
}

function buildPassStoreMeta(filename, passes, passHistory, compactedAt, compactedBytes = 0) {
  return {
    schema: JOURNAL_SCHEMA,
    file: path.basename(passJournalPath(filename)),
    passesCount: passes.length,
    historyCount: passHistory.length,
    checkpointFirstPassId: passes[0]?.id || null,
    checkpointLastPassId: passes.length ? (passes[passes.length - 1]?.id || null) : null,
    compactedAt: compactedAt || null,
    compactedBytes: compactedBytes || 0
  };
}

module.exports = {
  JOURNAL_SCHEMA,
  JOURNAL_COMPACT_MAX_BYTES,
  JOURNAL_COMPACT_INTERVAL_MS,
  passJournalPath,
  supportsPassJournal,
  encodePassForDisk,
  decodePassFromDisk,
  journalLine,
  loadPassJournal,
  appendJournalLinesSync,
  appendJournalLinesAsync,
  compactJournalSync,
  compactJournalAsync,
  shouldCompactJournal,
  buildPassStoreMeta
};
