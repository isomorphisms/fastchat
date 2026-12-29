'use strict';
// Fixture expectations live outside both protocol servers and the probe.
const assert = require('node:assert/strict');
const stream = '/stream';
const cases = {
  multiplex: [stream, stream, 'normal'],
  cancel: [stream, stream, 'cancel'],
  reset: ['/reset', stream, 'normal'],
  'loss-retry': ['/close', '/peer', 'retry'],
  incomplete: ['/incomplete', stream, 'normal'],
  'slow-consumer': ['/large', stream, 'slow']
};

function submissions(name) {
  if (name === 'core')
    return [['first', stream, 0], ['second', stream, 0], ['live loss','/close',0], ['live loss',stream,1]];
  const [left,right,mode] = cases[name];
  const expected = [['alpha',left,0]];
  expected.push(['beta',right,0]);
  if (mode === 'retry') {
    const session = 1;
    expected.push(['alpha',stream,session], ['beta',stream,session]);
  }
  return expected;
}
function lines(text) { return text.split('\n').filter(Boolean).map(line => line.split('\t')); }

// A fresh fixture process owns each case. Its complete log is checked after
// closing both children. Header-only, malformed and extra requests all count.
function checkWire(name, protocol, text) {
  const log = lines(text);
  const rows = kind => log.filter(r => r[0] === kind);
  const sessions = rows('session');
  const expected = submissions(name);
  assert.equal(sessions.length, 1 + expected.at(-1)[2], 'session count');
  const ids = sessions.map(r => r[1]);
  assert.equal(new Set(ids).size, ids.length, 'session identity');
  for (const row of sessions) assert.equal(row[2], 'h' + protocol, 'server ALPN');
  const headers = rows('headers');
  const seen = rows('request');
  assert.equal(headers.length, expected.length, 'server header count');
  assert.equal(seen.length, expected.length, 'server POST count');
  assert.equal(new Set(headers.map(r => r.slice(1,3).join('/'))).size, headers.length, 'wire stream identity');
  assert.deepEqual(headers.map(r => r.slice(1).join('\t')).sort(),
                   seen.map(r => r.slice(1,4).join('\t')).sort(), 'complete request bodies');
  const order = [];
  for (const row of seen) {
    assert.equal(row.length, 6);
    const attempt = JSON.parse(row[5]).attempt;
    assert.ok(Number.isSafeInteger(attempt) && attempt >= 1 && attempt <= expected.length, 'wire attempt');
    const [prompt,route,session] = expected[attempt-1];
    assert.deepEqual([row[1], ...row.slice(3)], [ids[session],route,'POST',JSON.stringify({prompt,attempt})],
                     'server route, session and exact body for attempt ' + attempt);
    order.push(attempt);
  }
  assert.deepEqual([...order].sort(), expected.map((_,i)=>i+1), 'one body per attempt');
  if (name === 'core') assert.deepEqual(order.slice(2), [3,4], 'typed loss precedes retry');
  else if (order.length === 4) assert.deepEqual(order.slice(0,2).sort(), [1,2], 'initial pair precedes next wave');
  if (name === 'loss-retry') {
    const barrier = rows('paired-loss');
    assert.deepEqual(barrier,[['paired-loss',ids[0]]],'two uploads before interruption');
    assert.ok(log.indexOf(seen[1]) < log.indexOf(barrier[0]) &&
              log.indexOf(barrier[0]) < log.indexOf(sessions[1]),'loss barrier order');
  }
}

