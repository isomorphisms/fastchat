import assert from 'node:assert/strict';
import { spawnSync, execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { chmodSync, linkSync, mkdirSync, mkdtempSync, rmSync, symlinkSync, writeFileSync } from 'node:fs';
import os from 'node:os';
import path from 'node:path';

const [probe, knownRoot, knownDigest] = process.argv.slice(2);
if (!probe || (Boolean(knownRoot) !== Boolean(knownDigest))) {
  throw Error('usage: node tests/import_snapshot.mjs IMPORT_SNAPSHOT_CHECK [ADMITTED_TREE TRUSTED_SHA256]');
}
const scratch = mkdtempSync(path.join(os.tmpdir(), 'fastchat-import-snapshot-'));
const layout = 1;
const mismatch = 2;
const limit = 3;
let cases = 0;

function check(root, expected, result) {
  const run = spawnSync(probe, [root, expected], { encoding: 'utf8', timeout: 30_000 });
  if (run.error) throw run.error;
  assert.equal(run.status, result ? 1 : 0, run.stderr);
  assert.equal(run.stdout.trim(), String(result));
  cases++;
}

function fixture(name) {
  const root = path.join(scratch, name);
  mkdirSync(root, { mode: 0o700 });
  const put = (relative, bytes) => writeFileSync(path.join(root, relative), bytes, { mode: 0o400 });
  for (const relative of ['source', 'messages', 'messages/m', 'messages/m0', 'messages/m-']) {
    mkdirSync(path.join(root, relative), { mode: 0o700 });
  }
  const content = new Map([
    ['format', 'conversation-files 1\n'], ['first', '-\n'], ['last', '-\n'], ['count', '0\n'], ['nodes', '3\n'],
    ['source/url', 'https://example.invalid/fastchat/synthetic'], ['source/scope', 'synthetic unselected nodes\n'],
    ['x-root', ':\r\n'], ['messages/m/x-source', 'opaque extension']
  ]);
  for (const [name, body] of [['m', 'abc'], ['m0', ''], ['m-', Buffer.from([0x23, 0, 13, 10, 0xff])]]) {
    const sha256 = createHash('sha256').update(body).digest('hex');
    content.set(`messages/${name}/body`, body);
    content.set(`messages/${name}/meta`, 'message 1\nrole other\nprevious -\nnext -\nparent none\n' +
      `exchange -\nprevious-exchange -\nnext-exchange -\nstate unknown\nbytes ${Buffer.byteLength(body)}\nsha256 ${sha256}\n`);
  }
  for (const [relative, bytes] of content) put(relative, bytes);
  function seal() {
    // Sort complete relative paths, independently of the native tree walk.
    const digest = createHash('sha256');
    const files = [...content.keys()].map(name => Buffer.from(name)).sort(Buffer.compare);
    for (const filename of files) {
      const body = content.get(String(filename));
      digest.update(`${filename.length}:`).update(filename);
      digest.update(`${Buffer.byteLength(body)}:`).update(body);
    }
    const sha256 = digest.digest('hex');
    replace('snapshot', sha256 + '\n');
    replace('complete', 'complete 1\n');
    return sha256;
  }
  function replace(relative, bytes) {
    rmSync(path.join(root, relative), { force: true });
    put(relative, bytes);
  }
  return { root, digest: seal(), content, seal, put, replace };
}

try {
  const clean = fixture('clean');
  check(clean.root, clean.digest, 0);
  check(clean.root, clean.digest.toUpperCase(), mismatch);
  const altered = fixture('altered');
  altered.replace('messages/m/body', 'ABC');
  check(altered.root, altered.digest, mismatch);
  const replacement = fixture('self-asserted');
  replacement.replace('messages/m/body', 'ABC');
  replacement.content.set('messages/m/body', 'ABC');
  // A digest offered by altered bytes still cannot override the trusted one.
  replacement.seal();
  check(replacement.root, replacement.digest, mismatch);
  const incomplete = fixture('incomplete');
  rmSync(path.join(incomplete.root, 'complete'));
  check(incomplete.root, incomplete.digest, layout);
  const badControl = fixture('control');
  badControl.replace('complete', 'completE 1\n');
  check(badControl.root, badControl.digest, mismatch);
  const badDirectory = fixture('directory');
  chmodSync(path.join(badDirectory.root, 'messages'), 0o755);
  check(badDirectory.root, badDirectory.digest, layout);
  const symlink = fixture('symlink');
  rmSync(path.join(symlink.root, 'source/url'));
  symlinkSync(path.join(symlink.root, 'source/scope'), path.join(symlink.root, 'source/url'));
  check(symlink.root, symlink.digest, layout);
  const hardlink = fixture('hardlink');
  linkSync(path.join(hardlink.root, 'source/url'), path.join(hardlink.root, 'x-incoming'));
  check(hardlink.root, hardlink.digest, layout);
  const fifo = fixture('fifo');
  rmSync(path.join(fifo.root, 'source/url'));
  execFileSync('mkfifo', ['-m', '400', path.join(fifo.root, 'source/url')]);
  check(fifo.root, fifo.digest, layout);
  const writable = fixture('writable');
  chmodSync(path.join(writable.root, 'messages/m/body'), 0o600);
  check(writable.root, writable.digest, layout);
  const unexpected = fixture('layout');
  mkdirSync(path.join(unexpected.root, 'messages/empty-node'), { mode: 0o700 });
  check(unexpected.root, unexpected.digest, layout);
  const metadata = fixture('large-meta');
  metadata.replace('messages/m/meta', Buffer.alloc(1025, 0x41));
  check(metadata.root, metadata.digest, limit);
  const tooMany = fixture('many-names');
  for (let index = 0; index < 128; index++) tooMany.put(`x-slot-${index}`, '');
  check(tooMany.root, tooMany.digest, limit);
  console.log(`PASS sealed v1 verifier cases (${cases})`);
  if (knownRoot) {
    check(knownRoot, knownDigest, 0);
    console.log(`PASS independently admitted host fixture ${knownDigest}`);
  }
} finally {
  rmSync(scratch, { recursive: true, force: true });
}
