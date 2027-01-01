#define _GNU_SOURCE
#include "conversation.h"
#include "fixture_transport.h"
#include "render_policy.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct { unsigned char *bytes; size_t length, capacity; int finished; } RamControl;
static int ram_write(RamControl *sink, const void *bytes, size_t length) {
    if (sink->finished) return 0;
    if (length > sink->capacity - sink->length) {
        size_t capacity ← sink->capacity ? sink->capacity : 4096;
        while (capacity - sink->length < length) capacity ← capacity * 2;
        unsigned char *storage ← realloc(sink->bytes, capacity);
        if (!storage) return 0;
        sink->bytes ← storage;
        sink->capacity ← capacity;
    }
    memcpy(sink->bytes + sink->length, bytes, length);
    sink->length ← sink->length + length;
    return 1;
}
static void ram_finish(RamControl *sink) { sink->finished ← 1; }
static double clock_seconds(clockid_t clock) {
    struct timespec time;
    assert(clock_gettime(clock, &time) == 0);
    return (double)time.tv_sec + (double)time.tv_nsec ÷ 1000000000.0;
}
static void remove_directory(const char *path) {
    DIR *directory ← opendir(path);
    assert(directory);
    struct dirent *entry;
    while ((entry ← readdir(directory))) {
        if (entry->d_name[0] != '.') assert(unlinkat(dirfd(directory), entry->d_name, 0) == 0);
    }
    assert(closedir(directory) == 0);
    assert(rmdir(path) == 0);
}
static void fresh_conversation(Conversation *conversation, char *path) {
    strcpy(path, "/tmp/fastchat-test-XXXXXX");
    assert(mkdtemp(path));
    assert(conversation_open(conversation, path) == FC_OK);
    assert(submit_text(conversation, "hello", 5) == FC_OK);
    assert(admit_event(conversation, conversation->request, conversation->attempt, START) == FC_OK);
}
static void finish_conversation(Conversation *conversation) {
    assert(admit_event(conversation, conversation->request, conversation->attempt, COMPLETE) == FC_OK);
    assert(conversation->phase == COMPLETED);
    assert(extents_are_ordered(conversation));
}
static void expect_bytes(Conversation *conversation, const unsigned char *expected, size_t length) {
    unsigned char actual[FC_VIEW_BYTES];
    uint64_t offset ← 0;
    while (offset < length) {
        size_t count;
        assert(read_response_window(conversation, offset, 0, actual, sizeof(actual), &count) == FC_OK);
        assert(count && count <= length - offset);
        assert(memcmp(actual, expected + offset, count) == 0);
        offset ← offset + count;
    }
    assert(conversation->extents.committed == length);
}
static void feed_bytes(Conversation *conversation, const unsigned char *bytes, size_t length) {
    WriteResult written ← store_response_bytes(conversation, conversation->request,
                                               conversation->attempt, bytes, length);
    assert(written.result == FC_OK && written.consumed == length);
    assert(extents_are_ordered(conversation));
}
static void prefix_visibility_case(void) {
    Conversation conversation;
    char path[64];
    fresh_conversation(&conversation, path);
    unsigned char bytes[FC_BATCH_BYTES];
    memset(bytes, 'a', sizeof(bytes));
    bytes[FC_BATCH_BYTES - 1] ← 0xe2;
    feed_bytes(&conversation, bytes, sizeof(bytes));
    assert(conversation.extents.committed == FC_BATCH_BYTES);
    unsigned char view[FC_VIEW_BYTES];
    size_t length;
    assert(render_stored_window(&conversation, 0, view, sizeof(view), &length) == FC_OK);
    assert(length == (renderer_follows_prefixes() ? FC_VIEW_BYTES : 0));
    assert(render_stored_window(&conversation, FC_BATCH_BYTES - 1, view, sizeof(view), &length) == FC_OK);
    assert(length == 0);
    static const unsigned char continuation[] ← { 0x82, 0xac };
    feed_bytes(&conversation, continuation, sizeof(continuation));
    /* Written UTF-8 continuation is ineligible until the next durable prefix. */
    assert(render_stored_window(&conversation, FC_BATCH_BYTES - 1, view, sizeof(view), &length) == FC_OK);
    assert(length == 0);
    assert(commit_stored_prefix(&conversation) == FC_OK);
    assert(render_stored_window(&conversation, FC_BATCH_BYTES - 1, view, sizeof(view), &length) == FC_OK);
    assert(length == (renderer_follows_prefixes() ? 3u : 0u));
    finish_conversation(&conversation);
    assert(render_stored_window(&conversation, FC_BATCH_BYTES - 1, view, sizeof(view), &length) == FC_OK);
    assert(length == 3 && memcmp(view, "\xe2\x82\xac", 3) == 0);
    conversation_close(&conversation);
    remove_directory(path);
    puts("PASS branch renderer policy, committed prefixes, UTF-8 visibility eligibility");
}
static void response_cases(void) {
    static const unsigned char hostile[] ← "A\xe2\x82\xac\xf0\x9f\x99\x82\n";
    for (size_t length ← 0; length <= sizeof(hostile) - 1; length ← length + 1) {
        /* Every byte cut in a valid body, not a fixture that truncates the body. */
        Conversation conversation;
        char path[64];
        fresh_conversation(&conversation, path);
        feed_bytes(&conversation, hostile, length);
        feed_bytes(&conversation, hostile + length, sizeof(hostile) - 1 - length);
        unsigned char window[FC_VIEW_BYTES];
        size_t shown;
        assert(read_response_window(&conversation, 0, 0, window, sizeof(window), &shown) == FC_OK);
        assert(shown == 0);
        finish_conversation(&conversation);
        expect_bytes(&conversation, hostile, sizeof(hostile) - 1);
        uint64_t events ← conversation.sequence;
        assert(admit_event(&conversation, conversation.request, conversation.attempt, COMPLETE) == FC_REJECTED);
        assert(conversation.sequence == events);
        conversation_close(&conversation);
        assert(conversation_open(&conversation, path) == FC_OK);
        assert(conversation.phase == COMPLETED && conversation.sequence == events);
        expect_bytes(&conversation, hostile, sizeof(hostile) - 1);
        conversation_close(&conversation);
        remove_directory(path);
    }
    Conversation empty;
    char path[64];
    fresh_conversation(&empty, path);
    feed_bytes(&empty, NULL, 0);
    finish_conversation(&empty);
    assert(empty.extents.committed == 0);
    conversation_close(&empty);
    assert(conversation_open(&empty, path) == FC_OK && empty.phase == COMPLETED);
    conversation_close(&empty);
    remove_directory(path);
    puts("PASS empty, one/many chunks, every UTF-8 cut, disk-first visibility, duplicate terminal, completed replay");
}
static void arena_reuse_case(void) {
    Conversation conversation;
    char path[64];
    unsigned char first[257];
    static const unsigned char second[] ← "second";
    memset(first, 'r', sizeof(first));

    fresh_conversation(&conversation, path);
    feed_bytes(&conversation, first, sizeof(first));
    finish_conversation(&conversation);

    uint64_t first_end ← conversation.response_base + conversation.extents.committed;
    uint64_t arena_capacity ← conversation.arena_capacity;
    uint64_t reserve_calls ← conversation.measurements.reserve_calls;
    assert(arena_capacity > first_end);
    assert(reserve_calls == 1 && conversation.measurements.reserve_bytes == arena_capacity);

    assert(submit_text(&conversation, "again", 5) == FC_OK);
    assert(admit_event(&conversation, conversation.request,
                       conversation.attempt, START) == FC_OK);
    assert(conversation.response_base == first_end);
    assert(conversation.arena_capacity == arena_capacity);
    assert(conversation.extents.capacity == arena_capacity - first_end);

    feed_bytes(&conversation, second, sizeof(second) - 1);
    finish_conversation(&conversation);
    assert(conversation.arena_capacity == arena_capacity);
    assert(conversation.measurements.reserve_calls == reserve_calls);
    expect_bytes(&conversation, second, sizeof(second) - 1);

    uint64_t second_base ← conversation.response_base;
    conversation_close(&conversation);
    assert(conversation_open(&conversation, path) == FC_OK);
    assert(conversation.phase == COMPLETED);
    assert(conversation.response_base == second_base);
    assert(!conversation.measurements.reserve_calls && !conversation.measurements.reserve_bytes);
    assert(conversation.arena_capacity == arena_capacity);
    expect_bytes(&conversation, second, sizeof(second) - 1);
    conversation_close(&conversation);
    remove_directory(path);
    puts("PASS shared response arena reuses reserved tail across attempts and replay");
}

