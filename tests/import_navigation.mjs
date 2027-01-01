import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const [probe, store, oracleFile] = process.argv.slice(2);
assert.equal(process.argv.length, 5, 'usage: node tests/import_navigation.mjs PROBE SNAPSHOT_STORE ORACLE_JSON');
const oracle = JSON.parse(readFileSync(oracleFile, 'utf8'));
assert.equal(oracle.format, 'fastchat-synthetic-reader-oracle 1');
const run = (root, directory, expected, ...args) => {
  const call = spawnSync(probe, [root, directory, expected, ...args], { encoding: 'utf8', timeout: 5000 });
  assert.ifError(call.error);
  assert.equal(call.signal, null);
  return call;
};
const expect = (call, status, output) => {
  assert.equal(call.status, status, call.stderr);
  if (output !== undefined) assert.equal(call.stdout.trimEnd(), output);
};
const current = (...args) => run(store, oracle.snapshot, oracle.snapshot, ...args);
expect(current(), 0, 'lead\treply-empty\t7\t8');
expect(current('reply-long'), 0, 'reply-long\tquestion\t67108864\t1\t0');
expect(current('reply-empty'), 0, 'reply-empty\tnext-prompt\t0\t1\t0');
expect(current(oracle.offBranch.message), 2);
expect(current('-'), 3);
expect(current('../question'), 3);
expect(run(store, oracle.replacementSnapshot, oracle.snapshot), 3);
expect(run(store, oracle.replacementSnapshot, oracle.replacementSnapshot), 0, 'lead\treply-empty\t7\t8');
let checks = 0;
for (const [message, links] of Object.entries(oracle.navigation)) {
  for (const [direction, expected] of Object.entries(links)) {
    expect(current(message, direction), 0, expected);
    checks++;
  }
}

// These scratch mutations exercise the reader's local checked contract. They
// deliberately bypass admission and are never passed off as admitted trees.
const scratch = mkdtempSync(join(tmpdir(), 'fastchat-nav-'));
try {
  const root = join(scratch, oracle.snapshot);
  const test = (...args) => run(scratch, oracle.snapshot, oracle.snapshot, ...args);
  const original = join(store, oracle.snapshot);
  const put = (name, bytes) => {
    const path = join(root, name);
    rmSync(path, { force: true });
    writeFileSync(path, bytes, { mode: 0o400 });
  };
  for (const id of ['first-prompt', 'question']) mkdirSync(join(root, 'messages', id), { recursive: true, mode: 0o700 });
  for (const name of ['format', 'complete', 'snapshot', 'first', 'last', 'count', 'nodes'])
    put(name, readFileSync(join(original, name)));
  const firstPath = 'messages/first-prompt/meta';
  const nextPath = 'messages/question/meta';
  const first = readFileSync(join(original, firstPath), 'utf8');
  const next = readFileSync(join(original, nextPath), 'utf8');
  put(firstPath, first);
  put(nextPath, next);
  expect(test('first-prompt', 'next-message'), 0, 'question');
  put(nextPath, next.replace('previous first-prompt\n', 'previous -\n'));
  expect(test('first-prompt', 'next-message'), 3);
  put(nextPath, next + '\n');
  expect(test('first-prompt', 'next-message'), 3);
  put(nextPath, next);
  put('messages/question/body', 'wrong extent');
  expect(test('question'), 3);
  put('count', '07\n');
  expect(test(), 3);
  put('count', '7\n' + 'X'.repeat(128));
  expect(test(), 3);
} finally {
  rmSync(scratch, { force: true, recursive: true });
}
console.log(`PASS ${checks} reciprocal selected message/exchange operations, bounded metadata, alternate refusal and snapshot binding`);
