# Prepared Pauly Shore turns at the FastChat provider boundary

FastChat journals the exact composer bytes with `submit_text_to`. A caller
opting into Pauly Shore captures a `ProviderHandoff` with
`provider_bind_handoff` for that submitted attempt, before handing the
composer bytes to the sender. When the receiver returns, the caller supplies
Pauly's saved original and its assembled outgoing bytes and their explicit
lengths. `transport_boundary_send_handoff` checks the live journal identity,
request, attempt, original bytes, UTF-8 and provider body capacity before
submitting. An invalid or missing handoff returns an error.

The default `PROVIDER_APPEND_PREPARED_MESSAGE` keeps earlier journal turns as
separate role messages and sends the prepared text as the final user message.
For a positional Pauly prompt, set `mode` to
`PROVIDER_COMPLETE_PREPARED_CONTEXT` on the bound handoff. Both provider
formats then receive exactly one user message containing Pauly's saved
`outgoing.txt`, including its historical speaker labels. FastChat retains
the full local journal. The caller must use the same mode when replaying a
frozen Pauly turn. Literal sends still use `transport_boundary_send`.

A controller must keep the selected Pauly thread and turn with its FastChat
request across process restarts. An explicit retry gets a fresh attempt
binding and replays that Pauly turn's saved outgoing bytes. Reassembling from
the latest archive could change the model's input after an uncertain send.
Routing identity is checked separately at send time. The Android controller
and its harness selection still need to call these entry points.

## Reproduce on a host

Use the existing HTTP/2 build inputs and linker options from the
`http2-candidate` workflow. To build the independent fixture receiver, insert
`--pauly-receiver` immediately after the output path.

```text
GREASE scripts/test-http2.grease ICK_DRIVER ICK_LIBEXEC HTTP2_PREFIX RECEIVER --pauly-receiver [host options...]
node tests/test-pauly-handoff.mjs RECEIVER GREASE PAULY_MOCK_CODE
```

Use absolute paths for the executable and dependency arguments. The test
starts a loopback TLS/HTTP2 server, runs the normal Pauly sender against a
synthetic archive shortlist, interrupts the response after the server has
received its request, then retries in a fresh process with the shortlist
removed. It compares both request bodies, the original FastChat journal,
the earlier exchange and the reply recorded by Pauly. Chat Completions and
Responses each run separately. It also checks stale journal, request, attempt
and original bindings, malformed UTF-8, escaped-body overflow, a mismatched
retry prompt and attempted replay after successful delivery.

Use a Pauly sender with `head-tail` support for the positional cases. The test
sends three ordinary turns through the loopback provider, then checks the
fourth request against the independently specified opening exchange, latest
exchange and exact current message. Its receiver reads the frozen turn's
`position-policy.tsv` marker to choose the complete-prompt handoff on both
the original send and the retry. A middle exchange and a FastChat-only
journal message must be absent on the wire. The test reopens both stores,
retries the interrupted request and checks the delivered reply.

The HTTP/2 qualification workflow includes `pauly-handoff-receiver` in its
artifact. The cross-repository test runs wherever both that executable and the
Pauly sender are available.
