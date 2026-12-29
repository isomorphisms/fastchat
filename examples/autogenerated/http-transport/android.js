'use strict';
// Execute the exact packaged ARM probe under the emulator's native bridge.
// Only the emulator can reach this host loopback alias over both TCP and UDP.
const assert = require('node:assert/strict');
const {execFileSync} = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const {capture,digest,withCertificate} = require('./qualify.js');
const {grade,serve,pairs,workloads,trialId} = require('./compare.js');
const {cases} = require('./observations.js');

// API 30's ARMv7 bridge returns EFAULT for the probe's fork(). Dispatch
// each standalone trial from the host. The probe still owns all timings,
// transport state and requests, including both waves of a warm trial.
async function trials(directory,identity,record,executable,trust) {
  identity.dispatch = 'one adb shell invocation per ARM trial';
  identity.exits = [];
  const log = path.join(directory,'client.tsv');
  const errors = path.join(directory,'client.stderr');
  fs.writeFileSync(log,'');
  fs.writeFileSync(errors,'');
  for (const [pair,order] of pairs.entries()) {
    for (const name of workloads) {
      for (const protocol of order) {
        const key = [pair,protocol,name].join('\t');
        const args = ['-e','shell','-T',executable,'https://10.0.2.2:9443',trust,protocol,...cases[name],String(trialId(pair,protocol,name))];
        fs.appendFileSync(log,'trial\t'+key+'\n');
        const client = capture('adb',args);
        const timer = setTimeout(()=>client.child.kill('SIGKILL'),60000);
        const status = await client.done;
        clearTimeout(timer);
        identity.exits.push({pair,protocol,name,...status});
        record(identity);
        fs.appendFileSync(log,client.out+'exit\t'+status.code+'\n');
        if (client.err) fs.appendFileSync(errors,key+'\n'+client.err);
        console.log(key,status.code,client.err.slice(-200));
      }
    }
  }
  assert.ok(identity.exits.every(item=>item.code === 0),'one or more Android trials failed');
}

async function exercise(archiveDir,directory,python) {
  fs.mkdirSync(directory,{recursive:true});
  const record = data => fs.writeFileSync(path.join(directory,'android.json'),JSON.stringify(data,null,2)+'\n');
  const adb = (...args) => execFileSync('adb',['-e',...args],{encoding:'utf8',timeout:30000}).trim();
  const prop = name => adb('shell','getprop',name);
  const identity = {
    scope:'Android emulator with ARMv7 translation',physical_a1:'NOT_RUN',
    serial:adb('get-serialno'),emulator:prop('ro.kernel.qemu'),sdk:prop('ro.build.version.sdk'),
    kernel:adb('shell','uname','-m'),abi:prop('ro.product.cpu.abi'),
    abis:prop('ro.product.cpu.abilist').split(','),bridge:prop('ro.dalvik.vm.native.bridge'),
    fingerprint:prop('ro.build.fingerprint'),page_size:adb('shell','getconf','PAGE_SIZE'),
    result:'NOT_RUN'
  };
  record(identity);
  console.log(identity);
  assert.match(identity.serial,/^emulator-\d+$/);
  assert.deepEqual([identity.emulator,identity.sdk,identity.kernel,identity.abi],['1','30','x86_64','x86_64']);
  assert.ok(identity.abis.includes('armeabi-v7a') && identity.bridge && identity.bridge !== '0',
    'ARMv7 translation unavailable');

  const archive = path.join(archiveDir,'fastchat-http3-a1.tar.gz');
  const stage = fs.mkdtempSync(path.join(process.env.RUNNER_TEMP,'arm-probe-'));
  execFileSync('sha256sum',['-c','archive.sha256'],{cwd:archiveDir});
  execFileSync('tar',['-xzf',archive,'-C',stage]);
  execFileSync('sha256sum',['-c','files.sha256'],{cwd:stage});
  const receipt = fs.readFileSync(path.join(stage,'receipt.tsv'),'utf8');
  assert.ok(receipt.split('\n').includes('source_revision\t'+process.env.EXPERIMENT_REVISION));
  const probe = path.join(stage,'bin','fastchat-transport-probe');
  const elf = execFileSync('readelf',['-h',probe],{encoding:'utf8'});
  assert.match(elf,/Class:\s+ELF32\s/);
  assert.match(elf,/Machine:\s+ARM\s/);
  Object.assign(identity,{revision:process.env.EXPERIMENT_REVISION,archive_sha256:digest(archive),
    probe_sha256:digest(probe),result:'UNVERIFIED'});
  record(identity);
  const remote = adb('shell','mktemp','-d','/data/local/tmp/fastchat.XXXXXXXX');
  assert.match(remote,/^\/data\/local\/tmp\/fastchat\.[a-zA-Z0-9]+$/);
  const executable = remote+'/probe', trust = remote+'/fixture.pem';
  try {
    await withCertificate(directory,async ({cert,key})=>{
      for (const [source,target] of [[probe,executable],[cert,trust]]) {
        adb('push',source,target);
        assert.equal(adb('shell','sha256sum',target).split(/\s+/)[0],digest(source));
      }
      adb('shell','chmod','700',executable);
      await serve(directory,python,cert,key,'127.0.0.1','9443',
        ()=>trials(directory,identity,record,executable,trust));
    },'IP:10.0.2.2');
    identity.attempts = grade(directory);
    identity.result = 'PASS';
    record(identity);
  } finally {
    adb('shell','rm','-f',trust,executable);
    adb('shell','rmdir',remote);
  }
}
exercise(...process.argv.slice(2)).catch(error=>{console.error(error); process.exitCode=1;});
