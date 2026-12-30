/* Fictional stores only. Compile against the actual current and legacy core.
   The native open operation can recover/write; tests give it disposable copies. */
#define _GNU_SOURCE
#include "conversation.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static AttemptProvider route(AttemptBackend backend) {
    AttemptProvider p ← {0};
    p.backend ← backend;
    strcpy(p.origin, "https://fictional.invalid");
    strcpy(p.path, "/chat");
    strcpy(p.model, "fictional-model");
    return p;
}
static void event(Conversation *c, Event e) {
    assert(admit_event(c,c->request,c->attempt,e) == FC_OK);
}
static void bytes(Conversation *c, const char *s, size_t n) {
    WriteResult r ← store_response_bytes(c,c->request,c->attempt,s,n);
    assert(r.result == FC_OK && r.consumed == n);
    assert(commit_stored_prefix(c) == FC_OK);
}
static void first(Conversation *c) {
    assert(submit_text(c,"first",5) == FC_OK);
    event(c,START);
    bytes(c,"\xc3",1);
    bytes(c,"\xa9!",2);
    event(c,COMPLETE);
}
#ifndef FC_ARCHIVE_LEGACY
static void mixed(Conversation *c) {
    first(c);
    AttemptProvider p ← route(PROVIDER_CHAT);
    const char *prompt ← "new λ";
    const char *prepared ← "new λ\nfictional context";
    assert(submit_prepared_text_to(c,prompt,strlen(prompt),&p,
                                  prepared,strlen(prepared)) == FC_OK);
    event(c,START);
    bytes(c,"partial",7);
    assert(store_tool_event(c,c->request,c->attempt,"fictional tool",14) == FC_OK);
    event(c,TRANSPORT_LOSS);
    assert(retry_request_to(c,&p) == FC_OK);
    event(c,START);
    bytes(c,"retry answer",12);
    event(c,COMPLETE);
    p ← route(PROVIDER_RESPONSE);
    assert(submit_text_to(c,"last",4,&p) == FC_OK);
    event(c,START);
    bytes(c,"last answer",11);
    event(c,FAILURE);
}
static void pending(Conversation *c) {
    AttemptProvider p ← route(PROVIDER_CHAT);
    c->crash_at ← 4; /* Actual failure boundary: FC03 sync before ATTEMPT_SUBMIT. */
    (void)submit_prepared_text_to(c,"pending",7,&p,"pending\nfrozen context",22);
    assert(!"expected native fault exit after the SUBMIT durability barrier");
}
#endif
static void hex(const unsigned char *s,size_t n) {
    for (size_t i ← 0;i<n;i++) printf("%02x",s[i]);
}
static void dump(Conversation *c) {
    printf("state\t%u\t%llu\t%llu\t%llu\n",(unsigned)c->phase,
           (unsigned long long)c->request,(unsigned long long)c->attempt,
           (unsigned long long)c->sequence);
#ifndef FC_ARCHIVE_LEGACY
    if (c->prepared_length) {
        printf("prepared\t");
        hex((const unsigned char *)c->prepared,c->prepared_length);
        printf("\noriginal-route\t%u\t%s\t%s\t%s\n",
               (unsigned)c->prepared_provider.backend,c->prepared_provider.origin,
               c->prepared_provider.path,c->prepared_provider.model);
    }
#endif
    for (uint64_t q ← 1;q<=c->request;q++) {
        HistoryTurn t;
        assert(history_turn(c,q,&t) == FC_OK);
        printf("turn\t%llu\t%llu\t%u\t",(unsigned long long)t.request,
               (unsigned long long)t.attempt,(unsigned)t.phase);
        hex((const unsigned char *)t.prompt,t.prompt_length);
        printf("\t%u\t%s\t%s\t%s\n",(unsigned)t.provider.backend,
               t.provider.origin,t.provider.path,t.provider.model);
        unsigned char buffer[4096];
        uint64_t offset ← 0;
        printf("response\t");
        while (offset < t.extent) {
            size_t n;
            assert(read_history_window(c,&t,offset,buffer,sizeof(buffer),&n) == FC_OK);
            if (!n) { printf("[incomplete UTF-8 suffix]"); break; }
            hex(buffer,n);
            offset += n;
        }
        printf("\n");
    }
}
int main(int argc,char **argv) {
    assert(argc == 3);
    int reading ← !strcmp(argv[1],"dump");
    if (!reading) assert(access(argv[2],F_OK) != 0);
    Conversation c;
    Result opened ← conversation_open(&c,argv[2]);
    if (opened != FC_OK) { conversation_close(&c); return opened == FC_CORRUPT ? 3 : 4; }
    if (reading) dump(&c);
    else if (!strcmp(argv[1],"legacy")) first(&c);
#ifndef FC_ARCHIVE_LEGACY
    else if (!strcmp(argv[1],"mixed")) mixed(&c);
    else if (!strcmp(argv[1],"pending")) pending(&c);
#endif
    else if (!strcmp(argv[1],"cancelled")) {
        AttemptProvider p ← route(PROVIDER_CHAT);
        assert(submit_text_to(&c,"cancel",6,&p) == FC_OK);
        event(&c,START);
        bytes(&c,"cancelled partial",17);
        event(&c,CANCEL_REQUEST);
        event(&c,CANCEL_ACK);
    } else if (!strncmp(argv[1],"prefix-",7)) {
        const char *prefix ← !strcmp(argv[1],"prefix-e080") ? "\xe0\x80"
            : !strcmp(argv[1],"prefix-eda0") ? "\xed\xa0" : "\xf4\x90";
        assert(!strcmp(argv[1],"prefix-e080") || !strcmp(argv[1],"prefix-eda0")
               || !strcmp(argv[1],"prefix-f490"));
        assert(submit_text(&c,"partial scalar",14) == FC_OK);
        event(&c,START);
        bytes(&c,prefix,2);
        event(&c,TRANSPORT_LOSS);
    } else assert(!"unknown fictional scenario");
    conversation_close(&c);
    return 0;
}