/* FC02 seals a range. A later reply may use the rest of the same file. */
static void arena_boundary_cases(void) {
    static const size_t lengths[] ← {1, 65534, 65535, 65536};
    static unsigned char second[65536];
    memset(second, 'b', sizeof(second));
    for (size_t i ← 0; i < 4; i ← i + 1) {
        Conversation conversation;
        char path[64];
        fresh_conversation(&conversation, path);
        feed_bytes(&conversation, (const unsigned char *)"a", 1);
        finish_conversation(&conversation);
        assert(conversation.measurements.reserve_calls == 1);
        assert(conversation.measurements.reserve_bytes == 65536);
        assert(submit_text(&conversation, "next", 4) == FC_OK);
        assert(admit_event(&conversation, conversation.request, conversation.attempt, START) == FC_OK);
        size_t length ← lengths[i];
        feed_bytes(&conversation, second, length);
        finish_conversation(&conversation);
        uint64_t end ← 1 + length;
        uint64_t blocks ← end > 65536 ? 2 : 1;
        struct stat status;
        assert(fstat(conversation.response, &status) == 0);
        assert((uint64_t)status.st_size == blocks * 65536);
        assert(conversation.measurements.reserve_calls == blocks);
        assert(conversation.measurements.reserve_bytes == (uint64_t)status.st_size);
        assert(conversation.measurements.data_bytes == end);
        conversation_close(&conversation);

        assert(conversation_open(&conversation, path) == FC_OK);
        assert(conversation.phase == COMPLETED && conversation.response_base == 1);
        assert(conversation.arena_high_water == end);
        assert(conversation.arena_capacity == blocks * 65536);
        assert(conversation.measurements.reserve_calls == 0);
        expect_bytes(&conversation, second, length);
        /* A byte in the earlier sealed range still belongs to its own CRC. */
        assert(pwrite(conversation.response, "x", 1, 0) == 1);
        assert(fsync(conversation.response) == 0);
        conversation_close(&conversation);
        assert(conversation_open(&conversation, path) == FC_CORRUPT);
        assert(conversation.poisoned && !conversation.extents.eligible);
        conversation_close(&conversation);
        remove_directory(path);
    }
    puts("PASS FC02 reservation and sealed ranges at 2, 65535, 65536 and 65537 bytes");
}

/* Mutate real records, then repair their CRCs so each refusal exercises
   semantic admission rather than an accidental checksum failure. */
