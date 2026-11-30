import assert from 'node:assert/strict';
import { spawn, spawnSync, execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { chmodSync, closeSync, lstatSync, mkdirSync, mkdtempSync, openSync, readFileSync, readSync, readdirSync, rmSync, symlinkSync, writeFileSync } from 'node:fs';
import os from 'node:os';
import path from 'node:path';

const [probe, admitted, admittedDigest] = process.argv.slice(2);
if (!probe || Boolean(admitted) !== Boolean(admittedDigest)) {
  throw Error('usage: node tests/test-import-ingress.mjs INGRESS_PROBE [ADMITTED_FIXTURE TRUSTED_SHA256]');
}
const scratch = mkdtempSync(path.join(os.tmpdir(), 'fastchat-import-ingress-'));
const refused = 1;
const exists = 2;
const overBudget = 4;
const ioFailure = 5;
let cases = 0;

function directory(parent, name) {
  const result = path.join(parent, name);
  mkdirSync(result, { mode: 0o700 });
  return result;
}

function write(parent, name, bytes) {
  writeFileSync(path.join(parent, name), bytes, { mode: 0o600 });
}

function fixture(name) {
  const root = directory(scratch, name);
  const body = Buffer.from([0x66, 0, 0x0d, 0x0a, 0xff]);
  const bodyHash = createHash('sha256').update(body).digest('hex');
  const files = new Map([
    ['format', 'conversation-files 1\n'], ['first', 'm\n'], ['last', 'm\n'], ['count', '1\n'], ['nodes', '1\n'],
    ['source/url', 'https://example.invalid/fixture'], ['source/scope', 'synthetic fixture\n'],
    ['messages/m/body', body], ['messages/m/meta', 'message 1\nrole machine\nprevious -\nnext -\nparent none\n' +
       `exchange m\nprevious-exchange -\nnext-exchange -\nstate complete\nbytes ${body.length}\nsha256 ${bodyHash}\n`],
    ['messages/m/x-extra', Buffer.from([0xfe, 0])], ['x-extra', 'root extension\n']
  ]);
  directory(root, 'source');
  directory(directory(root, 'messages'), 'm');
  const hash = createHash('sha256');
  let size = 0;
  for (const name of [...files.keys()].sort()) {
    const contents = files.get(name);
    const length = Buffer.byteLength(contents);
    hash.update(`${Buffer.byteLength(name)}:${name}${length}:`).update(contents);
    write(root, name, contents);
    size += length;
  }
  const digest = hash.digest('hex');
  write(root, 'snapshot', `${digest}\n`);
  write(root, 'complete', 'complete 1\n');
  return { root, digest, size: size + 65 + 11 };
}

function list(root) {
  return readdirSync(root).sort();
}

function digestFile(filename) {
  const descriptor = openSync(filename, 'r');
  const hash = createHash('sha256');
  const buffer = Buffer.alloc(4096);
  try {
    for (let count; (count = readSync(descriptor, buffer)) > 0;) hash.update(buffer.subarray(0, count));
    return hash.digest('hex');
  } finally {
    closeSync(descriptor);
  }
}

function check(source, destination, result, { budget = source.size, digest = source.digest, fault } = {}) {
  const arguments_ = [source.root, destination, digest, String(budget)];
  if (fault) arguments_.push(fault);
  const run = spawnSync(probe, arguments_, { encoding: 'utf8', timeout: 30_000 });
  if (run.error) throw run.error;
  assert.equal(run.status, result ? 1 : 0, run.stderr);
  assert.equal(run.stdout.trim(), String(result));
  cases++;
}

function compareTree(input, output) {
  assert.deepEqual(list(output), list(input));
  for (const name of list(input)) {
    const sourcePath = path.join(input, name);
    const outputPath = path.join(output, name);
    const source = lstatSync(sourcePath);
    const status = lstatSync(outputPath);
    if (source.isDirectory()) {
      assert.equal(status.mode & 0o777, 0o700);
      compareTree(sourcePath, outputPath);
    } else {
      assert.equal(status.mode & 0o777, 0o400);
      assert.equal(status.nlink, 1);
      if (status.dev === source.dev) assert.notEqual(status.ino, source.ino);
      assert.equal(status.size, source.size);
      assert.equal(digestFile(outputPath), digestFile(sourcePath));
    }
  }
}

function concurrent(source, store) {
  return new Promise((resolve, reject) => {
    const child = spawn(probe, [source.root, store, source.digest, String(source.size)]);
    let output = '';
    child.stdout.setEncoding('utf8').on('data', part => { output += part; });
    child.on('error', reject);
    child.on('close', status => resolve([status, output.trim()]));
  });
}

try {
  const clean = fixture('clean');
  const store = directory(scratch, 'store');
  check(clean, store, 0);
  assert.deepEqual(list(store), [clean.digest]);
  const committed = path.join(store, clean.digest);
  compareTree(clean.root, committed);
  assert.equal(lstatSync(path.join(clean.root, 'messages/m/body')).mode & 0o777, 0o600);
  check(clean, store, exists);
  assert.deepEqual(list(store), [clean.digest]);
  chmodSync(path.join(committed, 'x-extra'), 0o600);
  write(committed, 'x-extra', 'old bytes');
  chmodSync(path.join(committed, 'x-extra'), 0o400);
  check(clean, store, exists);
  assert.equal(readFileSync(path.join(committed, 'x-extra'), 'utf8'), 'old bytes');
  assert.deepEqual(list(store), [clean.digest]);

  const empty = directory(scratch, 'empty');
  const orphan = directory(empty, '.incoming-other-owner');
  write(orphan, 'sentinel', 'leave orphan untouched');
  check(clean, empty, overBudget, { budget: clean.size - 1 });
  check(clean, empty, refused, { digest: '0'.repeat(64) });
  check(clean, empty, ioFailure, { fault: 'limit' });
  assert.deepEqual(list(empty), ['.incoming-other-owner']);
  assert.equal(readFileSync(path.join(orphan, 'sentinel'), 'utf8'), 'leave orphan untouched');

  const escaped = fixture('escaped');
  const outside = path.join(scratch, 'must-remain');
  writeFileSync(outside, 'must remain untouched');
  rmSync(path.join(escaped.root, 'messages/m/body'));
  symlinkSync(outside, path.join(escaped.root, 'messages/m/body'));
  check(escaped, empty, refused);
  assert.equal(readFileSync(outside, 'utf8'), 'must remain untouched');
  const fifo = fixture('fifo');
  const pipe = path.join(fifo.root, 'messages/m/body');
  rmSync(pipe);
  execFileSync('mkfifo', ['-m', '600', pipe]);
  check(fifo, empty, refused);
  const shape = fixture('shape');
  directory(shape.root, 'unknown');
  check(shape, empty, refused);
  const incomplete = fixture('incomplete');
  rmSync(path.join(incomplete.root, 'complete'));
  check(incomplete, empty, refused);
  const altered = fixture('altered');
  write(altered.root, 'messages/m/body', Buffer.from([0x67, 0, 0x0d, 0x0a, 0xff]));
  check(altered, empty, refused);
  const oversized = fixture('oversized');
  write(oversized.root, 'messages/m/meta', Buffer.alloc(1025));
  check(oversized, empty, overBudget, { budget: 100000 });
  assert.deepEqual(list(empty), ['.incoming-other-owner']);
  check(clean, clean.root, refused);

  const raceStore = directory(scratch, 'race');
  const race = await Promise.all([concurrent(clean, raceStore), concurrent(clean, raceStore)]);
  assert.deepEqual(race.sort(), [[0, '0'], [1, String(exists)]]);
  assert.deepEqual(list(raceStore), [clean.digest]);
  cases++;
  const killed = directory(scratch, 'killed');
  const processDeath = spawnSync(probe, [clean.root, killed, clean.digest, String(clean.size), 'kill']);
  assert.equal(processDeath.signal, 'SIGXFSZ');
  const fragments = list(killed);
  assert.equal(fragments.length, 1);
  assert.match(fragments[0], /^\.incoming-ingress-/);
  assert.equal(list(path.join(killed, fragments[0])).includes('complete'), false);
  cases++;

  console.log(`PASS staged import cases (${cases})`);
  if (admitted) {
    const full = directory(scratch, 'external-fixture');
    check({ root: admitted, digest: admittedDigest, size: 128 * (1 << 20) }, full, 0);
    compareTree(admitted, path.join(full, admittedDigest));
    console.log(`PASS actual admitted fixture copy and publication ${admittedDigest}`);
  }
} finally {
  rmSync(scratch, { recursive: true, force: true });
}
