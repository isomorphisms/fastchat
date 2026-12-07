// External HTTP/2 oracle: hard-coded history expectations; no native selector calls.
import assert from "node:assert/strict";
import {spawn,execFileSync} from "node:child_process";
import {mkdtemp,readFile,rm} from "node:fs/promises";
import {createSecureServer} from "node:http2";
import {tmpdir} from "node:os";
import path from "node:path";
const exe=path.resolve(process.argv[2]);
const dir=await mkdtemp(path.join(tmpdir(),"native-pauly-"));
const key=path.join(dir,"key"), cert=path.join(dir,"cert");
const q='current "question" λ';
const prior={1:["opening","first answer"],2:["middle sentinel","middle answer"],4:["latest","last answer"]};
const frame=(id,role)=>"\n\n[history "+String(id).padStart(6,"0")+"/"+role+".txt]\n";
const expected=ids=>q+ids.map(id=>frame(id,"user")+prior[id][0]+frame(id,"reply")+prior[id][1]).join("");
let server;
try {
  execFileSync("openssl",["req","-x509","-newkey","rsa:2048","-nodes","-days","1","-subj","/CN=localhost",
    "-addext","subjectAltName=IP:127.0.0.1","-keyout",key,"-out",cert],{stdio:"ignore"});
  let observed=[], interrupt=false;
  server=createSecureServer({key:await readFile(key),cert:await readFile(cert)});
  server.on("stream",async(stream,headers)=>{
    const chunks=[]; for await(const chunk of stream) chunks.push(chunk);
    observed.push(Buffer.concat(chunks));
    const responses=headers[":path"]==="/responses";
    stream.respond({":status":200,"content-type":"text/event-stream"});
    stream.write("data: "+JSON.stringify(responses?{type:"response.output_text.delta",delta:"accepted"}:
      {choices:[{index:0,delta:{content:"accepted"}}]})+"\n\n");
    if(!interrupt && responses)stream.write('data: {"type":"response.completed","response":{"status":"completed"}}\n\n');
    stream.end(interrupt?"":"data: [DONE]\n\n");
  });
  await new Promise(resolve=>server.listen(0,"127.0.0.1",resolve));
  const origin="https://127.0.0.1:"+server.address().port;
  async function run(store,endpoint,mode,action){
    const child=spawn(exe,[store,origin,cert,endpoint,mode,action],{stdio:["ignore","inherit","inherit"]});
    const result=await new Promise((resolve,reject)=>{child.on("error",reject);child.on("close",resolve);});
    assert.equal(result,0);
  }
  for(const [endpoint,field] of [["/chat","messages"],["/responses","input"]]){
    for(const [mode,ids] of [["head",[1]],["tail",[4]],["middle",[2]],["head-tail",[1,4]],
      ["random-middle",[2]],["head-tail-random-middle",[1,2,4]]]){
      observed=[]; interrupt=true;
      const store=path.join(dir,field+"-"+mode);
      await run(store,endpoint,mode,"interrupt");
      assert.equal(observed.length,1);
      assert.deepEqual(JSON.parse(observed[0]),{model:"fixture",stream:true,[field]:[{role:"user",content:expected(ids)}]});
      interrupt=false;
      // Explicitly change current configuration to off; retry must replay the frozen selected request.
      await run(store,endpoint,"off","retry");
      assert.equal(observed.length,2);
      assert.deepEqual(observed[1],observed[0]);
      const journal=await readFile(path.join(store,"history.events"));
      for(const original of ["opening","middle sentinel","failed sentinel","latest",q])assert(journal.includes(Buffer.from(original)));
      console.log("PASS",field,mode,"wire, fresh-process retry, full journal");
    }
    observed=[];interrupt=false;
    await run(path.join(dir,field+"-off"),endpoint,"off","complete");
    assert.equal(observed.length,1);
    const body=JSON.parse(observed[0]);
    assert.deepEqual(body[field].filter(m=>m.role==="user").map(m=>m.content),
      ["opening","middle sentinel","failed sentinel","latest",q]);
    assert(body[field].some(m=>m.role==="assistant"&&m.content==="middle answer"));
    assert(body[field].some(m=>m.role==="system"&&m.content.includes("failed")));
    console.log("PASS",field,"disabled literal history");
  }
}finally{
  if(server?.listening)await new Promise(resolve=>server.close(resolve));
  await rm(dir,{recursive:true,force:true});
}
