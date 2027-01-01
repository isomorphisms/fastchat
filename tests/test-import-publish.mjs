import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { chmod, cp, lstat, mkdir, mkdtemp, readFile, readdir, rm, symlink, unlink, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { promisify } from 'node:util';

const [probe, fixture, digest, ...extra] = process.argv.slice(2);
if (!digest || extra.length || !path.isAbsolute(probe) || !path.isAbsolute(fixture) ||
    !/^[0-9a-f]{64}$/.test(digest)) {
  throw Error('usage: node test-import-publish.mjs PROBE ABSOLUTE_ADMITTED_FIXTURE TRUSTED_SHA256');
}

const invoke = promisify(execFile);
async function publish(store, stage, expectedDigest = digest) {
  try {
    const { stdout } = await invoke(probe, [store, stage, expectedDigest]);
    assert.equal(stdout.trim(), '0');
    return 0;
  } catch (error) {
    if (error.code !== 1 || !/^[1-4]$/.test(error.stdout?.trim())) throw error;
    return Number(error.stdout.trim());
  }
}

const temporary = await mkdtemp(path.join(tmpdir(), 'import-publication-test-'));
try {
  const store = path.join(temporary, 'store');
  await mkdir(store, { mode: 0o700 });
  const live = path.join(temporary, 'history.events');
  await writeFile(live, 'untouched live data\n', { mode: 0o600 });
  const published = path.join(store, digest);

  async function makeStage(name) {
    const target = path.join(store, name);
    await cp(fixture, target, { recursive: true, errorOnExist: true, force: false });
    return target;
  }

  const partial = await makeStage('.incoming-partial');
  await unlink(path.join(partial, 'complete'));
  assert.equal(await publish(store, '.incoming-partial'), 1);
  assert.deepEqual(await readdir(store), ['.incoming-partial']);
  await rm(partial, { recursive: true });

  const invalid = await makeStage('.incoming-invalid');
  assert.equal(await publish(store, '.incoming-invalid', '0'.repeat(64)), 1);
  await symlink(invalid, path.join(store, '.incoming-link'));
  assert.equal(await publish(store, '.incoming-link'), 1);
  assert.equal(await publish(store, '../store/.incoming-invalid'), 1);
  assert.equal(await publish(store, '.incoming-invalid', 'A'.repeat(64)), 1);
  await chmod(store, 0o750);
  assert.equal(await publish(store, '.incoming-invalid'), 1);
  await chmod(store, 0o700);
  assert.deepEqual((await readdir(store)).sort(), ['.incoming-invalid', '.incoming-link']);
  await rm(invalid, { recursive: true });
  await unlink(path.join(store, '.incoming-link'));

  const collision = await makeStage('.incoming-collision');
  await mkdir(published, { mode: 0o700 });
  const original = await lstat(published);
  // A plain renaming implementation would overwrite this empty directory.
  assert.equal(await publish(store, '.incoming-collision'), 2);
  assert.equal((await lstat(published)).ino, original.ino);
  assert.deepEqual(await readdir(published), []);
  await rm(published, { recursive: true });
  await rm(collision, { recursive: true });

  const first = await makeStage('.incoming-first');
  const second = await makeStage('.incoming-second');
  const [firstInode, secondInode] = await Promise.all([lstat(first), lstat(second)]);
  assert.deepEqual((await readdir(store)).sort(), ['.incoming-first', '.incoming-second']);
  const results = await Promise.all([publish(store, '.incoming-first'), publish(store, '.incoming-second')]);
  assert.deepEqual(results.toSorted(), [0, 2]);
  const winner = results[0] === 0 ? firstInode : secondInode;
  const runnerUp = results[0] === 0 ? '.incoming-second' : '.incoming-first';
  assert.equal((await lstat(published)).ino, winner.ino);
  assert.deepEqual((await readdir(store)).sort(), [runnerUp, digest].sort());
  assert.equal(await publish(store, runnerUp), 2);
  assert.equal((await lstat(published)).ino, winner.ino);
  assert.equal(await readFile(path.join(published, 'snapshot'), 'ascii'), digest + '\n');
  assert.equal(await readFile(path.join(published, 'complete'), 'ascii'), 'complete 1\n');
  assert.deepEqual(await readFile(path.join(published, 'messages/reply-opaque/body')),
    await readFile(path.join(fixture, 'messages/reply-opaque/body')));
  assert.equal(await readFile(live, 'ascii'), 'untouched live data\n');
  console.log('PASS refusal, no-overwrite collision, parallel publication, retry, and unchanged adjacent live data');
} finally {
  await rm(temporary, { recursive: true, force: true });
}
