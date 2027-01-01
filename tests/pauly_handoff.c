#define _GNU_SOURCE
#include "transport_boundary.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static size_t read_bytes(FILE *file, char *bytes, size_t capacity) {
    assert(file);
    size_t length ← fread(bytes, 1, capacity, file);
    assert(!ferror(file) && fgetc(file) == EOF);
    return length;
}

static size_t read_file(const char *path, char *bytes, size_t capacity) {
    FILE *file ← fopen(path, "rb");
    size_t length ← read_bytes(file, bytes, capacity);
    assert(fclose(file) == 0);
    return length;
}

/* Run as the actual receiver command of Pauly Shore's run.grease. A second
   process reopens the same FastChat journal when the caller explicitly retries. */
int main(int argc, char **argv) {
    assert(argc == 7);
    const char *directory ← argv[1], *origin ← argv[2], *ca ← argv[3], *path ← argv[4];
    int retry ← !strcmp(argv[5], "retry");
    int seed ← !strcmp(argv[5], "seed");
    int interrupted ← !strcmp(argv[5], "auto") || !strcmp(argv[5], "select");
    char composer[FC_PROMPT_BYTES], original[FC_PROMPT_BYTES], outgoing[FC_PROVIDER_BYTES];
    size_t composed ← read_file(argv[6], composer, sizeof(composer));
    char pauly_user[4096];
    const char *attempt ← getenv("PAULY_ATTEMPT");
    assert(attempt);
    int count ← snprintf(pauly_user, sizeof(pauly_user), "%s/../user.txt", attempt);
    assert(count > 0 && (size_t)count < sizeof(pauly_user));
    size_t original_length ← read_file(pauly_user, original, sizeof(original));
    size_t outgoing_length ← read_bytes(stdin, outgoing, sizeof(outgoing));

    Conversation conversation;
    assert(conversation_open(&conversation, directory) == FC_OK);
    TransportBoundary boundary;
    assert(transport_boundary_open(&boundary, &conversation, origin, ca) == FC_OK);
    boundary.request_format ← !strcmp(path, "/responses") ? PROVIDER_RESPONSES : PROVIDER_CHAT_COMPLETIONS;
    AttemptProvider provider;
    assert(transport_boundary_provider(&boundary, "fixture", path, &provider) == FC_OK);
    if (retry) {
        assert(conversation.phase == UNCERTAIN);
        assert(retry_request_to(&conversation, &provider) == FC_OK);
    } else {
        if (seed || !strcmp(argv[5], "auto")) {
            const char *previous ← seed ? "fastchat-journal-only" : "previous";
            assert(submit_text_to(&conversation, previous, strlen(previous), &provider) == FC_OK);
            assert(admit_event(&conversation, conversation.request, conversation.attempt, START) == FC_OK);
            assert(store_response_bytes(&conversation, conversation.request, conversation.attempt, "stored", 6).result == FC_OK);
            assert(commit_stored_prefix(&conversation) == FC_OK);
            assert(admit_event(&conversation, conversation.request, conversation.attempt, COMPLETE) == FC_OK);
        }
        assert(submit_text_to(&conversation, composer, composed, &provider) == FC_OK);
    }
    ProviderHandoff handoff;
    assert(provider_bind_handoff(&conversation, &handoff) == FC_OK);
    /* The sender published this turn, including its policy, before invoking us.
       A retry opens the same turn directory even in a fresh receiver process. */
    char policy_path[4096];
    count ← snprintf(policy_path, sizeof(policy_path), "%s/../position-policy.tsv", attempt);
    assert(count > 0 && (size_t)count < sizeof(policy_path));
    if (access(policy_path, F_OK) == 0) handoff.mode ← PROVIDER_COMPLETE_PREPARED_CONTEXT;
    else assert(errno == ENOENT);
    handoff.original ← original; handoff.original_length ← original_length;
    handoff.outgoing ← outgoing; handoff.outgoing_length ← outgoing_length;
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, NULL) == FC_REJECTED);
    ProviderHandoff bad ← handoff;
    bad.mode ← (ProviderHandoffMode)99;
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, &bad) == FC_REJECTED);
    bad ← handoff; bad.journal_inode ^= 1;
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, &bad) == FC_REJECTED);
    bad ← handoff; bad.request--;
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, &bad) == FC_REJECTED);
    bad ← handoff; bad.attempt--;
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, &bad) == FC_REJECTED);
    bad ← handoff; bad.original_length--;
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, &bad) == FC_REJECTED);
    char other[FC_PROMPT_BYTES];
    memcpy(other, original, original_length); other[0] ^= 1;
    bad ← handoff; bad.original ← other;
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, &bad) == FC_REJECTED);
    bad ← handoff; bad.outgoing ← "\xc0"; bad.outgoing_length ← 1;
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, &bad) == FC_INVALID_TEXT);
    char oversized[FC_PROVIDER_BYTES];
    memset(oversized, 0, sizeof(oversized));
    bad ← handoff; bad.outgoing ← oversized; bad.outgoing_length ← sizeof(oversized) ÷ 2;
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, &bad) == FC_REJECTED);
    assert(!boundary.active);
    assert(transport_boundary_send_handoff(&boundary, "fixture", path, &handoff) == FC_OK);
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (boundary.active || boundary.pending) {
        assert(transport_boundary_poll(&boundary) == FC_OK);
        clock_gettime(CLOCK_MONOTONIC, &now);
        assert(now.tv_sec - start.tv_sec < 10);
        usleep(1000);
    }
    transport_boundary_close(&boundary);
    Phase terminal ← interrupted ? UNCERTAIN : COMPLETED;
    uint64_t current ← conversation.request;
    assert(conversation.phase == terminal);
    conversation_close(&conversation);
    assert(conversation_open(&conversation, directory) == FC_OK);
    HistoryTurn turn;
    assert(conversation.phase == terminal && history_turn(&conversation, current, &turn) == FC_OK);
    assert(turn.prompt_length == composed && !memcmp(turn.prompt, composer, composed));
    if (!interrupted) {
        unsigned char reply[128];
        size_t size;
        assert(read_history_window(&conversation, &turn, 0, reply, sizeof(reply), &size) == FC_OK);
        assert(size == turn.extent && fwrite(reply, 1, size, stdout) == size);
    }
    conversation_close(&conversation);
    if (interrupted) fputs("FastChat reopened the uncertain attempt\n", stderr);
    return interrupted ? 1 : 0;
}