function fields(parts, required) {
  const result = {};
  for (const field of parts) {
    const [k,v,...extra] = field.split('=');
    assert.ok(/^[a-z_]+$/.test(k) && !Object.hasOwn(result,k) && extra.length === 0 &&
      /^-?\d+(?:\.\d+)?$/.test(v) && Number.isFinite(Number(v)), 'invalid field ' + field);
    result[k] = Number(v);
  }
  for (const k of required.split(' ')) {
    assert.ok(Object.hasOwn(result,k) && (k === 'wall_ms' || Number.isSafeInteger(result[k])), 'required field ' + k);
  }
  return result;
}
function checkProbe(name, protocol, text) {
  const expected = submissions(name);
  const mode = cases[name][2];
  const rows = lines(text);
  const events = rows.filter(r => r[0] === 'event');
  assert.equal(protocol,'2','HTTP/2 control');
  const totals = rows.filter(r=>r[0]==='metrics');
  assert.equal(totals.length,1);
  assert.ok(rows.at(-1)===totals[0] && rows.every(r=>['event','metrics','cancel_latency_ms'].includes(r[0])));
  const m = fields(totals[0].slice(1),'connections pauses peak_queue http wall_ms cpu_us');
  assert.equal(m.http,3);
  assert.equal(m.connections, mode==='retry' ? 2 : 1);
  assert.ok(m.peak_queue>0 && m.peak_queue<=65536 && m.wall_ms>0);
  for (const r of events) {
    assert.ok(/^[1-4]$/.test(r[2]) && Number(r[2]) <= expected.length &&
      r[1] === (Number(r[2]) % 2 ? '1' : '2'), 'request/attempt ownership');
  }
  if (mode === 'retry') {
    const next = events.findIndex(r=>Number(r[2])>2);
    assert.ok(next>0 && events.slice(next).every(r=>Number(r[2])>2), 'retry before both terminals');
  }
  for (const [index,[prompt,path]] of expected.entries()) {
    const attempt = index + 1;
    const a = String(attempt);
    const group = events.filter(r => r[2] === a);
    const terminal = (mode === 'cancel') && index === 0 ? '4' :
      (mode === 'retry' && index < 2 || path === '/reset' || path === '/incomplete') ? '6' : '3';
    assert.ok(group.length >= 2 && group.every(r => r.length === 5), 'complete trace ' + a);
    assert.deepEqual(group[0].slice(3), ['1',''], 'one start ' + a);
    assert.equal(group.at(-1)[3], terminal, 'terminal ' + a);
    const chunks = group.slice(1,-1).map(r => {
      assert.equal(r[3], '2', 'only chunks between start and terminal');
      return r[4];
    });
    const large = path === '/large';
    const partial = ['/incomplete','/close'].includes(path);
    const count = large ? 400 : path === '/reset' ? 0 : partial || path === '/peer' || terminal === '4' ? 1 : 3;
    const payloads = Array.from({length:count}, (_,i) => {
      const tag = prompt + ':' + a + ':' + i;
      return large ? (tag + ':').padEnd(1000,'x') : partial ? 'partial' : tag;
    });
    assert.deepEqual(chunks, payloads, 'ordered data for attempt ' + a);
    assert.equal(group.at(-1)[4],terminal==='3'?'[DONE]':'','terminal payload');
  }
  if (mode==='slow') {
    assert.ok(m.pauses>0,'expected receive pause');
    assert.ok(events.findIndex(r=>r[1]==='2' && r[3]==='3') <
              events.findIndex(r=>r[1]==='1' && r[3]==='3'),'peer progress');
  }
  return {metrics:m};
}

// Recheck real, completed traces after substitutions an event-count test misses.
function challenge(name, text) {
  const check = input=>checkProbe(name,'2',input);
  check(text);
  const reject = changed=>{
    assert.notEqual(changed,text,'mutation must apply');
    assert.throws(()=>check(changed),assert.AssertionError);
  };
  if (name==='multiplex') {
    reject(text.replace(/^event\t1\t1\t2\t.*\n/gm,''));
    reject(text.replace('alpha:1:0','beta:2:0'));
    reject(text.replace(/^metrics/m,'event\t1\t1\t2\tlate\nmetrics'));
  }
  if (name==='loss-retry') {
    reject(text.replace('event\t1\t3\t2\t','event\t1\t1\t2\t'));
    const moved = text.match(/^event\t1\t3\t1\t\n/m)[0];
    reject(moved+text.replace(moved,''));
  }
}
module.exports={cases,checkWire,checkProbe,challenge};
