'use strict';
// Replay the real receipt in memory, changing one obligation at a time.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {checkProbe,checkWire} = require('./observations.js');
const [directory,protocol,phase] = process.argv.slice(2);
const read = file => fs.readFileSync(path.join(directory,file),'utf8');
function reject(label, check, original, changed, why) {
  check(original);
  assert.notEqual(original,changed,'mutation must apply: '+label);
  assert.throws(()=>check(changed),why,label);
  console.log('REJECT',label);
}
function wire(name) {
  const check = text => checkWire(name, protocol,text);
  const log = read(name+'.server.tsv');
  const lines = log.match(/^request\t.*$/gm);
  const last = lines.at(-1);
  reject('duplicate POST '+name,check,log,log+last+'\n',/server POST count/);
  reject('absent POST '+name,check,log,log.replace(last,''),/server POST count/);
  reject('wrong body '+name,check,log,log.replace(last,last.replace(/"prompt":"[^"]+"/,'"prompt":"changed"')),/exact body/);
  if (lines.length === 4)
    reject('equal count replacement '+name,check,log,log.replace(last,lines[2]),/complete request bodies/);
  if (name === 'core' || name === 'path-loss-retry')
    reject('all submissions missing '+name,check,log,log.replace(/^request\t.*$/gm,''),/server POST count/);
}
if (phase === 'loss') {
  wire('path-loss-retry');
} else {
  wire('multiplex');
  wire('core');
  wire('loss-retry');
  const input = read('multiplex.tsv');
  const check = text => checkProbe('multiplex',protocol,text);
  const without = r => input.replace(r,'');
  reject('missing request 1 data',check,input,without(/^event\t1\t1\t2\t.*\n/gm).replace(/post_event_steps=\d+/,'post_event_steps=6'),/ordered data/);
  reject('foreign payload',check,input,input.replace('alpha:1:0','beta:2:0'),/ordered data/);
  reject('swapped replies',check,input,input.replace(/alpha:1|beta:2/g,t=>t==='alpha:1'?'beta:2':'alpha:1'),/ordered data/);
  reject('reordered chunks',check,input,input.replace(/beta:2:[02]/g,t=>t.endsWith('0')?'beta:2:2':'beta:2:0'),/ordered data/);
  reject('absent clock',check,input,without(/\theader_us=\d+/),/required field header_us/);
  reject('impossible first text',check,input,input.replace(/text_us=\d+/,'text_us=-1'),/clock order/);
  const retry = read('loss-retry.tsv');
  reject('stale attempt',s=>checkProbe('loss-retry',protocol,s),retry,
    retry.replace('event\t1\t3\t2\t','event\t1\t1\t2\t'),/terminal|chunk|ordered data/);
  const large = read('slow-consumer.tsv');
  reject('shortened large record',s=>checkProbe('slow-consumer',protocol,s),large,
    large.replace('xxxx','x'),/ordered data/);
  const rows = input.split('\n');
  const i = rows.findIndex(r=>r.endsWith('alpha:1:1')), j = rows.findIndex(r=>r.endsWith('beta:2:1'));
  const groups = [1,2].map(n=>rows.filter(r=>r.startsWith('event\t'+n+'\t')));
  assert.ok(i>=0 && j>=0);
  const interleaved = groups[1].flatMap((r,k)=>[r,groups[0][k]]);
  check([...interleaved,...rows.filter(r=>!r.startsWith('event\t'))].join('\n'));
  console.log('PASS legal cross-stream interleaving');
}
