import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, statSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const [probe, store, oraclePath] = process.argv.slice(2);
assert.equal(process.argv.length, 5, 'usage: node tests/import_view.mjs PROBE SNAPSHOT_STORE ORACLE_JSON');
const oracle = JSON.parse(readFileSync(oraclePath, 'utf8'));
const state = mkdtempSync(join(tmpdir(), 'fastchat-view-'));
const journal = join(state, 'live');
const reading = join(state, 'reader');
const cursor = join(reading, 'imported-position');
const sentinel = join(journal, 'history.events');
try {
  mkdirSync(reading, { mode: 0o700 });
  mkdirSync(journal, { mode: 0o700 });
  writeFileSync(sentinel, 'live journal stays private and unchanged', { mode: 0o600 });
  const call = (directory, status, ...args) => {
    const child = spawnSync(probe, [store, directory, directory, reading, ...args], { encoding: 'utf8', timeout: 5000 });
    assert.ifError(child.error);
    assert.equal(child.signal, null);
    assert.equal(child.status, status, child.stderr);
    return child.stdout.trimEnd().split('\t');
  };
  const primary = (...args) => call(oracle.snapshot, ...args);
  assert.equal(primary(0, 'first')[0], 'lead');
  primary(1, 'restore');
  const resume = oracle.resumePosition;
  const saved = primary(0, 'seed', resume.message, String(resume.byteOffset));
  assert.equal(statSync(cursor).mode & 0o777, 0o600);
  assert.equal(saved[1], String(resume.byteOffset));
  assert.deepEqual(primary(0, 'restore'), saved);
  assert.equal(primary(0, 'previous-page')[1], String(resume.nominalImportedCut - 4093));
  assert.equal(primary(0, 'next-page')[1], String(resume.nominalImportedCut + 4093));
  assert.equal(primary(0, 'start-page')[1], '0');
  assert.equal(primary(0, 'previous-exchange')[0], 'first-prompt');
  assert.deepEqual(primary(0, 'next-message'), ['reply-opaque', '0', '46', '1', '1']);
  call(oracle.replacementSnapshot, 3, 'restore');
  primary(2, 'seed', oracle.offBranch.message, '0');
  assert.deepEqual(primary(0, 'restore'), saved);
  writeFileSync(cursor, '');
  primary(3, 'restore');
  assert.equal(readFileSync(sentinel, 'utf8'), 'live journal stays private and unchanged');
} finally {
  rmSync(state, { force: true, recursive: true });
}
console.log('PASS fresh-process cursor, late bidirectional pages, snapshot refusal, opaque message and neighboring live data');
