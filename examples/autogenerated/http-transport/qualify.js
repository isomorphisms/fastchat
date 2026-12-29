'use strict';
// Foreign fixture supervisor. Each case has its own server and complete receipts.
const {spawn,spawnSync} = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const assert = require('node:assert/strict');
const {createHash} = require('node:crypto');
const {setTimeout:sleep} = require('node:timers/promises');
const {cases,checkWire,checkProbe,challenge} = require('./observations.js');

function capture(command,args,env) {
  const child = spawn(command,args,{env});
  const result = {child,out:'',err:'',closed:false};
  child.stdout.on('data', b => { result.out += b; });
  child.stderr.on('data', b => { result.err += b; });
  child.on('error', e => { result.err += String(e); });
  result.done = new Promise(resolve => child.once('close',(code,signal) => {
    result.closed = true;
    resolve({code,signal});
  }));
  return result;
}
async function withCertificate(output,callback,san='DNS:localhost,IP:127.0.0.1') {
  fs.mkdirSync(output,{recursive:true});
  const temp = fs.mkdtempSync(path.join(os.tmpdir(),'fastchat-fixture-'));
  try {
    const key = path.join(temp,'server.key'), cert = path.join(temp,'server.crt');
    const made = spawnSync('openssl',['req','-x509','-newkey','rsa:2048','-nodes','-keyout',key,
      '-out',cert,'-days','2','-subj','/CN=localhost','-addext','subjectAltName='+san]);
    assert.equal(made.status,0,String(made.stderr));
    fs.copyFileSync(cert,path.join(output,process.env.FC_TYPED_ONLY === '1'?'core-cert.pem':'fixture-cert.pem'));
    return await callback({cert,key});
  } finally { fs.rmSync(temp,{force:true,recursive:true}); }
}
function digest(binary) {
  return createHash('sha256').update(fs.readFileSync(binary)).digest('hex');
}
async function runCase({binary,protocol,directory,python,certificate,coreBinary,dropEvery},name) {
  assert.ok(protocol === '2');
  const port = process.env.FC_FIXTURE_PORT || ('9442');
  const {cert,key} = certificate;
  fs.mkdirSync(directory,{recursive:true});
  const base = path.join(directory,name);
  const script = path.join(__dirname, 'fixture-h2.js');
  const server = capture(process.execPath,[script,cert,key,port],
    {...process.env,FC_FIXTURE_BIND:'127.0.0.1',FC_FIXTURE_DROP_EVERY:dropEvery || '0'});
  let client, serverStatus, clientStatus;
  try {
    const deadline = Date.now()+15000;
    while (!server.out.includes('ready\t')) {
      assert.ok(!server.closed && Date.now()<deadline, 'fixture startup '+server.err);
      await sleep(10);
    }
    const args = ['https://127.0.0.1:'+port,cert,protocol];
    client = name === 'core' ? capture(coreBinary,args) : capture(binary,args.concat(cases[name]));
    const timer = setTimeout(()=>client.child.kill('SIGKILL'),60000);
    try { clientStatus = await client.done; } finally { clearTimeout(timer); }
  } finally {
    if (!server.closed) server.child.kill('SIGTERM');
    serverStatus = await server.done;
    fs.writeFileSync(base+'.server.tsv',server.out);
    fs.writeFileSync(base+'.stderr',server.err+(client?.err || ''));
    fs.writeFileSync(base+(name === 'core' ? '.txt' : '.tsv'),client?.out || '');
  }
  assert.ok(serverStatus.signal === 'SIGTERM' || serverStatus.code === 0, name+' server: '+server.err);
  assert.equal(clientStatus.code,0,name+' client: '+client.err+' '+client.out.slice(-1200));
  checkWire(name,protocol,server.out);
  if (name === 'core') {
    assert.ok(client.out.split('\n').includes('PASS FastChat core with real HTTP transport'));
    assert.doesNotMatch(client.out+client.err,/FAIL|Error:/);
  } else {
    const checked = checkProbe(name,protocol,client.out);
    challenge(name,client.out);
    fs.writeFileSync(base+'.json',JSON.stringify(checked,null,2)+'\n');
    return checked;
  }
}
async function qualify() {
  const [binary,protocol,directory,python,coreBinary] = process.argv.slice(2);
  assert.equal(protocol,'2','HTTP/2 control');
  const onlyCore = process.env.FC_TYPED_ONLY === '1';
  const dropEvery = 0, pathLoss = false;
  if (onlyCore) assert.ok(coreBinary, 'missing typed test');
  const names = onlyCore ? [] : Object.keys(cases);
  if (coreBinary) names.push('core');
  await withCertificate(directory,async certificate=>{
    for (const name of names) {
      await runCase({binary,protocol,directory,python,certificate,coreBinary,dropEvery},name);
      console.log('PASS H'+protocol+' '+name);
    }
    fs.writeFileSync(path.join(directory,onlyCore?'typed.json':'verified.json'),JSON.stringify({
      protocol,probe:digest(binary),names,dropEvery:dropEvery||0,pathLoss,typed:Boolean(coreBinary)
    },null,2)+'\n');
  });
}
module.exports = {capture,withCertificate,digest};
if (require.main === module) qualify().catch(error=>{console.error(error); process.exitCode=1;});
