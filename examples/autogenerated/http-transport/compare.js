'use strict';
// Four counterbalanced pairs per case. Keep individual trials, including
// failures. This is a harness check, not a phone performance ranking.
const path = require('node:path');
const fs = require('node:fs');
const assert = require('node:assert/strict');
const {digest,withCertificate,capture} = require('./qualify.js');

const {checkWire,checkProbe,rssFields} = require('./observations.js');
const {setTimeout:sleep} = require('node:timers/promises');
const pairs = ['23','32','32','23'];
const workloads = ['single','multiplex','warm','cancel','loss-retry','slow-consumer'];

function trialId(pair,protocol,name) {
  const id = protocol + String(pair) + String(workloads.indexOf(name));
  assert.match(id,/^[23][0-3][0-5]$/);
  return Number(id);
}

// Process measurements belong to a whole trial, even when it has four
// attempts. Match protocols within each pair before counting or averaging.
function pairedRss(trials) {
  const table = [['name','metric','usable_pairs','total_pairs','h2_mean_kib','h3_mean_kib']];
  for (const name of workloads) {
    for (const field of rssFields) {
      const both = trials[name].filter(pair => pair[2][field] >= 0 && pair[3][field] >= 0);
      const mean = protocol => both.length
        ? both.reduce((sum,pair)=>sum+pair[protocol][field],0)/both.length : 'NA';
      table.push([name,field,both.length,trials[name].length,mean(2),mean(3)]);
    }
  }
  return table;
}

function grade(directory) {
  const read = name => fs.readFileSync(path.join(directory,name),'utf8');
  const server = {};
  for (const protocol of '23') {
    const log = read('h'+protocol+'.server.tsv').split(/^session\t/m);
    assert.match(log.shift(),/^ready\t\d+\n$/,'missing server startup');
    server[protocol] = log.map(chunk=>'session\t'+chunk);
  }
  const blocks = read('client.tsv').split(/^trial\t/m);
  assert.equal(blocks.shift(),'','unexpected preamble');
  const rows = [];
  const trials = Object.fromEntries(workloads.map(name=>[name,pairs.map(()=>({}))]));
  const firstSingle = {};
  for (const [pair,order] of pairs.entries()) {
    for (const name of workloads) {
      for (const protocol of order) {
        const expected = [pair,protocol,name].join('\t');
        const block = blocks.shift();
        assert.ok(block && block.startsWith(expected+'\n'),'missing or reordered trial '+expected);
        assert.match(block,/\nexit\t0\n$/,'failed or incomplete trial '+expected);
        const output = block.slice(expected.length+1,-'exit\t0\n'.length);
        const sessions = server[protocol].splice(0,name === 'loss-retry' ? 2 : 1);
        const id = trialId(pair,protocol,name);
        const wire = sessions.join('');
        checkWire(name,protocol,wire,id);
        const result = checkProbe(name,protocol,output,id);
        trials[name][pair][protocol] = result.metrics;
        // Equal clocks are fine. A result from another trial, a re-labelled
        // clock or a foreign body must each fail on its own.
        if (name === 'single' && pair === 0) firstSingle[protocol] = {output,wire,id};
        if (name === 'single' && pair === 1) {
          const earlier = firstSingle[protocol];
          assert.throws(()=>checkWire(name,protocol,earlier.wire,id),/exact body/);
          assert.throws(()=>checkProbe(name,protocol,earlier.output,id),/summary trial identity/);
          assert.throws(()=>checkProbe(name,protocol,output.replace('trial='+id,'trial='+earlier.id),id),
            /timing trial identity/);
          const relabelled = earlier.output.replaceAll('trial='+earlier.id,'trial='+id);
          assert.throws(()=>checkProbe(name,protocol,relabelled,id),/ordered data/);
          checkProbe(name,protocol,relabelled.replaceAll('\t'+earlier.id+':','\t'+id+':'),id);
        }
        if (name === 'loss-retry') {
          const start = output.match(/^event\t1\t3\t1\t\n/m)[0];
          const early = start+output.replace(start,'');
          assert.throws(()=>checkProbe(name,protocol,early,id),/second wave before/);
        }
        for (const [i,t] of result.times.entries()) {
          rows.push({pair,order,name,protocol,attempt:i+1,
            first_header_us:t.header_us-t.submit_us,first_event_us:t.start_us-t.submit_us,
            first_text_us:t.text_us < 0 ? -1 : t.text_us-t.submit_us,
            terminal_elapsed_us:t.terminal_us-t.submit_us,
            cancellation_us:t.cancel_us < 0 ? -1 : t.terminal_us-t.cancel_us,
            ...t,...result.metrics});
        }
      }
    }
  }
  assert.equal(blocks.length+server['2'].length+server['3'].length,0,'extra trials or sessions');
  const keys = Object.keys(rows[0]);
  const table = [keys,...rows.map(r=>keys.map(k=>r[k]))];
  fs.writeFileSync(path.join(directory,'trials.tsv'),table.map(row=>row.join('\t')).join('\n')+'\n');
  fs.writeFileSync(path.join(directory,'rss-pairs.tsv'),pairedRss(trials).map(row=>row.join('\t')).join('\n')+'\n');
  console.log('PASS',rows.length,'attempts across',pairs.length*workloads.length,'matched pairs');
  return rows.length;
}

