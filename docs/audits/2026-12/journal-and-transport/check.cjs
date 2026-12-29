'use strict'
const assert=require('node:assert/strict')
const fs=require('node:fs')
function grade(output,protocol,mode){
const name="review", errors="", status=0, first=mode==="retry"?"/close":"/stream"
  assert.equal(status, 0, `${name}: ${errors}\n${output}`);
  const events = output.split('\n').filter(line => line.startsWith('event\t')).map(line => {
    const columns = line.split('\t');
    return {request: Number(columns[1]), attempt: Number(columns[2]), kind: Number(columns[3]), text: columns[4]};
  });
  const metricLine = output.split('\n').find(line => line.startsWith('metrics\t'));
  const metrics = Object.fromEntries(metricLine.split('\t').slice(1).map(field => field.split('=')));
  assert.equal(Number(metrics.http), protocol === '2' ? 3 : 30, 'negotiated protocol');
  assert.ok(Number(metrics.peak_queue) <= 65536, 'bounded application buffering');
  if (mode !== 'retry' && first !== '/close') assert.equal(Number(metrics.connections), 1, 'one shared connection');
  const terminal = request => events.filter(event => event.request === request && event.kind >= 3);
  if (mode === 'cancel') { assert.equal(terminal(1)[0].kind, 4); assert.equal(terminal(2)[0].kind, 3); }
  else if (mode === 'retry') {
    assert.deepEqual(terminal(1).map(event => [event.attempt, event.kind]), [[1, 6], [3, 3]]);
    assert.deepEqual(terminal(2).map(event => [event.attempt, event.kind]), [[2, 6], [4, 3]]);
    assert.equal(Number(metrics.connections), 2, 'one reconnection after loss');
  } else if (first === '/reset' || first === '/incomplete') {
    assert.equal(terminal(1)[0].kind, 6); assert.equal(terminal(2)[0].kind, 3);
  } else {
    assert.equal(terminal(1)[0].kind, 3); assert.equal(terminal(2)[0].kind, 3);
    assert.equal(events.filter(event => event.request === 2 && event.kind === 2).length, 3);
  }
  if (mode === 'slow') {
    assert.ok(Number(metrics.pauses) > 0, 'receive pause exercised');
    assert.equal(events.filter(event => event.request === 1 && event.kind === 2).length, 400);
    assert.ok(events.findIndex(event => event.request === 2 && event.kind === 3) <
              events.findIndex(event => event.request === 1 && event.kind === 3), 'slow request does not kill peer');
  }
}
const cases = [
 ["normal", "original", s=>s],
 ["normal", "omit_all_request_1_chunks", s=>s.replace(/^event\t1\t1\t2\t.*\n/gm,"")],
 ["normal", "swap_request_2_chunk_order", s=>s.replace("2\t2\t2\tchunk-0","2\t2\t2\tTMP").replace("2\t2\t2\tchunk-2","2\t2\t2\tchunk-0").replace("2\t2\t2\tTMP","2\t2\t2\tchunk-2")],
 ["normal","change_request_2_text", s=>s.replace("2\t2\t2\tchunk-1","2\t2\t2\tCORRUPTED")],
 ["normal","missing_second_chunk_control",s=>s.replace(/^event\t2\t2\t2\tchunk-1\n/m,"")],
 ["retry", "original", s=>s],
 ["retry", "late_old_attempt_data", s=>s.replace("event\t1\t3\t2\tchunk-0","event\t1\t1\t2\tchunk-0")],
 ["retry", "wrong_terminal_attempt_control", s=>s.replace("event\t1\t3\t3","event\t1\t1\t3")]
]
for(const p of ["2","3"]) for(const [mode,label,change] of cases){
 const original=fs.readFileSync(__dirname+"/http"+p+"-"+mode+".tsv","utf8")
 const output=change(original)
 if(label!=="original") assert.notEqual(output,original)
 let accepted=true
 try{grade(output,p,mode)}catch(e){if(e.code!=="ERR_ASSERTION")throw e;accepted=false}
 console.log([p,label,accepted?"ACCEPTED":"REJECTED"].join("\t"))
}
