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
    let interruptAt = 1;
    let replies = [];
    server = createSecureServer({cert: await readFile(cert), key: await readFile(key)});
    server.on("stream", async (stream, headers) => {
        const endpoint = headers[":path"];
        const observed = requests.get(endpoint) ?? [];
        requests.set(endpoint, observed);
        const chunks = [];
        for await (const chunk of stream) chunks.push(chunk);
        observed.push(Buffer.concat(chunks));
        stream.respond({":status": 200, "content-type": "text/event-stream"});
        // The chosen request reaches the server before the response is interrupted.
        const interrupted = observed.length === interruptAt;
        const text = interrupted ? "partial" : replies[observed.length - 1] ?? "accepted";
        const event = endpoint === "/responses" ? {type:"response.output_text.delta", delta:text}
            : {choices:[{index:0, delta:{content:text}}]};
        stream.write("data: " + JSON.stringify(event) + "\n\n");
        if (!interrupted && endpoint === "/responses")
            stream.write('data: {"type":"response.completed","response":{"status":"completed"}}\n\n');
        stream.end(interrupted ? "" : "data: [DONE]\n\n");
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

    // Each seed turn traverses the real sender, FastChat and the loopback provider.
    // FastChat alone also holds an earlier sentinel, which must never leak into this handoff.
    const prior = ["opening instruction", "middle should disappear", "latest exchange"];
    replies = ["opening acknowledgment", "omitted reply", "latest answer"];
    interruptAt = 4;
    for (const [endpoint, field] of [["/chat", "messages"], ["/responses", "input"]]) {
        requests.delete(endpoint);
        const root = path.join(stage, "positional-" + field);
        const thread = path.join(root, "pauly"), journal = path.join(root, "fastchat");
        const composer = path.join(root, "composer");
        await mkdir(root, {mode: 0o700});
        async function send(turn, mode, action, text) {
            await writeFile(composer, text);
            const args = [path.join(sender, "run.grease"), grease, thread, turn, "3072", mode,
                receiver, journal, origin, cert, endpoint, action, composer];
            return run(args, Buffer.from(text));
        }
        for (const [index, text] of prior.entries()) {
            const turn = String(index + 1).padStart(6, "0");
            const seeded = await send(turn, "literal", index === 0 ? "seed" : "prior", text);
            assert.equal(seeded.code, 0, seeded.stderr);
            assert.equal(await readFile(path.join(thread, turn, "reply.txt"), "utf8"), replies[index]);
        }
        const turn = "000004", current = 'Now answer "this" once.\nλ';
        const expectedPrompt = current
            + "\n\n[history 000001/user.txt]\n" + prior[0] + "\n\n[history 000001/reply.txt]\n" + replies[0]
            + "\n\n[history 000003/user.txt]\n" + prior[2] + "\n\n[history 000003/reply.txt]\n" + replies[2];
        const first = await send(turn, "head-tail", "select", current);
        assert.equal(first.code, 1, first.stderr);
        assert.match(first.stderr, /FastChat reopened the uncertain attempt/);
        assert.equal(await readFile(path.join(thread, turn, "outgoing.txt"), "utf8"), expectedPrompt);
        const retry = await send(turn, "retry", "retry", current);
        assert.equal(retry.code, 0, retry.stderr);
        const seen = requests.get(endpoint);
        assert.equal(seen.length, 5);
        assert.deepEqual(JSON.parse(seen[3]), {model: "fixture", stream: true,
            [field]: [{role: "user", content: expectedPrompt}]});
        assert.deepEqual(seen[3], seen[4]);
        assert.equal(await readFile(path.join(thread, turn, "user.txt"), "utf8"), current);
        assert.equal(await readFile(path.join(thread, turn, "reply.txt"), "utf8"), "accepted");
        const history = await readFile(path.join(journal, "history.events"));
        assert(history.includes("fastchat-journal-only") && history.includes(prior[1]) && history.includes(current));
        console.log(`PASS ${field}: head and tail once, omitted middle, original journal, identical retry, delivered reply`);
    }
} finally {
    if (server?.listening) await new Promise(resolve => server.close(resolve));
    await rm(stage, {recursive:true, force:true});
}
