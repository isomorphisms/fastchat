// Foreign Node HTTP/2 fixture: protocol/TLS are Node's maintained implementation.
'use strict';
const http2 = require('node:http2');
const fs = require('node:fs');
const [cert, key, port] = process.argv.slice(2);
const server = http2.createSecureServer({cert: fs.readFileSync(cert), key: fs.readFileSync(key), allowHTTP1: false});
let connection = 0;
const contextSteps = new Map();
const yenteAttempts = new Map();
const responseText = 'Idriç 🐈\n```lua\nreturn 1\n```\n';
server.on('session', session => {
  const identity = ++connection;
  session.fixtureIdentity = identity;
  console.log(`session\t${identity}\t${session.socket.alpnProtocol}`);
  session.on('error', () => {});
});
server.on('stream', (stream, headers) => {
  stream.on('error', () => {});
  const path = headers[':path'];
  console.log(`request\t${stream.session.fixtureIdentity}\t${stream.id}\t${path}`);
  let body = '';
  stream.on('data', bytes => { body += bytes; if (body.length > 65536) stream.close(http2.constants.NGHTTP2_CANCEL); });
  stream.on('end', async () => {
    if (path === '/v1/chat/completions/fictional' || path === '/v1/responses/fictional' || path === '/candidate-ordinary') {
      let request;
      try { request = JSON.parse(body); } catch { stream.respond({':status': 400}); stream.end(); return; }
      const responses = path === '/v1/responses/fictional';
      const messages = request[responses ? 'input' : 'messages'];
      const event = headers['x-yente-event-id'];
      const fixture = request.model === 'yente-mock' && path !== '/candidate-ordinary';
      const authorized = headers.authorization === 'Bearer fixture-native-only-token';
      const withdrawal = Array.isArray(messages) && messages.at(-1)?.content === '/withdraw-consent';
      if (!Array.isArray(messages) || (fixture ? messages.length !== 1 : messages.length < 2) ||
          (withdrawal ? !fixture : messages.at(-1)?.content !== '/wish tea') ||
          messages.at(-1)?.role !== 'user' || !request.stream || !authorized ||
          (fixture ? !/^[0-9a-f]{32}-[1-9][0-9]*$/.test(event) : event !== undefined)) {
        stream.respond({':status': 400}); stream.end(); return;
      }
      if (withdrawal) console.log(`withdrawal\t${path}\t${messages.length}\t${event}`);
      else console.log(`yente\t${path}\t${request.model}\t${event || '-'}`);
      stream.respond({':status': 200, 'content-type': 'text/event-stream'});
      if (fixture && !responses && !withdrawal) {
        const attempts = (yenteAttempts.get(event) || 0) + 1;
        yenteAttempts.set(event, attempts);
        if (attempts < 3) { stream.end('data: {"type":"response.output_text.delta"'); return; }
      }
      if (responses) {
        stream.write('data: {"type":"response.output_text.delta","delta":"fictional reply"}\n\n');
        stream.end('data: {"type":"response.completed","response":{"status":"completed"}}\n\n');
      } else {
        stream.write('data: {"choices":[{"index":0,"delta":{"content":"fictional reply"},"finish_reason":null}]}\n\n');
        stream.end('data: [DONE]\n\n');
      }
      return;
    }
    if (path.startsWith('/candidate-')) {
      let request;
      try { request = JSON.parse(body); } catch { stream.respond({':status': 400}); stream.end(); return; }
      const context = path === '/candidate-context-chat' || path === '/candidate-context-responses';
      const responses = path === '/candidate-responses' || path === '/candidate-context-responses';
      const step = contextSteps.get(path) || 0;
      const messages = context && step === 1
        ? [{role: 'user', content: 'fixture'}, {role: 'assistant', content: responseText}, {role: 'user', content: 'follow-up λ'}]
        : [{role: 'user', content: 'fixture'}];
      const expected = {model: 'fixture', stream: true, [responses ? 'input' : 'messages']: messages};
      if (JSON.stringify(request) !== JSON.stringify(expected)) {
        stream.respond({':status': 400}); stream.end(); return;
      }
      if (context) contextSteps.set(path, step + 1);
      stream.respond({':status': 200, 'content-type': 'text/event-stream'});
      const write = value => stream.write(`data: ${JSON.stringify(value)}\r\n\r\n`);
      const delta = text => ({type: 'response.output_text.delta', delta: text});
      if (path === '/candidate-usage') {
        write({choices: [{index: 0, delta: {content: 'usage fixture'}, finish_reason: null}]});
        write({choices: [], usage: {prompt_tokens: 1, completion_tokens: 2, total_tokens: 3}});
        stream.end('data: [DONE]\n\n'); return;
      }
      if (path === '/candidate-responses') {
        write({type: 'response.created', response: {id: 'resp_fixture', status: 'in_progress'}});
        write({type: 'response.reasoning_summary_part.added', item_id: 'rs_fixture', summary_index: 0, part: {type: 'summary_text', text: ''}});
        write({type: 'response.reasoning_summary_text.delta', item_id: 'rs_fixture', summary_index: 0, delta: 'Checking'});
        write({type: 'response.reasoning_summary_text.done', item_id: 'rs_fixture', summary_index: 0, text: 'Checking'});
        write({type: 'response.reasoning_summary_part.done', item_id: 'rs_fixture', summary_index: 0, part: {type: 'summary_text', text: 'Checking'}});
      }
      if (path === '/candidate-failure') { write({type: 'response.failed', response: {status: 'failed'}}); stream.end(); return; }
      if (path === '/candidate-bad') { stream.end('data: {"type":"response.output_text.delta","delta":7}\n\n'); return; }
      if (path === '/candidate-giant') { stream.end(`data: ${'x'.repeat(9000)}\n\n`); return; }
      if (path === '/candidate-incomplete') { stream.end('data: {"type":"response.output_text.delta"'); return; }
      if (path === '/candidate-loss') { write(delta('partial')); setTimeout(() => stream.session?.destroy(), 30); return; }
      if (path === '/candidate-cancel') {
        write(delta('partial'));
        setTimeout(() => { if (!stream.destroyed) stream.end('data: [DONE]\n\n'); }, 500);
        return;
      }
      if (path === '/candidate-tool') write({type: 'response.function_call_arguments.delta', delta: '{"x":1}'});
      if (path === '/candidate-slow') {
        for (let i = 0; i < 400 && !stream.destroyed; i++) {
          if (!write(delta('x'.repeat(1000)))) await new Promise(resolve => stream.once('drain', resolve));
        }
      } else {
        const record = Buffer.from(`data: ${JSON.stringify(delta('Idriç 🐈\n```lua\nreturn 1\n```\n'))}\r\n\r\n`);
        for (const byte of record) stream.write(Buffer.from([byte]));
      }
      if (!stream.destroyed) stream.end('data: {"type":"response.completed","response":{"status":"completed"}}\n\n');
      return;
    }
    if (headers[':method'] !== 'POST' || headers['content-type'] !== 'application/json' || body !== '{"prompt":"fixture"}') {
      stream.respond({':status': 400}); stream.end(); return;
    }
    stream.respond({':status': 200, 'content-type': 'text/event-stream'});
    const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
    if (path === '/reset') { await wait(30); stream.close(http2.constants.NGHTTP2_INTERNAL_ERROR); return; }
    if (path === '/close') { stream.write('data: partial\n\n'); await wait(30); stream.session.destroy(); return; }
    if (path === '/incomplete') { stream.end('data: partial\n\n'); return; }
    const count = path === '/large' ? 400 : 3;
    for (let i = 0; i < count && !stream.destroyed && !stream.closed; i++) {
      const record = path === '/large' ? `data: ${'x'.repeat(1000)}\n\n` : `data: chunk-${i}\r\n\r\n`;
      // Split SSE lines and CRLF across application writes, with deterministic data.
      if (!stream.write(record.slice(0, 3))) await new Promise(resolve => stream.once('drain', resolve));
      if (!stream.write(record.slice(3))) await new Promise(resolve => stream.once('drain', resolve));
      if (path !== '/large') await wait(30);
    }
    if (!stream.destroyed && !stream.closed) stream.end('data: [DONE]\n\n');
  });
});
server.listen(Number(port), process.env.FC_FIXTURE_BIND || '127.0.0.1', () => console.log(`ready\t${port}`));
process.on('SIGTERM', () => { server.close(); process.exit(0); });