async function serve(directory,python,cert,key,bind,port,handle) {
  fs.mkdirSync(directory,{recursive:true});
  const env = {...process.env,FC_FIXTURE_BIND:bind,FC_FIXTURE_DROP_EVERY:'0'};
  const servers = [
    capture(process.execPath,[path.join(__dirname,'fixture-h2.js'),cert,key,port],env),
    capture(python,[path.join(__dirname,'fixture-h3.py'),cert,key,port],env)
  ];
  try {
    const deadline = Date.now()+15000;
    for (const server of servers) {
      while (!server.out.includes('ready\t')) {
        assert.ok(!server.closed && Date.now()<deadline,'fixture startup '+server.err);
        await sleep(10);
      }
    }
    console.log('Ready on TCP and UDP',bind,port,'certificate SHA-256',digest(cert));
    await handle(servers);
    for (const s of servers) assert.ok(!s.closed,'server terminated unexpectedly');
  } finally {
    await Promise.all(servers.map(async (s,i)=>{
      if (!s.closed) s.child.kill('SIGTERM');
      await s.done;
      fs.writeFileSync(path.join(directory,'h'+(i+2)+'.server.tsv'),s.out);
      fs.writeFileSync(path.join(directory,'h'+(i+2)+'.stderr'),s.err);
    }));
  }
}
async function main() {
  const [binary,directory,python,cert,key,bind,port='9443'] = process.argv.slice(2);
  if (binary === '--grade') return grade(directory);
  if (binary === '--serve') {
    assert.ok(bind && cert && key,'need certificate, key and explicit bind address');
    return serve(directory,python,cert,key,bind,port,async servers=>{
      console.log('Press Enter after the last trial to save both logs.');
      await Promise.race([new Promise(resolve=>process.stdin.once('data',resolve)),...servers.map(s=>s.done)]);
      process.stdin.pause();
    });
  }
  const sha = digest(binary);
  await withCertificate(directory,async certificate=>{
    await serve(directory,python,certificate.cert,certificate.key,'127.0.0.1',port,async()=>{
      const client = capture(binary,['https://127.0.0.1:'+port,certificate.cert,'paired']);
      const status = await client.done;
      fs.writeFileSync(path.join(directory,'client.tsv'),client.out);
      fs.writeFileSync(path.join(directory,'client.stderr'),client.err);
      assert.equal(status.code,0,client.err+' '+client.out.slice(-500));
    });
  });
  assert.equal(digest(binary),sha);
  const attempts = grade(directory);
  fs.writeFileSync(path.join(directory,'receipt.json'),JSON.stringify({
    probe_sha256:sha,source:process.env.GITHUB_SHA || null,host:process.platform,
    architecture:process.arch,pairs,workloads,attempts,
    scope:'loopback with distinct Node H2 and aioquic H3 servers, per-case totals repeated on each attempt row',
    physical_a1:'NOT_RUN'
  },null,2)+'\n');
}
module.exports = {grade,serve,pairs,workloads,trialId,pairedRss};
if (require.main === module) main().catch(error=>{console.error(error); process.exitCode=1;});
