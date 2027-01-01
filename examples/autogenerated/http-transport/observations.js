'use strict';
// Fixture expectations live outside both protocol servers and the probe.
const assert = require('node:assert/strict');
const stream = '/stream';
const cases = {
  single: [stream, stream, 'single'],
  multiplex: [stream, stream, 'normal'],
  warm: [stream, stream, 'warm'],
  cancel: [stream, stream, 'cancel'],
  'cancel-buffered': [stream, stream, 'cancel-buffered'],
  reset: ['/reset', stream, 'normal'],
  'loss-retry': ['/close', '/peer', 'retry'],
  incomplete: ['/incomplete', stream, 'normal'],
  paced: ['/large', stream, 'paced'],
  'slow-consumer': ['/large', stream, 'slow'],
  'slow-poll': ['/large', stream, 'slow-poll'],
  'late-first': ['/late', stream, 'normal'],
  'late-second': [stream, '/late', 'normal'],
  'path-loss-retry': ['/blackhole', '/peer', 'retry']
};

function submissions(name) {
  if (name === 'core')
    return [['first', stream, 0], ['second', stream, 0], ['live loss','/close',0], ['live loss',stream,1]];
  const [left,right,mode] = cases[name];
  const expected = [['alpha',left,0]];
  if (mode !== 'single') expected.push(['beta',right,0]);
  if (mode === 'warm' || mode === 'retry') {
    const session = Number(mode === 'retry');
    expected.push(['alpha',stream,session], ['beta',stream,session]);
  }
  return expected;
}
function lines(text) { return text.split('\n').filter(Boolean).map(line => line.split('\t')); }

// A fresh fixture process owns each case. Its complete log is checked after
// closing both children. Header-only, malformed and extra requests all count.
function checkWire(name, protocol, text, trial) {
  const log = lines(text);
  const rows = kind => log.filter(r => r[0] === kind);
  const sessions = rows('session');
  const expected = submissions(name);
  assert.equal(sessions.length, 1 + expected.at(-1)[2], 'session count');
  const ids = sessions.map(r => r[1]);
  assert.equal(new Set(ids).size, ids.length, 'session identity');
  for (const row of sessions) assert.equal(row[2], 'h' + protocol, 'server ALPN');
  if (protocol === '3') {
    assert.deepEqual(rows('handshake').map(r => r.slice(1)), ids.map(id => [id,'early_data=false']), 'QUIC handshake');
  }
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
    assert.deepEqual([row[1], ...row.slice(3)], [ids[session],route,'POST',JSON.stringify({prompt,attempt,trial})],
                     'server route, session and exact body for attempt ' + attempt);
    order.push(attempt);
  }
  assert.deepEqual([...order].sort(), expected.map((_,i)=>i+1), 'one body per attempt');
  if (name === 'core') assert.deepEqual(order.slice(2), [3,4], 'typed loss precedes retry');
  else if (order.length === 4) assert.deepEqual(order.slice(0,2).sort(), [1,2], 'initial pair precedes next wave');
  if (name === 'loss-retry' || name === 'path-loss-retry') {
    const barrier = rows('paired-loss');
    assert.deepEqual(barrier,[['paired-loss',ids[0]]],'two uploads before interruption');
    assert.ok(log.indexOf(seen[1]) < log.indexOf(barrier[0]) &&
              log.indexOf(barrier[0]) < log.indexOf(sessions[1]),'loss barrier order');
  }
  if (name === 'path-loss-retry') {
    const marker = rows('blackhole');
    assert.deepEqual(marker, [['blackhole',ids[0]]], 'blackholed session');
    assert.ok(log.indexOf(rows('paired-loss')[0]) < log.indexOf(marker[0]) &&
              log.indexOf(marker[0]) < log.indexOf(sessions[1]), 'recovery after path loss');
  }
}

const rssFields = ['ru_maxrss_kib','active_rss_kib','idle_rss_kib'];

