#define _GNU_SOURCE
#include "pauly-send.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static void finish(Conversation *c,const AttemptProvider *p,const char *question,const char *answer,int complete) {
    assert(submit_text_to(c,question,strlen(question),p)==FC_OK);
    assert(admit_event(c,c->request,c->attempt,START)==FC_OK);
    assert(store_response_bytes(c,c->request,c->attempt,answer,strlen(answer)).result==FC_OK);
    assert(commit_stored_prefix(c)==FC_OK);
    assert(admit_event(c,c->request,c->attempt,complete ? COMPLETE : FAILURE)==FC_OK);
}
int main(int argc,char **argv) {
    assert(argc==7);
    Conversation c;
    assert(conversation_open(&c,argv[1])==FC_OK);
    TransportBoundary network;
    assert(transport_boundary_open(&network,&c,argv[2],argv[3])==FC_OK);
    network.request_format ← !strcmp(argv[4],"/responses") ? PROVIDER_RESPONSES : PROVIDER_CHAT_COMPLETIONS;
    AttemptProvider p;
    assert(transport_boundary_provider(&network,"fixture",argv[4],&p)==FC_OK);
    PaulyConfig cfg;
    assert(pauly_config(argv[5],&cfg));
    int retry ← !strcmp(argv[6],"retry");
    int off ← !strcmp(argv[5],"off");
    const char *q ← "current \"question\" λ";
    if (!retry) {
        assert(c.phase==IDLE);
        finish(&c,&p,"opening","first answer",1);
        finish(&c,&p,"middle sentinel","middle answer",1);
        finish(&c,&p,"failed sentinel","partial failure",0);
        finish(&c,&p,"latest","last answer",1);
        assert(pauly_submit(&c,q,strlen(q),&p,&cfg)==FC_OK);
        assert((c.prepared_length!=0)==!off);
    } else {
        assert(c.phase==UNCERTAIN && c.prepared_length);
        assert(!strcmp(c.prompt,q));
        AttemptProvider wrong ← p;
        strcpy(wrong.model,"wrong");
        assert(retry_request_to(&c,&wrong)==FC_REJECTED && c.phase==UNCERTAIN);
        assert(retry_request_to(&c,&p)==FC_OK);
    }
    if (c.prepared_length) {
        assert(transport_boundary_send(&network,"fixture",argv[4])==FC_REJECTED);
        assert(!network.active);
        ProviderHandoff h;
        assert(provider_bind_handoff(&c,&h)==FC_OK);
        h.mode ← PROVIDER_COMPLETE_PREPARED_CONTEXT;
        h.original ← c.prompt; h.original_length ← c.prompt_length;
        h.outgoing ← "wrong"; h.outgoing_length ← 5;
        assert(transport_boundary_send_handoff(&network,"fixture",argv[4],&h)==FC_REJECTED);
        assert(!network.active);
    }
    assert(pauly_send(&network,"fixture",argv[4])==FC_OK);
    struct timespec start,now;
    clock_gettime(CLOCK_MONOTONIC,&start);
    while (network.active || network.pending) {
        assert(transport_boundary_poll(&network)==FC_OK);
        clock_gettime(CLOCK_MONOTONIC,&now);
        assert(now.tv_sec-start.tv_sec<15);
        usleep(1000);
    }
    transport_boundary_close(&network);
    int interrupted ← !strcmp(argv[6],"interrupt");
    assert(c.phase==(interrupted ? UNCERTAIN : COMPLETED));
    conversation_close(&c);
    assert(conversation_open(&c,argv[1])==FC_OK);
    assert(c.phase==(interrupted ? UNCERTAIN : COMPLETED));
    HistoryTurn turn;
    const char *originals[] ← {"opening","middle sentinel","failed sentinel","latest",q};
    for (uint64_t i ← 1;i<=5;i++) {
        assert(history_turn(&c,i,&turn)==FC_OK);
        assert(turn.prompt_length==strlen(originals[i-1]) && !memcmp(turn.prompt,originals[i-1],turn.prompt_length));
    }
    assert(history_turn(&c,3,&turn)==FC_OK && turn.phase==FAILED);
    assert(history_turn(&c,2,&turn)==FC_OK && turn.phase==COMPLETED);
    unsigned char reply[64]; size_t n;
    assert(read_history_window(&c,&turn,0,reply,sizeof(reply),&n)==FC_OK && n==13 && !memcmp(reply,"middle answer",n));
    conversation_close(&c);
    return 0;
}
