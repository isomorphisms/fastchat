'use strict';
// Foreign fixture supervisor. Each case has its own server and complete receipts.
const {spawn,spawnSync} = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const assert = require('node:assert/strict');
const {createHash} = require('node:crypto');
const {setTimeout:sleep} = require('node:timers/promises');
const {cases,checkWire,checkProbe} = require('./observations.js');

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
  assert.ok(['2','3'].includes(protocol));
  const port = process.env.FC_FIXTURE_PORT || (protocol === '2' ? '9442' : '9443');
  const {cert,key} = certificate;
  fs.mkdirSync(directory,{recursive:true});
  const base = path.join(directory,name);
  const script = path.join(__dirname, protocol === '2' ? 'fixture-h2.js' : 'fixture-h3.py');
  const server = capture(protocol === '2' ? process.execPath : python,[script,cert,key,port],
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
    fs.writeFileSync(base+'.json',JSON.stringify(checked,null,2)+'\n');
    return checked;
  }
}
async function qualify() {
  const [binary,protocol,directory,python,coreBinary] = process.argv.slice(2);
  const dropEvery = process.env.FC_FIXTURE_DROP_EVERY;
  const pathLoss = process.env.FC_TEST_PATH_LOSS === '1';
  const impaired = dropEvery || pathLoss;
  assert.ok(!impaired || protocol === '3');
  const onlyCore = process.env.FC_TYPED_ONLY === '1';
  if (onlyCore) assert.ok(coreBinary && !impaired, 'missing typed test');
  const names = impaired || onlyCore ? [] : Object.keys(cases).filter(n=>n!=='path-loss-retry');
  if (dropEvery) names.push('multiplex','cancel','reset','loss-retry','incomplete','slow-consumer');
  if (pathLoss) names.push('path-loss-retry');
  if (coreBinary) names.push('core');
  await withCertificate(directory,async certificate=>{
    const receipts = [];
    for (const name of names) {
      await runCase({binary,protocol,directory,python,certificate,coreBinary,dropEvery},name);
      receipts.push(fs.readFileSync(path.join(directory,name+'.server.tsv'),'utf8'));
      console.log('PASS H'+protocol+' '+name);
    }
    if (dropEvery) assert.ok(receipts.some(s=>/^drop\t/m.test(s)),'packet loss actually injected');
    fs.writeFileSync(path.join(directory,onlyCore?'typed.json':'verified.json'),JSON.stringify({
      protocol,probe:digest(binary),names,dropEvery:dropEvery||0,pathLoss,typed:Boolean(coreBinary)
    },null,2)+'\n');
  });
}
module.exports = {capture,withCertificate,digest};
if (require.main === module) qualify().catch(error=>{console.error(error); process.exitCode=1;});