function fields(parts, required) {
  // Timing and metrics share a report row. Neither may supply its own
  // attempt, protocol or derived latency, even once under a new name.
  const allowed = required.split(' ');
  const result = {};
  for (const field of parts) {
    const [k,v,...extra] = field.split('=');
    assert.ok(allowed.includes(k) && !Object.hasOwn(result,k) && extra.length === 0 &&
      (k === 'wall_ms' ? /^\d+(?:\.\d+)?$/ : /^-?\d+$/).test(v) &&
      Number.isFinite(Number(v)), 'invalid field ' + field);
    result[k] = Number(v);
  }
  for (const k of allowed) {
    assert.ok(Object.hasOwn(result,k) && (k === 'wall_ms' || Number.isSafeInteger(result[k])), 'required field ' + k);
  }
  return result;
}
function checkProbe(name, protocol, text, trial) {
  const expected = submissions(name);
  const mode = cases[name][2];
  const rows = lines(text);
  const events = rows.filter(r => r[0] === 'event');
  const timings = rows.filter(r => r[0] === 'timing');
  const totals = rows.filter(r => r[0] === 'metrics');
  const version = protocol === '3' ? 30 : 3;
  assert.ok(rows.every(r => ['event','timing','metrics','cancel_latency_ms'].includes(r[0])), 'unknown output');
  assert.equal(totals.length, 1, 'one summary');
  const m = fields(totals[0].slice(1),
    'connections pauses peak_queue http wall_ms ru_maxrss_kib active_rss_kib idle_rss_kib cpu_us steps post_event_steps post_event_us pace_us log_us initial_socket_fds active_socket_fds idle_socket_fds trial');
  assert.equal(m.trial,trial ?? 0,'summary trial identity');
  for (const field of rssFields) assert.ok(m[field] >= -1, 'invalid RSS '+field);
  assert.equal(m.http, version, 'negotiated protocol');
  assert.ok(m.peak_queue > 0 && m.peak_queue <= 65536, 'bounded application buffering');
  assert.equal(m.connections, mode === 'retry' ? 2 : 1, 'connection count');
  assert.equal(m.post_event_steps, events.length - 1, 'event step accounting');
  assert.ok(m.steps >= events.length && m.cpu_us >= 0 && m.wall_ms > 0, 'probe accounting');
  assert.equal(timings.length, expected.length, 'timing count');
  const times = [];
  for (const r of [...events,...timings]) {
    assert.ok(/^[1-4]$/.test(r[2]) && Number(r[2]) <= expected.length &&
      r[1] === (mode === 'warm' ? r[2] : Number(r[2]) % 2 ? '1' : '2'), 'request/attempt ownership');
  }
  for (const [index,[prompt,path]] of expected.entries()) {
    const attempt = index + 1;
    const a = String(attempt);
    const group = events.filter(r => r[2] === a);
    const terminal = (mode === 'cancel' || mode === 'cancel-buffered') && index === 0 ? '4' :
      (mode === 'retry' && index < 2 || path === '/reset' || path === '/incomplete') ? '6' : '3';
    assert.ok(group.length >= 2 && group.every(r => r.length === 5), 'complete trace ' + a);
    assert.deepEqual(group[0].slice(3), ['1',''], 'one start ' + a);
    assert.equal(group.at(-1)[3], terminal, 'terminal ' + a);
    assert.equal(group.at(-1)[4], terminal === '3' ? '[DONE]' : '', 'terminal payload ' + a);
    const chunks = group.slice(1,-1).map(r => {
      assert.equal(r[3], '2', 'only chunks between start and terminal');
      return r[4];
    });
    const large = path === '/large';
    const partial = ['/incomplete','/close','/blackhole'].includes(path);
    const count = large ? 400 : path === '/reset' ? 0 : partial || path === '/peer' || terminal === '4' ? 1 : 3;
    const payloads = Array.from({length:count}, (_,i) => {
      const prefix = trial === undefined ? '' : trial + ':';
      const tag = prefix + prompt + ':' + a + ':' + i;
      return large ? (tag + ':').padEnd(1000,'x') : partial ? prefix + 'partial' : tag;
    });
    assert.deepEqual(chunks, payloads, 'ordered data for attempt ' + a);
    const timeRows = timings.filter(r => r[2] === a);
    assert.equal(timeRows.length, 1, 'one timing per attempt');
    const t = fields(timeRows[0].slice(3),
      'submit_us header_us start_us text_us cancel_us terminal_us engine connection new_connections handshake_us transfer_start_us http trial');
    assert.equal(t.trial,trial ?? 0,'timing trial identity');
    assert.equal(t.http,version,'protocol per attempt');
    assert.ok(t.transfer_start_us > 0, 'per-handle first byte');
    assert.ok(t.engine > 0 && t.connection >= 0 && [0,1].includes(t.new_connections), 'connection identity');
    assert.ok(t.new_connections ? t.handshake_us > 0 : t.handshake_us === -1, 'handshake ownership');
    const ordered = [t.submit_us,t.header_us,t.start_us];
    if (chunks.length) ordered.push(t.text_us);
    else assert.equal(t.text_us, -1, 'absent first text');
    if (terminal === '4') ordered.push(t.cancel_us);
    else assert.equal(t.cancel_us, -1, 'unexpected cancel');
    ordered.push(t.terminal_us);
    assert.ok(ordered.every((v,i) => v >= 0 && (!i || v >= ordered[i-1])), 'attempt clock order ' + a);
    assert.ok(t.transfer_start_us <= t.terminal_us-t.submit_us, 'first byte attribution beyond terminal');
    assert.ok(t.terminal_us <= Math.round(m.wall_ms * 1000), 'terminal within case');
    times.push({request:Number(timeRows[0][1]), ...t});
  }
  const cancellations = rows.filter(r => r[0] === 'cancel_latency_ms');
  const expectedCancellations = times.filter(t => t.cancel_us >= 0)
    .map(t => ['cancel_latency_ms', ((t.terminal_us-t.cancel_us)/1000).toFixed(3)]);
  assert.deepEqual(cancellations,expectedCancellations,'cancellation latency');
  const connection = t => [t.engine,t.connection].join('/');
  assert.equal(times.reduce((v,t)=>v+t.new_connections,0),m.connections,'connection accounting');
  if (times.length > 1) assert.equal(connection(times[0]),connection(times[1]),'shared connection');
  if (times.length === 4) {
    const secondWave = events.findIndex(row=>Number(row[2])>2);
    assert.ok(secondWave>0 && events.slice(secondWave).every(row=>Number(row[2])>2),
      'second wave before both first terminals');
    assert.equal(connection(times[2]),connection(times[3]),'second connection');
    assert.equal(connection(times[0]) === connection(times[2]), mode === 'warm','connection reuse');
    assert.ok(Math.max(times[0].terminal_us,times[1].terminal_us) <=
      Math.min(times[2].submit_us,times[3].submit_us),'no early second submission');
  }
  if (name.startsWith('late-')) {
    const late = Number(name === 'late-second');
    assert.ok(times[late].header_us - times[late].submit_us >= 245000, 'delayed header attribution');
    assert.ok(times[late].header_us > times[1-late].header_us, 'delay reversal');
    assert.ok(times[late].transfer_start_us >= 245000 &&
              times[late].transfer_start_us > times[1-late].transfer_start_us, 'first byte attribution');
  }
  if (mode === 'slow' || mode === 'slow-poll') {
    assert.ok(m.pauses > 0 && times[0].start_us >= 500000, 'stalled stream paused');
    assert.ok(times[1].terminal_us < times[0].terminal_us, 'peer makes progress');
  }
  return {metrics:m, times};
}

module.exports = {cases, submissions, checkWire, checkProbe, rssFields};
