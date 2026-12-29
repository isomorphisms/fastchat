// Read-only review of the FC01 or FC02 replay contract. Give a directory containing
// the original core-tests executable and its policy/composition.lua.
// All writes occur inside a temporary directory. Node.js on Linux x86_64.
'use strict'
const fs = require('node:fs')
const path = require('node:path')
const os = require('node:os')
const assert = require('node:assert/strict')
const { spawnSync } = require('node:child_process')
const cwd = fs.realpathSync(process.argv[2])
const executable = path.join(cwd, 'core-tests')
const arena = process.argv[3]==='FC02'
const types = { attempt:10, submit:1, start:2, prefix:3, complete:4, cancel:5 }
// The code stores the uncomplemented CRC state.
function crc(input) {
  let c = 0xffffffff
  for (let byte of input) {
    c ^= byte
    for (let i=0; i<8; ++i) c=(c>>>1)^((c&1)?0xedb88320:0)
  }
  return c>>>0
}
const bytes = Buffer.alloc(4096, 65)
function record(event,index) {
  const prompt = event==='submit' ? Buffer.from('probe') : Buffer.alloc(0)
  const response = ['prefix','complete'].includes(event) ? bytes : Buffer.alloc(0)
  const b = Buffer.alloc(64+prompt.length)
  b.write(arena?'FC02':'FC01')
  b.writeUInt32LE(b.length,4)
  for(const [position,n] of [[8,index+1],[16,1],[24,arena&&event==='submit'?0:1],[32,response.length],[52,1]]) b.writeBigUInt64LE(BigInt(n),position)
  b.writeUInt32LE(crc(response),40)
  b.writeUInt32LE(types[event],44)
  b.writeUInt32LE(prompt.length,48)
  prompt.copy(b,64)
  b.writeUInt32LE(crc(b),60)
  return b
}
const cases=[
  ['ordinary','submit start prefix complete',true],
  ['missing_start','submit prefix complete',false],
  ['cancel_then_start','submit cancel start prefix complete',true],
  ['cancel_no_start','submit cancel prefix complete',false],
  ['cancel_two_starts','submit cancel start start prefix complete',false],
  ['cancel_after_start','submit start cancel prefix complete',true],
  ['cancel_extra_start','submit start cancel start prefix complete',false],
  ['duplicate_start','submit start start prefix complete',false],
  ['duplicate_completion','submit start prefix complete complete',false]
]
console.log('case\tcontract\tactual\tstatus\tjournal')
for(const [name,trace,expected] of cases){
  const d=fs.mkdtempSync(path.join(os.tmpdir(),'fc-review-'))
  try {
    fs.writeFileSync(path.join(d,'history.events'),Buffer.concat((arena?trace.replace('submit ','submit attempt '):trace).split(' ').map(record)))
    fs.writeFileSync(path.join(d,arena?'responses.arena':'attempt-1.bytes'),bytes,{mode:arena?0o600:0o400})
    const run=spawnSync(executable,['replay',d],{cwd,encoding:'utf8',timeout:6000})
    if(run.error) throw run.error
    const accepted=run.status===0
    if(accepted) assert.match(run.stdout,/bytes\s+4096\b/)
    else assert.match(run.stderr,/conversation_open.*COMPLETED/)
    console.log([name,expected?'accept':'reject',accepted?'accept':'reject',expected===accepted?'ok':'mismatch',trace].join('\t'))
  }finally{fs.rmSync(d,{recursive:true,force:true})}
}
