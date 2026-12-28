'use strict';
// Two counterbalanced pairs on loopback. Keep individual trials, including
// failures. This is a harness check, not a phone performance ranking.
const path = require('node:path');
const fs = require('node:fs');
const assert = require('node:assert/strict');
const {digest,withCertificate,runCase} = require('./qualify.js');

async function main() {
  const [binary,directory,python] = process.argv.slice(2);
  const sha = digest(binary);
  const pairs = ['23','32','32','23'];
  const workloads = ['single','multiplex','warm','cancel','loss-retry','slow-consumer'];
  const rows = [];
  await withCertificate(directory, async certificate=>{
    for (const [pair,order] of pairs.entries()) {
      for (const name of workloads) {
        for (const protocol of order) {
          const target = path.join(directory,'pair-'+pair,'h'+protocol);
          const result = await runCase({binary,python,protocol,directory:target,certificate},name);
          for (const [i,t] of result.times.entries()) {
            rows.push({pair,order,name,protocol,attempt:i+1,
              first_header_us:t.header_us-t.submit_us,first_event_us:t.start_us-t.submit_us,
              first_text_us:t.text_us < 0 ? -1 : t.text_us-t.submit_us,
              terminal_elapsed_us:t.terminal_us-t.submit_us,
              cancellation_us:t.cancel_us < 0 ? -1 : t.terminal_us-t.cancel_us,
              ...t,...result.metrics});
          }
          console.log('PASS pair',pair,name,'H'+protocol);
        }
      }
    }
  });
  assert.equal(digest(binary),sha);
  const keys = Object.keys(rows[0]);
  const table = [keys,...rows.map(r=>keys.map(k=>r[k]))];
  fs.writeFileSync(path.join(directory,'trials.tsv'),table.map(row=>row.join('\t')).join('\n')+'\n');
  fs.writeFileSync(path.join(directory,'receipt.json'),JSON.stringify({
    probe_sha256:sha,source:process.env.GITHUB_SHA || null,host:process.platform,
    architecture:process.arch,pairs,workloads,attempts:rows.length,
    scope:'loopback with distinct Node H2 and aioquic H3 servers, per-case totals repeated on each attempt row',
    physical_a1:'NOT_RUN'
  },null,2)+'\n');
}
main().catch(error=>{console.error(error); process.exitCode=1;});
