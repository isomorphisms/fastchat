// Run with the native tests/pauly_handoff.c executable, Grease, and Pauly Shore's mock-code directory.
import assert from "node:assert/strict";
import { spawn, execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import { mkdtemp, mkdir, readFile, rm, writeFile } from "node:fs/promises";
import { createSecureServer } from "node:http2";
import { tmpdir } from "node:os";
import path from "node:path";

const [receiver, grease, sender] = process.argv.slice(2).map(arg => path.resolve(arg));
assert(receiver && grease && sender, "pass RECEIVER GREASE PAULY_MOCK_CODE");
const stage = await mkdtemp(path.join(tmpdir(), "fastchat-pauly-"));
const cert = path.join(stage, "cert.pem");
const key = path.join(stage, "key.pem");
const sha = bytes => createHash("sha256").update(bytes).digest("hex");
const question = Buffer.from('What setting did I give for the return-line alarm?\r\nİstanbul');
const passage = Buffer.from('Archive reading:\t"eleven"\\coil\0 λ\r\n' + "meter ".repeat(180));
const source = sha("synthetic source"), occurrence = sha("synthetic occurrence"), digest = sha(passage);
const scope = "fixture";
const citation = `archive/graph/${scope}/${source}/${occurrence}/user/0/${passage.length}/${digest}`;
const expected = Buffer.concat([question, Buffer.from(`\n\n[archive ${citation}]\n`), passage]);

async function run(args, input) {
    const child = spawn(grease, args, {stdio: ["pipe", "pipe", "pipe"]});
    const stderr = [];
    child.stdout.resume();
    child.stderr.on("data", bytes => stderr.push(bytes));
    const done = new Promise((resolve, reject) => {
        child.on("error", reject);
        child.on("close", (code, signal) => resolve({code, signal, stderr: Buffer.concat(stderr).toString()}));
    });
    child.stdin.end(input);
    return done;
}
let server;
try {
    execFileSync("openssl", ["req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
        "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1",
        "-keyout", key, "-out", cert], {stdio: "ignore"});
    const requests = new Map();
    server = createSecureServer({cert: await readFile(cert), key: await readFile(key)});
    server.on("stream", async (stream, headers) => {
        const endpoint = headers[":path"];
        const observed = requests.get(endpoint) ?? [];
        requests.set(endpoint, observed);
        const chunks = [];
        for await (const chunk of stream) chunks.push(chunk);
        observed.push(Buffer.concat(chunks));
        stream.respond({":status": 200, "content-type": "text/event-stream"});
        // End the first response before the terminal marker. The remote already received its body.
        const first = observed.length === 1;
        const text = first ? "partial" : "accepted";
        const event = endpoint === "/responses" ? {type:"response.output_text.delta", delta:text}
            : {choices:[{index:0, delta:{content:text}}]};
        stream.write("data: " + JSON.stringify(event) + "\n\n");
        if (!first && endpoint === "/responses")
            stream.write('data: {"type":"response.completed","response":{"status":"completed"}}\n\n');
        stream.end(first ? "" : "data: [DONE]\n\n");
    });
    await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
    const origin = `https://127.0.0.1:${server.address().port}`;
    for (const [endpoint, field] of [["/chat", "messages"], ["/responses", "input"]]) {
        const root = path.join(stage, field);
        const shortlist = path.join(root, "shortlist");
        const composer = path.join(root, "composer");
        const thread = path.join(root, "pauly");
        const journal = path.join(root, "fastchat");
        await mkdir(path.join(shortlist, "spans"), {mode: 0o700, recursive: true});
        await writeFile(composer, question);
        await writeFile(path.join(shortlist, "request.tsv"), `pauly-archive-v1\t${scope}\t${source}\t${sha(question)}\n`);
        await writeFile(path.join(shortlist, "candidates.tsv"),
            `${scope}\t${source}\tgraph\t${occurrence}\tuser\t0\t${passage.length}\t${digest}\t99\n`);
        await writeFile(path.join(shortlist, "spans", digest + ".txt"), passage);
        const send = (mode, input = question) => run([path.join(sender, "run.grease"), grease, thread, "000001",
            mode === "auto" ? String(expected.length) : "1", mode, "--archive", shortlist, scope, source,
            "--", receiver, journal, origin, cert, endpoint, mode, composer], input);
        const first = await send("auto");
        assert.equal(first.code, 1, first.stderr);
        assert.match(first.stderr, /FastChat reopened the uncertain attempt/);
        assert.deepEqual(await readFile(path.join(thread, "000001/outgoing.txt")), expected);
        assert.equal(requests.get(endpoint)?.length, 1, first.stderr);
        // The original archive is unavailable when the second process retries from saved bytes.
        await rm(shortlist, {recursive: true});
        assert.notEqual((await send("retry", Buffer.concat([question, Buffer.from("!")]))).code, 0);
        assert.equal(requests.get(endpoint).length, 1);
        const second = await send("retry");
        assert.equal(second.code, 0, second.stderr);
        const sent = requests.get(endpoint);
        assert.equal(sent.length, 2);
        assert.deepEqual(sent[0], sent[1]);
        assert.notEqual((await send("retry")).code, 0);
        assert.equal(sent.length, 2);
        assert.deepEqual(JSON.parse(sent[0]), {model: "fixture", stream: true, [field]: [
            {role: "user", content: "previous"}, {role: "assistant", content: "stored"},
            {role: "user", content: expected.toString()}]});
        assert.deepEqual(await readFile(path.join(thread, "000001/user.txt")), question);
        assert.equal((await readFile(path.join(thread, "000001/reply.txt"))).toString(), "accepted");
        const history = await readFile(path.join(journal, "history.events"));
        assert(history.includes(question) && !history.includes(Buffer.from("Archive reading:")));
        console.log(`PASS ${field}: original journal; exact ${sent[0].length}-byte HTTP/2 body on both attempts; completed reply`);
    }
} finally {
    if (server?.listening) await new Promise(resolve => server.close(resolve));
    await rm(stage, {recursive:true, force:true});
}