static void stamp(unsigned char *record) {
    size_t length ← record[4];
    memset(record + 60, 0, 4);
    uint32_t crc ← checksum_bytes(0xffffffffu, record, length);
    for (int i ← 0; i < 4; i ← i + 1) record[60 + i] ← (unsigned char)(crc >> (8 * i));
}
static void replay_contract_cases(void) {
    for (int change ← 0; change <= 6; change ← change + 1) {
        Conversation conversation;
        char path[64];
        fresh_conversation(&conversation, path);
        feed_bytes(&conversation, (const unsigned char *)"ab", 2);
        assert(commit_stored_prefix(&conversation) == FC_OK);
        feed_bytes(&conversation, (const unsigned char *)"cd", 2);
        finish_conversation(&conversation);
        unsigned char history[69 + 4 * 64], copy[sizeof(history)];
        size_t size ← sizeof(history);
        int fd ← conversation.journal;
        assert(conversation.journal_end == size && pread(fd, history, size, 0) == (ssize_t)size);
        unsigned char *start ← history + 69, *first ← start + 64, *second ← first + 64;
        unsigned char *done ← second + 64;
        if (change == 1) {
            history[4] ← 64;
            history[48] ← 0;
            stamp(history);
            memmove(history + 64, start, size - 69);
            size ← size - 5;
        } else if (change == 2) {
            history[68] ← 0xe2;
            stamp(history);
        } else if (change == 3) {
            memcpy(start + 32, first + 32, 12);
            stamp(start);
        } else if (change == 4) {
            memmove(second, done, 64);
            second[8] ← 4;
            stamp(second);
            size ← size - 64;
        } else if (change == 5) {
            memcpy(second + 32, first + 32, 12);
            stamp(second);
        } else if (change == 6) done[4] ← 65;
        assert(pwrite(fd, history, size, 0) == (ssize_t)size);
        assert(ftruncate(fd, (off_t)size) == 0 && fsync(fd) == 0);
        conversation_close(&conversation);
        assert(conversation_open(&conversation, path) == (change ? FC_CORRUPT : FC_OK));
        if (change) {
            assert(conversation.poisoned && conversation.phase == FAILED);
            assert(!conversation.prompt_length && !conversation.extents.eligible);
            assert(submit_text(&conversation, "new", 3) == FC_STORAGE_ERROR);
        } else {
            assert(conversation.phase == COMPLETED && conversation.measurements.barrier_count >= 2);
            expect_bytes(&conversation, (const unsigned char *)"abcd", 4);
        }
        struct stat status;
        assert(fstat(conversation.journal, &status) == 0 && status.st_size == (off_t)size);
        assert(pread(conversation.journal, copy, size, 0) == (ssize_t)size && !memcmp(copy, history, size));
        conversation_close(&conversation);
        remove_directory(path);
    }
    puts("PASS growing prefixes and unchanged refusal of impossible prompts, extents and tail lengths");
}
static void cancellation_cases(void) {
    Conversation pending;
    char pending_path[] ← "/tmp/fastchat-cancel-XXXXXX";
    assert(mkdtemp(pending_path));
    assert(conversation_open(&pending, pending_path) == FC_OK);
    assert(submit_text(&pending, "hello", 5) == FC_OK);
    assert(admit_event(&pending, pending.request, pending.attempt, CANCEL_REQUEST) == FC_OK);
    assert(store_response_bytes(&pending, pending.request, pending.attempt, "pending", 7).result == FC_REJECTED);
    assert(admit_event(&pending, pending.request, pending.attempt, COMPLETE) == FC_REJECTED);
    assert(admit_event(&pending, pending.request, pending.attempt, START) == FC_OK);
    assert(admit_event(&pending, pending.request, pending.attempt, START) == FC_REJECTED);
    feed_bytes(&pending, (const unsigned char *)"pending", 7);
    finish_conversation(&pending);
    conversation_close(&pending);
    assert(conversation_open(&pending, pending_path) == FC_OK && pending.phase == COMPLETED);
    conversation_close(&pending);
    remove_directory(pending_path);

    for (int cancellation_wins ← 0; cancellation_wins < 2; cancellation_wins ← cancellation_wins + 1) {
        Conversation conversation;
        char path[64];
        fresh_conversation(&conversation, path);
        feed_bytes(&conversation, (const unsigned char *)"a", 1);
        assert(admit_event(&conversation, conversation.request, conversation.attempt, CANCEL_REQUEST) == FC_OK);
        assert(admit_event(&conversation, conversation.request, conversation.attempt, START) == FC_REJECTED);
        feed_bytes(&conversation, (const unsigned char *)"b", 1);
        Event first ← cancellation_wins ? CANCEL_ACK : COMPLETE;
        Event late ← cancellation_wins ? COMPLETE : CANCEL_ACK;
        assert(admit_event(&conversation, conversation.request, conversation.attempt, first) == FC_OK);
        uint64_t sequence ← conversation.sequence;
        assert(admit_event(&conversation, conversation.request, conversation.attempt, late) == FC_REJECTED);
        assert(conversation.sequence == sequence);
        conversation_close(&conversation);
        assert(conversation_open(&conversation, path) == FC_OK);
        assert(conversation.phase == (cancellation_wins ? CANCELLED : COMPLETED));
        conversation_close(&conversation);
        remove_directory(path);
    }
    Conversation failure;
    char path[64];
    fresh_conversation(&failure, path);
    assert(admit_event(&failure, failure.request, failure.attempt, FAILURE) == FC_OK);
    assert(failure.phase == FAILED);
    assert(store_response_bytes(&failure, failure.request, failure.attempt, "late", 4).result == FC_REJECTED);
    conversation_close(&failure);
    assert(conversation_open(&failure, path) == FC_OK && failure.phase == FAILED);
    conversation_close(&failure);
    remove_directory(path);
    puts("PASS pending cancellation, chunks after cancel request, both terminal race orders, explicit failure");
}
static void interrupted_cases(void) {
    Conversation conversation;
    char path[64];
    fresh_conversation(&conversation, path);
    uint64_t initial_events ← conversation.sequence;
    conversation.short_write ← 1;
    feed_bytes(&conversation, (const unsigned char *)"abc", 3);
    assert(conversation.extents.written == 3 && conversation.extents.durable == 0
           && conversation.extents.committed == 0);
    conversation.write_budget ← 2;
    WriteResult partial ← store_response_bytes(&conversation, conversation.request,
                                               conversation.attempt, "defg", 4);
    assert(partial.result == FC_STORAGE_ERROR && partial.consumed == 2);
    assert(conversation.extents.written == 5 && conversation.sequence == initial_events);
    assert(conversation.measurements.reserve_calls == 1 && conversation.measurements.reserve_bytes == 65536);
    assert(conversation.measurements.data_bytes == 5);
    assert(admit_event(&conversation, conversation.request, conversation.attempt, COMPLETE) == FC_STORAGE_ERROR);
    conversation_close(&conversation);
    assert(conversation_open(&conversation, path) == FC_OK);
    assert(conversation.phase == UNCERTAIN && conversation.recovered_partial);
    assert(conversation.extents.committed == 0);
    uint64_t old_attempt ← conversation.attempt;
    uint64_t old_request ← conversation.request;
    assert(retry_request(&conversation) == FC_OK);
    assert(conversation.request == old_request && conversation.attempt != old_attempt);
    assert(conversation.prompt_length == 5 && !memcmp(conversation.prompt, "hello", 5));
    uint64_t sequence ← conversation.sequence;
    assert(admit_event(&conversation, old_request, old_attempt, COMPLETE) == FC_REJECTED);
    assert(store_response_bytes(&conversation, old_request, old_attempt, "late", 4).result == FC_REJECTED);
    assert(conversation.sequence == sequence);
    assert(admit_event(&conversation, conversation.request, conversation.attempt, START) == FC_OK);
    feed_bytes(&conversation, (const unsigned char *)"replacement", 11);
    finish_conversation(&conversation);
    expect_bytes(&conversation, (const unsigned char *)"replacement", 11);
    conversation_close(&conversation);
    assert(conversation_open(&conversation, path) == FC_OK && conversation.phase == COMPLETED);
    expect_bytes(&conversation, (const unsigned char *)"replacement", 11);
    conversation_close(&conversation);
    remove_directory(path);

    fresh_conversation(&conversation, path);
    feed_bytes(&conversation, (const unsigned char *)"partial", 7);
    assert(admit_event(&conversation, conversation.request, conversation.attempt, TRANSPORT_LOSS) == FC_OK);
    assert(conversation.phase == UNCERTAIN && conversation.extents.committed == 7);
    conversation_close(&conversation);
    assert(conversation_open(&conversation, path) == FC_OK && conversation.phase == UNCERTAIN);
    assert(conversation.extents.committed == 7);
    conversation_close(&conversation);
    remove_directory(path);

    fresh_conversation(&conversation, path);
    feed_bytes(&conversation, (const unsigned char *)"x", 1);
    conversation.fail_barrier ← 1;
    assert(commit_stored_prefix(&conversation) == FC_STORAGE_ERROR);
    assert(conversation.extents.durable == 0 && conversation.extents.committed == 0);
    conversation_close(&conversation);
    remove_directory(path);
    fresh_conversation(&conversation, path);
    conversation.would_block ← 1;
    WriteResult blocked ← store_response_bytes(&conversation, conversation.request, conversation.attempt, "pending", 7);
    assert(blocked.result == FC_BACKPRESSURE && blocked.consumed == 0);
    assert(conversation.extents.received == 7 && conversation.extents.written == 0);
    uint64_t before_complete ← conversation.sequence;
    assert(admit_event(&conversation, conversation.request, conversation.attempt, COMPLETE) == FC_REJECTED);
    assert(conversation.sequence == before_complete && conversation.phase == GENERATING);
    conversation.would_block ← 0;
    feed_bytes(&conversation, (const unsigned char *)"pending", 7);
    finish_conversation(&conversation);
    conversation_close(&conversation);
    assert(conversation_open(&conversation, path) == FC_OK && conversation.phase == COMPLETED);
    assert(conversation.extents.received == 7 && conversation.extents.written == 7);
    expect_bytes(&conversation, (const unsigned char *)"pending", 7);
    conversation_close(&conversation);
    remove_directory(path);
    puts("PASS partial/short writes, exhaustion, failed barrier, interrupted replay, uncertainty, fresh retry, stale attempt, finish refuses unwritten received bytes");
}
static void process_death_case(void) {
    char path[] ← "/tmp/fastchat-death-XXXXXX";
    assert(mkdtemp(path));
    pid_t child ← fork();
    assert(child >= 0);
    if (!child) {
        Conversation conversation;
        if (conversation_open(&conversation, path) != FC_OK
            || submit_text(&conversation, "hello", 5) != FC_OK
            || admit_event(&conversation, conversation.request, conversation.attempt, START) != FC_OK)
            _exit(10);
        unsigned char bytes[FC_BATCH_BYTES];
        memset(bytes, 'z', sizeof(bytes));
        WriteResult written ← store_response_bytes(&conversation, conversation.request,
                                                   conversation.attempt, bytes, sizeof(bytes));
        if (written.result != FC_OK) _exit(11);
        written ← store_response_bytes(&conversation, conversation.request, conversation.attempt, "tail", 4);
        _exit(written.result == FC_OK ? 0 : 12);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    Conversation recovered;
    assert(conversation_open(&recovered, path) == FC_OK);
    assert(recovered.phase == UNCERTAIN && recovered.recovered_partial);
    assert(recovered.extents.committed == FC_BATCH_BYTES);
    conversation_close(&recovered);
    remove_directory(path);
    puts("PASS process death: committed prefix recoverable, uncommitted tail not completed");
}
static void journal_cases(void) {
    Conversation conversation;
    char path[64];
    fresh_conversation(&conversation, path);
    feed_bytes(&conversation, (const unsigned char *)"final", 5);
    finish_conversation(&conversation);
    uint64_t sequence ← conversation.sequence;
    uint64_t journal_end ← conversation.journal_end;
    assert(pwrite(conversation.journal, "FC01", 4, (off_t)journal_end) == 4);
    assert(fsync(conversation.journal) == 0);
    conversation_close(&conversation);
    assert(conversation_open(&conversation, path) == FC_OK);
    assert(conversation.phase == COMPLETED && conversation.sequence == sequence);
    struct stat status;
    assert(fstat(conversation.journal, &status) == 0 && (uint64_t)status.st_size == journal_end);
    conversation_close(&conversation);
    remove_directory(path);

    fresh_conversation(&conversation, path);
    conversation.write_budget ← 5;
    assert(admit_event(&conversation, conversation.request, conversation.attempt, FAILURE) == FC_STORAGE_ERROR);
    conversation_close(&conversation);
    assert(conversation_open(&conversation, path) == FC_OK);
    assert(conversation.phase == UNCERTAIN);
    conversation_close(&conversation);
    remove_directory(path);

    fresh_conversation(&conversation, path);
    feed_bytes(&conversation, (const unsigned char *)"body", 4);
    finish_conversation(&conversation);
    unsigned char byte ← 0;
    assert(pwrite(conversation.journal, &byte, 1, 16) == 1);
    assert(fsync(conversation.journal) == 0);
    conversation_close(&conversation);
    assert(conversation_open(&conversation, path) == FC_CORRUPT);
    conversation_close(&conversation);
    remove_directory(path);
    puts("PASS torn journal tail, interrupted terminal record, complete-record corruption rejected");
}
static void bounded_cases(void) {
    Conversation conversation;
    char path[64];
    fresh_conversation(&conversation, path);
    conversation.would_block ← 1;
    WriteResult blocked ← store_response_bytes(&conversation, conversation.request,
                                               conversation.attempt, "abc", 3);
    assert(blocked.result == FC_BACKPRESSURE && blocked.consumed == 0);
    assert(conversation.extents.written == 0);
    conversation.would_block ← 0;
    feed_bytes(&conversation, (const unsigned char *)"abc", 3);
    size_t giant_length ← 1024 * 1024;
    unsigned char *giant ← malloc(giant_length);
    assert(giant);
    memset(giant, 'm', giant_length);
    feed_bytes(&conversation, giant, giant_length);
    assert(conversation.measurements.maximum_write <= FC_WRITE_BYTES);
    finish_conversation(&conversation);
    unsigned char window[FC_VIEW_BYTES];
    size_t length;
    assert(read_response_window(&conversation, 0, 0, window, sizeof(window), &length) == FC_OK);
    assert(length == FC_VIEW_BYTES && conversation.measurements.maximum_view == FC_VIEW_BYTES);
    free(giant);
    conversation_close(&conversation);
    remove_directory(path);
    puts("PASS explicit backpressure, giant offered chunk, bounded writes/view, slow renderer retains no queue");
}
static void ram_control_case(void) {
    Conversation conversation;
    char path[64];
    fresh_conversation(&conversation, path);
    RamControl control ← {0};
    unsigned char bytes[257];
    for (size_t index ← 0; index < sizeof(bytes); index ← index + 1) bytes[index] ← (unsigned char)('a' + index % 26);
    for (size_t chunk ← 0; chunk < 333; chunk ← chunk + 1) {
        size_t length ← chunk % sizeof(bytes) + 1;
        assert(ram_write(&control, bytes, length));
        feed_bytes(&conversation, bytes, length);
    }
    ram_finish(&control);
    finish_conversation(&conversation);
    expect_bytes(&conversation, control.bytes, control.length);
    assert(!ram_write(&control, bytes, 1));
    free(control.bytes);
    conversation_close(&conversation);
    remove_directory(path);
    puts("PASS RAM control and disk exact completed logical response, sealed sinks");
}

static long resident_kib(void) {
    FILE *status ← fopen("/proc/self/statm", "r");
    unsigned long pages, resident;
    if (!status) return -1;
    int fields ← fscanf(status, "%lu %lu", &pages, &resident);
    fclose(status);
    if (fields != 2) return -1;
    return (long)(resident * (unsigned long)sysconf(_SC_PAGESIZE) ÷ 1024);
}
/* VmHWM belongs to this executable's memory image. ru_maxrss can retain the
   launcher's pre-exec high water mark and obscure this small control. */
static long image_peak_kib(void) {
    FILE *status ← fopen("/proc/self/status", "r");
    if (!status) return -1;
    char line[256];
    long peak ← -1;
    while (fgets(line, sizeof(line), status)) {
        if (sscanf(line, "VmHWM: %ld kB", &peak) == 1) break;
    }
    fclose(status);
    return peak;
}
static int benchmark_response(const char *mode, const char *path) {
    assert(policy_open() == FC_OK); /* Same bounded runtime in the RAM control. */
    int ram ← strcmp(mode, "ram") == 0;
    int streaming ← strcmp(mode, "streaming") == 0;
    if (!ram && streaming != renderer_follows_prefixes()) {
        fprintf(stderr, "benchmark mode must match this branch's renderer policy\n");
        return 2;
    }
    Conversation conversation;
    RamControl control ← {0};
    if (!ram) {
        assert(conversation_open(&conversation, path) == FC_OK);
        assert(conversation.phase == IDLE);
    }
    double send_cpu ← clock_seconds(CLOCK_PROCESS_CPUTIME_ID);
    double send_time ← clock_seconds(CLOCK_MONOTONIC);
    if (!ram) {
        assert(submit_text(&conversation, "benchmark", 9) == FC_OK);
        assert(admit_event(&conversation, conversation.request, conversation.attempt, START) == FC_OK);
    }
    unsigned char offered[FC_WRITE_BYTES];
    memset(offered, 'a', sizeof(offered));
    unsigned char viewport[FC_VIEW_BYTES];
    size_t count;
    uint64_t shown ← 0;
    uint32_t displayed_crc ← 0xffffffffu;
    double began ← clock_seconds(CLOCK_MONOTONIC);
    double cpu_began ← clock_seconds(CLOCK_PROCESS_CPUTIME_ID);
    double first_visible ← -1;
    for (size_t fragment ← 0; fragment < 2048; fragment ← fragment + 1) {
        if (ram) assert(ram_write(&control, offered, sizeof(offered)));
        else {
            feed_bytes(&conversation, offered, sizeof(offered));
            if (streaming) {
                assert(render_stored_window(&conversation, shown, viewport, sizeof(viewport), &count) == FC_OK);
                if (count) {
                    if (first_visible < 0) first_visible ← clock_seconds(CLOCK_MONOTONIC) - began;
                    displayed_crc ← checksum_bytes(displayed_crc, viewport, count);
                    shown ← shown + count;
                }
            }
        }
    }
    double generating_cpu ← clock_seconds(CLOCK_PROCESS_CPUTIME_ID) - cpu_began;
    long steady_rss ← resident_kib();
    double terminal ← clock_seconds(CLOCK_MONOTONIC);
    if (ram) ram_finish(&control);
    else finish_conversation(&conversation);
    double first_final ← -1;
    while (shown < 8 * 1024 * 1024) {
        if (ram) {
            count ← control.length - shown > sizeof(viewport) ? sizeof(viewport) : (size_t)(control.length - shown);
            memcpy(viewport, control.bytes + shown, count);
        } else assert(render_stored_window(&conversation, shown, viewport, sizeof(viewport), &count) == FC_OK);
        assert(count);
        double now ← clock_seconds(CLOCK_MONOTONIC);
        if (first_visible < 0) first_visible ← now - began;
        if (first_final < 0) first_final ← now - terminal;
        displayed_crc ← checksum_bytes(displayed_crc, viewport, count);
        shown ← shown + count;
    }
    double drained ← clock_seconds(CLOCK_MONOTONIC);
    double drain_latency ← drained - terminal;
    double total_cpu ← clock_seconds(CLOCK_PROCESS_CPUTIME_ID) - send_cpu;
    double total ← drained - send_time;
    long peak_rss ← image_peak_kib();
    if (ram) {
        printf("mode\tpeak_rss_kib\tsteady_rss_kib\tresponse_bytes\tdata_bytes\tjournal_bytes\twrites\tmax_write\tmax_view\tfirst_text_ms\tterminal_first_window_ms\tterminal_drain_ms\tgeneration_cpu_ms\treplay_ms\tresponse_crc\tsend_drain_cpu_ms\tsend_drain_ms\tsend_first_read_ms\treserve_calls\treserve_bytes\taccounted_bytes\n");
        printf("ram\t%ld\t%ld\t%zu\t0\t0\t0\t0\t%u\t%.3f\t%.3f\t%.3f\t%.3f\tNOT_APPLICABLE\t%08x\t%.3f\t%.3f\t%.3f\t0\t0\t0\n",
               peak_rss, steady_rss, control.length, FC_VIEW_BYTES, first_visible * 1000,
               first_final * 1000, drain_latency * 1000, generating_cpu * 1000, displayed_crc,
               total_cpu * 1000, total * 1000, (began - send_time + first_visible) * 1000);
        free(control.bytes);
    } else {
        StoreMeasurements measurements ← conversation.measurements;
        assert(displayed_crc == conversation.response_crc);
        conversation_close(&conversation);
        double replay_began ← clock_seconds(CLOCK_MONOTONIC);
        assert(conversation_open(&conversation, path) == FC_OK && conversation.phase == COMPLETED);
        double replay_time ← clock_seconds(CLOCK_MONOTONIC) - replay_began;
        assert(conversation.response_crc == displayed_crc && conversation.extents.committed == shown);
        conversation_close(&conversation);
        printf("mode\tpeak_rss_kib\tsteady_rss_kib\tresponse_bytes\tdata_bytes\tjournal_bytes\twrites\tmax_write\tmax_view\tfirst_text_ms\tterminal_first_window_ms\tterminal_drain_ms\tgeneration_cpu_ms\treplay_ms\tresponse_crc\tsend_drain_cpu_ms\tsend_drain_ms\tsend_first_read_ms\treserve_calls\treserve_bytes\taccounted_bytes\n");
        printf("%s\t%ld\t%ld\t%llu\t%llu\t%llu\t%llu\t%zu\t%zu\t%.3f\t%.3f\t%.3f\t%.3f\t%.3f\t%08x\t%.3f\t%.3f\t%.3f\t%llu\t%llu\t%llu\n",
               mode, peak_rss, steady_rss, (unsigned long long)shown,
               (unsigned long long)measurements.data_bytes, (unsigned long long)measurements.journal_bytes,
               (unsigned long long)measurements.write_count, measurements.maximum_write, measurements.maximum_view,
               first_visible * 1000, first_final * 1000, drain_latency * 1000,
               generating_cpu * 1000, replay_time * 1000, displayed_crc,
               total_cpu * 1000, total * 1000, (began - send_time + first_visible) * 1000,
               (unsigned long long)measurements.reserve_calls, (unsigned long long)measurements.reserve_bytes,
               (unsigned long long)(measurements.data_bytes + measurements.journal_bytes + measurements.reserve_bytes));
    }
    return 0;
}

static int fresh_process_replay(const char *path) {
    Conversation conversation;
    double began ← clock_seconds(CLOCK_MONOTONIC);
    assert(conversation_open(&conversation, path) == FC_OK && conversation.phase == COMPLETED);
    double ready ← clock_seconds(CLOCK_MONOTONIC);
    unsigned char viewport[FC_VIEW_BYTES];
    size_t count;
    assert(render_stored_window(&conversation, 0, viewport, sizeof(viewport), &count) == FC_OK);
    printf("replay_context\tfresh_process_filesystem_cache_unspecified\n");
    printf("replay_ms\t%.3f\nfirst_window_ms\t%.3f\nbytes\t%llu\ncrc\t%08x\n",
           (ready - began) * 1000, (clock_seconds(CLOCK_MONOTONIC) - began) * 1000,
           (unsigned long long)conversation.extents.committed, conversation.response_crc);
    assert(count == FC_VIEW_BYTES);
    conversation_close(&conversation);
    return 0;
}
/* Keep these stores for byte-for-byte sibling comparison. All callers use
   the branch renderer policy; provider split sizes do not change history. */
static int comparison_corpus(const char *root) {
    assert(mkdir(root, 0700) == 0 || errno == EEXIST);
    static const char *frames[] ← {
        "data: [START]\n\ndata: [DONE]\n\n",
        "data: [START]\n\ndata: {\"text\":\"one chunk\"}\n\ndata: [DONE]\n\n",
        "data: [START]\n\ndata: {\"text\":\"A\"}\n\ndata: {\"text\":\"\\u20ac\\ud83d\\ude42\"}\n\ndata: {\"text\":\"**bold**\\n```\\nx\\n```\\n\"}\n\ndata: [DONE]\n\n"
    };
    static const size_t splits[] ← {1, 2, 7, 257, 8192};
    for (size_t fixture ← 0; fixture < 3; fixture ← fixture + 1) {
        for (size_t split ← 0; split < sizeof(splits)÷sizeof(splits[0]); split ← split + 1) {
            char path[4096];
            int count ← snprintf(path, sizeof(path), "%s/fixture-%zu-split-%zu", root, fixture, splits[split]);
            assert(count > 0 && (size_t)count < sizeof(path));
            Conversation conversation;
            assert(conversation_open(&conversation, path) == FC_OK && conversation.phase == IDLE);
            assert(submit_text(&conversation, "same corpus", 11) == FC_OK);
            FixtureTransport transport;
            fixture_transport_open(&transport, &conversation);
            size_t position ← 0, length ← strlen(frames[fixture]);
            uint64_t visible ← 0;
            while (position < length) {
                size_t amount ← length-position < splits[split] ? length-position : splits[split];
                WriteResult offered ← fixture_transport_offer(&transport, frames[fixture]+position, amount);
                assert(offered.result == FC_OK && offered.consumed == amount);
                position ← position + offered.consumed;
                unsigned char window[FC_VIEW_BYTES];
                size_t shown;
                assert(render_stored_window(&conversation, visible, window, sizeof(window), &shown) == FC_OK);
                visible ← visible + shown;
            }
            assert(conversation.phase == COMPLETED);
            conversation_close(&conversation);
            assert(conversation_open(&conversation, path) == FC_OK && conversation.phase == COMPLETED);
            printf("corpus\tfixture=%zu\tsplit=%zu\tbytes=%llu\tevents=%llu\tcrc=%08x\treplay=completed\n",
                fixture, splits[split], (unsigned long long)conversation.extents.committed,
                (unsigned long long)conversation.sequence, conversation.response_crc);
            conversation_close(&conversation);
        }
    }
    return 0;
}

static void framing_cases(void) {
    static const char stream[] ←
        ": keepalive\r\n\r\ndata: [START]\r\n\r\ndata:\r\n\r\n"
        "data: {\"text\":\"A\\u20ac\\ud83d\\ude42\\n**bold**\\n```\\nx\\n```\\n\"}\r\n\r\n"
        "data: [DONE]\r\n\r\n";
    static const unsigned char expected[] ← "A\xe2\x82\xac\xf0\x9f\x99\x82\n**bold**\n```\nx\n```\n";
    for (size_t split ← 0; split < sizeof(stream); split ← split + 1) {
        Conversation conversation;
        char path[64];
        strcpy(path, "/tmp/fastchat-test-XXXXXX");
        assert(mkdtemp(path));
        assert(conversation_open(&conversation, path) == FC_OK);
        assert(submit_text(&conversation, "framing", 7) == FC_OK);
        FixtureTransport transport;
        fixture_transport_open(&transport, &conversation);
        WriteResult first ← fixture_transport_offer(&transport, stream, split);
        assert(first.result == FC_OK && first.consumed == split);
        WriteResult rest ← fixture_transport_offer(&transport, stream + split, sizeof(stream) - 1 - split);
        assert(rest.result == FC_OK && rest.consumed == sizeof(stream) - 1 - split);
        assert(transport.finished && conversation.phase == COMPLETED);
        expect_bytes(&conversation, expected, sizeof(expected) - 1);
        assert(transport.maximum_buffered <= FC_FRAME_BYTES);
        conversation_close(&conversation);
        remove_directory(path);
    }
    Conversation conversation;
    char path[64];
    fresh_conversation(&conversation, path);
    FixtureTransport transport;
    fixture_transport_open(&transport, &conversation);
    conversation.would_block ← 1;
    static const char frame[] ← "data: {\"text\":\"retained once\"}\n\n";
    WriteResult blocked ← fixture_transport_offer(&transport, frame, sizeof(frame) - 1);
    assert(blocked.result == FC_BACKPRESSURE && blocked.consumed == sizeof(frame) - 1);
    assert(transport.pending && conversation.extents.written == 0);
    conversation.would_block ← 0;
    WriteResult resumed ← fixture_transport_offer(&transport, "", 0);
    assert(resumed.result == FC_OK && !transport.pending);
    finish_conversation(&conversation);
    expect_bytes(&conversation, (const unsigned char *)"retained once", 13);
    conversation_close(&conversation);
    remove_directory(path);
    fresh_conversation(&conversation, path);
    fixture_transport_open(&transport, &conversation);
    assert(fixture_transport_offer(&transport, "data: {\"text\":\"unfinished", 25).result == FC_OK);
    assert(fixture_transport_lost(&transport) == FC_OK && conversation.phase == UNCERTAIN);
    assert(conversation.extents.committed == 0);
    conversation_close(&conversation);
    remove_directory(path);
    fresh_conversation(&conversation, path);
    fixture_transport_open(&transport, &conversation);
    static const char invalid[] ← "data: {\"text\":\"\\ud800x\"}\n\n";
    assert(fixture_transport_offer(&transport, invalid, sizeof(invalid) - 1).result == FC_INVALID_TEXT);
    assert(conversation.extents.written == 0 && conversation.phase != COMPLETED);
    conversation_close(&conversation);
    remove_directory(path);
    puts("PASS every SSE/JSON split, CRLF, keepalives, surrogate pair, Markdown/fence bytes, framed backpressure, truncated loss, malformed JSON rejection");
}

static void streaming_text_cases(void) {
    static const unsigned char text[] ← "A\xe2\x82\xac\xf0\x9f\x99\x82\n**bold**\n```\nx\n```\n";
    Conversation conversation;
    char path[64];
    fresh_conversation(&conversation, path);
    unsigned char shown[FC_VIEW_BYTES];
    size_t displayed ← 0;
    for (size_t byte ← 0; byte < sizeof(text) - 1; byte ← byte + 1) {
        feed_bytes(&conversation, text + byte, 1);
        /* Deliberately force a durability boundary inside every code point.
           This is a hostile test, not the production batching policy. */
        assert(commit_stored_prefix(&conversation) == FC_OK);
        size_t count;
        assert(read_response_window(&conversation, displayed, 1, shown, sizeof(shown), &count) == FC_OK);
        int valid;
        assert(complete_utf8_prefix(shown, count, &valid) == count && valid);
        assert(!memcmp(shown, text + displayed, count));
        displayed ← displayed + count;
        assert(displayed <= conversation.extents.committed);
    }
    assert(displayed == sizeof(text) - 1);
    finish_conversation(&conversation);
    expect_bytes(&conversation, text, sizeof(text) - 1);
    conversation_close(&conversation);
    remove_directory(path);
    puts("PASS streaming stored prefixes with incomplete UTF-8 withheld, tiny chunks, delimiters/fences preserved");
}

static void lua_policy_cases(void) {
    int expected_renderer ← renderer_follows_prefixes();
    assert(expected_renderer == 0 || expected_renderer == 1);
    FixtureScenario scenario;
    assert(policy_fixture_scenario(":long", 5, 0, &scenario) == FC_OK && scenario == FIXTURE_LONG);
    assert(policy_fixture_scenario(":lost", 5, 0, &scenario) == FC_OK && scenario == FIXTURE_LOST);
    assert(policy_fixture_scenario(":lost", 5, 1, &scenario) == FC_OK && scenario == FIXTURE_SHORT);
    assert(policy_fixture_scenario(":fail", 5, 0, &scenario) == FC_OK && scenario == FIXTURE_FAILED);
    assert(policy_fixture_scenario("a normal message", 16, 0, &scenario) == FC_OK && scenario == FIXTURE_SHORT);
    ComposerAction action;
    for (Phase phase ← IDLE; phase <= FAILED; phase ← phase + 1) {
        assert(policy_composer_action(phase, 1, &action) == FC_OK && action == POLICY_CANCEL);
        assert(policy_composer_action(phase, 0, &action) == FC_OK);
        assert(action == (phase == UNCERTAIN ? POLICY_RETRY :
            phase == IDLE || phase == COMPLETED || phase == CANCELLED || phase == FAILED ? POLICY_SUBMIT : POLICY_WAIT));
        int due;
        assert(policy_barrier_due(phase, 199999999u, 1, &due) == FC_OK && !due);
        assert(policy_barrier_due(phase, 200000000u, 1, &due) == FC_OK);
        assert(due == (phase == GENERATING || phase == CANCEL_PENDING));
        assert(policy_barrier_due(phase, UINT64_MAX, 0, &due) == FC_OK && !due);
    }
    Conversation conversation;
    char path[64];
    strcpy(path, "/tmp/fastchat-test-XXXXXX");
    assert(mkdtemp(path) && conversation_open(&conversation, path) == FC_OK);
    assert(submit_text(&conversation, "Lua fixture", 11) == FC_OK);
    FixtureTransport transport;
    fixture_transport_open(&transport, &conversation);
    for (unsigned step ← 0; step <= 4; step ← step + 1) {
        FixturePlan plan;
        assert(policy_fixture_frame(step, 0, &plan) == FC_OK && plan.terminal == (step == 4));
        /* Each actual policy frame is deliberately split to one-byte offers. */
        for (size_t position ← 0; position < plan.length; position ← position + 1) {
            WriteResult offered ← fixture_transport_offer(&transport, plan.bytes + position, 1);
            assert(offered.result == FC_OK && offered.consumed == 1);
        }
    }
    static const unsigned char expected[] ←
        "A local response, stored before presentation.\n\n"
        "UTF-8: \xe2\x82\xac \xf0\x9f\x99\x82. Markdown is plain readable text:\n"
        "**disk authority**\n```text\nbounded windows\n```\n";
    assert(conversation.phase == COMPLETED);
    expect_bytes(&conversation, expected, sizeof(expected)-1);
    conversation_close(&conversation);
    remove_directory(path);
    for (FixtureScenario outcome ← FIXTURE_LOST; outcome <= FIXTURE_FAILED; outcome ← outcome + 1) {
        strcpy(path, "/tmp/fastchat-test-XXXXXX");
        assert(mkdtemp(path) && conversation_open(&conversation, path) == FC_OK);
        assert(submit_text(&conversation, "terminal fixture", 16) == FC_OK);
        fixture_transport_open(&transport, &conversation);
        for (unsigned step ← 0; step <= 4; step ← step + 1) {
            FixturePlan plan;
            assert(policy_fixture_frame(step, outcome, &plan) == FC_OK);
            WriteResult offered ← fixture_transport_offer(&transport, plan.bytes, plan.length);
            assert(offered.result == FC_OK && offered.consumed == plan.length);
        }
        assert(conversation.phase == (outcome == FIXTURE_LOST ? UNCERTAIN : FAILED));
        conversation_close(&conversation);
        assert(conversation_open(&conversation, path) == FC_OK);
        assert(conversation.phase == (outcome == FIXTURE_LOST ? UNCERTAIN : FAILED));
        conversation_close(&conversation);
        remove_directory(path);
    }
    for (unsigned step ← 0; step <= 2049; step ← step + 1) {
        FixturePlan plan;
        assert(policy_fixture_frame(step, 1, &plan) == FC_OK && plan.length <= FC_POLICY_FRAME_BYTES);
        assert(plan.terminal == (step == 2049));
        if (step > 0 && step < 2049) assert(plan.length == 4096 + 19);
    }
    printf("PASS actual Icky Lua composition, composer states, batched barriers, completion/loss/failure fixtures; policy_heap_peak=%zu limit=%u\n",
        policy_memory_peak(), FC_POLICY_BYTES);
    assert(policy_memory_peak() <= FC_POLICY_BYTES);
    assert(policy_load_source("local unfinished ←", strlen("local unfinished ←")) == FC_POLICY_ERROR);
    assert(renderer_follows_prefixes() == -1); /* no automatic fallback */
    policy_close();
    assert(policy_open() == FC_OK && renderer_follows_prefixes() == expected_renderer);
    const char *loop ← "while true do end";
    assert(policy_load_source(loop, strlen(loop)) == FC_POLICY_ERROR);
    policy_close();
    unsigned char oversized[FC_POLICY_BYTES];
    memset(oversized, 'a', sizeof(oversized));
    memcpy(oversized, "return \"", 8);
    oversized[sizeof(oversized)-1] ← '"';
    assert(policy_load_source(oversized, sizeof(oversized)) == FC_POLICY_ERROR);
    assert(policy_memory_denials() && policy_memory_peak() <= FC_POLICY_BYTES);
    policy_close();
    assert(policy_open() == FC_OK && renderer_follows_prefixes() == expected_renderer);
    FixturePlan invalid;
    assert(policy_fixture_frame(2050, 1, &invalid) == FC_POLICY_ERROR);
    assert(renderer_follows_prefixes() == -1);
    policy_close();
    assert(policy_open() == FC_OK && renderer_follows_prefixes() == expected_renderer);
    puts("PASS malformed policy, instruction/heap bounds and invalid result fail closed; explicit reinitialization");
}

static void giant_framed_offer_case(void) {
    Conversation conversation;
    char path[64];
    strcpy(path, "/tmp/fastchat-test-XXXXXX");
    assert(mkdtemp(path) && conversation_open(&conversation, path) == FC_OK);
    assert(submit_text(&conversation, "giant wire offer", 16) == FC_OK);
    FixtureTransport transport;
    fixture_transport_open(&transport, &conversation);
    /* Provider-owned test input. The adapter never copies this entire offer. */
    size_t capacity ← 256 * (4096 + 19) + 64;
    unsigned char *wire ← malloc(capacity);
    assert(wire);
    size_t length ← 0;
    for (unsigned step ← 0; step <= 257; step ← step + 1) {
        FixturePlan plan;
        assert(policy_fixture_frame(step == 257 ? 2049 : step, 1, &plan) == FC_OK);
        assert(plan.length <= capacity - length);
        memcpy(wire + length, plan.bytes, plan.length);
        length ← length + plan.length;
    }
    WriteResult offered ← fixture_transport_offer(&transport, wire, length);
    assert(offered.result == FC_OK && offered.consumed == length && conversation.phase == COMPLETED);
    assert(conversation.extents.committed == 256 * FC_WRITE_BYTES);
    assert(transport.maximum_buffered <= 2 * FC_FRAME_BYTES);
    printf("PASS giant framed input offer=%zu logical_bytes=%llu active_framing_peak=%zu fixed_framing_capacity=%u renderer_queue_bytes=0\n",
        length, (unsigned long long)conversation.extents.committed, transport.maximum_buffered, 2 * FC_FRAME_BYTES);
    unsigned char window[FC_VIEW_BYTES];
    uint64_t offset ← 0;
    while (offset < conversation.extents.committed) {
        size_t count;
        assert(render_stored_window(&conversation, offset, window, sizeof(window), &count) == FC_OK && count);
        for (size_t index ← 0; index < count; index ← index + 1) assert(window[index] == 'a');
        offset ← offset + count;
    }
    free(wire);
    conversation_close(&conversation);
    remove_directory(path);
    fresh_conversation(&conversation, path);
    fixture_transport_open(&transport, &conversation);
    unsigned char oversized[FC_FRAME_BYTES + 100];
    memset(oversized, 'a', sizeof(oversized));
    memcpy(oversized, "data: {\"text\":\"", 15);
    assert(fixture_transport_offer(&transport, oversized, sizeof(oversized)).result == FC_INVALID_TEXT);
    assert(conversation.extents.written == 0 && conversation.phase != COMPLETED);
    conversation_close(&conversation);
    remove_directory(path);
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "replay") == 0) return fresh_process_replay(argv[2]);
    if (argc == 3 && strcmp(argv[1], "corpus") == 0) return comparison_corpus(argv[2]);
    if (argc == 4 && strcmp(argv[1], "benchmark") == 0)
        return benchmark_response(argv[2], argv[3]);

    lua_policy_cases();
    giant_framed_offer_case();
    prefix_visibility_case();
    response_cases();
    arena_reuse_case();
    arena_boundary_cases();
    replay_contract_cases();
    cancellation_cases();
    interrupted_cases();
    process_death_case();
    journal_cases();
    bounded_cases();
    ram_control_case();
    framing_cases();
    streaming_text_cases();
    puts("PASS C host storage/transport core; Android presentation is a separate gate");
    return 0;
}
