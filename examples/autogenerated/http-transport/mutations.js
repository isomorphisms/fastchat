'use strict';
// Replay the real receipt in memory, changing one obligation at a time.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {checkProbe,checkWire} = require('./observations.js');
const [directory,protocol,phase] = process.argv.slice(2);
const read = file => fs.readFileSync(path.join(directory,file),'utf8');
if (protocol === 'retry-source') {
  const source = read('FastChatCore.idric');
  const pair = /\(append_event\s+canonical_event\s+\(append_event \(retry_requested wanted\) log\)\)/g;
  assert.equal(source.match(pair)?.length,1,'expected one retry append');
  const changes = {
    missing: '(append_event canonical_event log)',
    duplicate: '(append_event canonical_event (append_event (retry_requested wanted) (append_event (retry_requested wanted) log)))',
    reversed: '(append_event (retry_requested wanted) (append_event canonical_event log))'
  };
  for (const [name,line] of Object.entries(changes)) {
    const out = path.join(directory,name);
    fs.mkdirSync(out);
    fs.writeFileSync(path.join(out,'FastChatCore.idric'),source.replace(pair,line));
    fs.writeFileSync(path.join(out,'FastChatCoreTests.idric'),read('FastChatCoreTests.idric'));
  }
  process.exit(0);
}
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
  if (name === 'loss-retry' || name === 'path-loss-retry') {
    const early = log.replace(/^paired-loss\t.*\n/m,'').replace(lines[1],'paired-loss\t'+lines[0].split('\t')[1]+'\n'+lines[1]);
    reject('premature interruption '+name,check,log,early,/loss barrier order/);
  }
  reject('duplicate POST '+name,check,log,log+last+'\n',/server POST count/);
  reject('absent POST '+name,check,log,log.replace(last,''),/server POST count/);
  reject('wrong body '+name,check,log,log.replace(last,last.replace(/"prompt":"[^"]+"/,'"prompt":"changed"')),/exact body/);
  if (lines.length === 4)
    reject('equal count replacement '+name,check,log,log.replace(last,lines[2]),/complete request bodies/);
  if (name === 'core' || name === 'path-loss-retry')
    reject('all submissions missing '+name,check,log,log.replace(/^request\t.*$/gm,''),/server POST count/);
  if (name === 'core' || name === 'path-loss-retry') {
    const session = log.match(/^session\t.*$/gm).at(-1);
    reject('no reconnect '+name,check,log,log.replace(session,''),/session count/);
  }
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
  reject('wrong completion marker',check,input,input.replace('[DONE]','[ERROR]'),/terminal payload/);
  for (const [name,code] of [['cancel','4'],['loss-retry','6']]) {
    const original = read(name+'.tsv');
    const verify = text=>checkProbe(name,protocol,text);
    const marker = 'event\t1\t1\t'+code+'\t';
    reject('spurious completion after '+name,verify,original,
      original.replace(marker,marker+'[DONE]'),/terminal payload/);
    if (code === '4')
      reject('missing cancellation time',verify,original,
        original.replace(/^cancel_latency_ms\t.*\n/m,''),/cancellation latency/);
  }
  for (const field of ['first_text_us=-500','attempt=99','protocol=3']) {
    reject('unexpected summary column '+field,check,input,
      input.replace('metrics\t','metrics\t'+field+'\t'),/invalid field/);
    reject('unexpected timing column '+field,check,input,
      input.replace('timing\t1\t1\t','timing\t1\t1\t'+field+'\t'),/invalid field/);
  }
  reject('first byte after terminal',check,input,
    input.replace(/transfer_start_us=\d+/,'transfer_start_us=99999999999'),/first byte attribution/);
  for (const field of ['ru_maxrss_kib','active_rss_kib','idle_rss_kib']) {
    const sample = new RegExp(field+'=-?[0-9]+');
    check(input.replace(sample,field+'=-1'));
    reject('negative '+field,check,input,input.replace(sample,field+'=-90'),/invalid RSS/);
  }
  const {pairedRss,workloads} = require('./compare.js');
  const sample = value=>({active_rss_kib:value,idle_rss_kib:42,ru_maxrss_kib:-1});
  const controls = [[10,20],[100,-1],[-1,400],[0,30]]
    .map(([left,right])=>({2:sample(left),3:sample(right)}));
  const table = pairedRss(Object.fromEntries(workloads.map(name=>[name,controls])));
  assert.deepEqual(table.filter(row=>row[0]==='multiplex'),[
    ['multiplex','ru_maxrss_kib',0,4,'NA','NA'],
    ['multiplex','active_rss_kib',2,4,5,25],
    ['multiplex','idle_rss_kib',4,4,42,42]
  ]);
  console.log('PASS matched RSS counts, asymmetric missing samples and zero');
  reject('swapped replies',check,input,input.replace(/alpha:1|beta:2/g,t=>t==='alpha:1'?'beta:2':'alpha:1'),/ordered data/);
  reject('reordered chunks',check,input,input.replace(/beta:2:[02]/g,t=>t.endsWith('0')?'beta:2:2':'beta:2:0'),/ordered data/);
  reject('absent clock',check,input,without(/\theader_us=\d+/),/required field header_us/);
  reject('impossible first text',check,input,input.replace(/text_us=\d+/,'text_us=-1'),/clock order/);
  for (const name of ['late-first','late-second']) {
    const source = read(name+'.tsv');
    const clocks = source.match(/transfer_start_us=\d+/g);
    assert.equal(clocks.length,2);
    reject('swapped first bytes '+name,s=>checkProbe(name,protocol,s),source,
      source.replace(/transfer_start_us=\d+/g,()=>clocks.pop()),/first byte attribution/);
  }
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
