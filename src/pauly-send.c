#include "pauly-send.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { PAULY_MAX_EXCHANGES ← 4096 };
static int frame(char *bytes, size_t capacity, uint64_t id, const char *role) {
    int n ← snprintf(bytes,capacity,"\n\n[history %06llu/%s.txt]\n",(unsigned long long)id,role);
    return n > 0 && (size_t)n < capacity ? n : -1;
}
static Result append(char *out, size_t capacity, size_t *length, const void *bytes, size_t amount) {
    if (*length > capacity || amount > capacity-*length) return FC_REJECTED;
    memcpy(out+*length,bytes,amount); *length += amount; return FC_OK;
}
Result pauly_submit(Conversation *c, const char *text, size_t length,
    const AttemptProvider *provider, const PaulyConfig *config) {
    if (!config || config->mode == PAULY_OFF) return submit_text_to(c,text,length,provider);
    if (!provider || (provider->backend != PROVIDER_CHAT && provider->backend != PROVIDER_RESPONSE)
        || !text || !length || length > FC_PROMPT_BYTES || length > config->budget
        || config->budget > FC_PREPARED_BYTES || !config->width || config->width > 64
        || !(c->phase == IDLE || c->phase == COMPLETED || c->phase == CANCELLED || c->phase == FAILED))
        return FC_REJECTED;
    /* Compact inventory, not copies of the historical messages. Linear scans
       over the authoritative journal; cap explicitly rather than truncate. */
    size_t capacity ← c->request < PAULY_MAX_EXCHANGES ? (size_t)c->request : PAULY_MAX_EXCHANGES;
    PaulyPosition *items ← capacity ? calloc(capacity,sizeof(*items)) : NULL;
    size_t *pool ← capacity ? calloc(capacity,sizeof(*pool)) : NULL;
    if (capacity && (!items || !pool)) { free(items); free(pool); return FC_REJECTED; }
    Result result ← FC_OK;
    uint64_t cursor ← 0;
    size_t count ← 0;
    HistoryTurn turn;
    char label[64];
    while (result == FC_OK) {
        result ← history_next(c,&cursor,&turn);
        if (result != FC_OK || !turn.request) break;
        if (turn.phase != COMPLETED) continue;
        if (count == capacity) { result ← FC_REJECTED; break; }
        int user ← frame(label,sizeof(label),turn.request,"user");
        int reply ← frame(label,sizeof(label),turn.request,"reply");
        if (user < 0 || reply < 0 || turn.extent > UINT64_MAX-turn.prompt_length-(unsigned)user-(unsigned)reply) {
            result ← FC_CORRUPT; break;
        }
        items[count++] ← (PaulyPosition){turn.request,turn.extent+turn.prompt_length+(unsigned)user+(unsigned)reply,0,0};
    }
    if (result == FC_OK && !pauly_position(items,pool,count,config->mode,config->width,config->seed,config->budget-length))
        result ← FC_REJECTED;
    char outgoing[FC_PREPARED_BYTES];
    size_t size ← 0;
    if (result == FC_OK) result ← append(outgoing,config->budget,&size,text,length);
    cursor ← 0;
    size_t next ← 0;
    while (result == FC_OK && next < count) {
        while (next < count && !items[next].included) next++;
        if (next == count) break;
        result ← history_next(c,&cursor,&turn);
        if (result != FC_OK) break;
        if (!turn.request || turn.request > items[next].id) { result ← FC_CORRUPT; break; }
        if (turn.request != items[next].id) continue;
        if (turn.phase != COMPLETED) { result ← FC_CORRUPT; break; }
        int n ← frame(label,sizeof(label),turn.request,"user");
        if (n < 0) { result ← FC_CORRUPT; break; }
        result ← append(outgoing,config->budget,&size,label,(size_t)n);
        if (result == FC_OK) result ← append(outgoing,config->budget,&size,turn.prompt,turn.prompt_length);
        n ← frame(label,sizeof(label),turn.request,"reply");
        if (n < 0) { result ← FC_CORRUPT; break; }
        if (result == FC_OK) result ← append(outgoing,config->budget,&size,label,(size_t)n);
        uint64_t offset ← 0;
        while (result == FC_OK && offset < turn.extent) {
            unsigned char window[FC_VIEW_BYTES];
            size_t amount;
            result ← read_history_window(c,&turn,offset,window,sizeof(window),&amount);
            if (result != FC_OK) break;
            if (!amount) { result ← FC_CORRUPT; break; }
            result ← append(outgoing,config->budget,&size,window,amount);
            offset += amount;
        }
        next++;
    }
    free(items); free(pool);
    /* Keep local composer on escaped-body overflow. The provider remains the
       final authority; this bound accounts for every escape and its envelope. */
    if (result == FC_OK) {
        size_t escaped ← 0;
        for (size_t i ← 0; i < size; i++) {
            unsigned char byte ← (unsigned char)outgoing[i];
            escaped += byte < 32 ? 6 : byte == '"' || byte == '\\' ? 2 : 1;
        }
        if (escaped > FC_PROVIDER_BYTES-256) result ← FC_REJECTED;
    }
    if (result == FC_OK) result ← submit_prepared_text_to(c,text,length,provider,outgoing,size);
    return result;
}
Result pauly_send(TransportBoundary *network, const char *model, const char *path) {
    Conversation *c ← network->provider.conversation;
    if (!c->prepared_length) return transport_boundary_send(network,model,path);
    ProviderHandoff handoff;
    Result result ← provider_bind_handoff(c,&handoff);
    if (result != FC_OK) return result;
    handoff.mode ← PROVIDER_COMPLETE_PREPARED_CONTEXT;
    handoff.original ← c->prompt; handoff.original_length ← c->prompt_length;
    handoff.outgoing ← c->prepared; handoff.outgoing_length ← c->prepared_length;
    return transport_boundary_send_handoff(network,model,path,&handoff);
}
