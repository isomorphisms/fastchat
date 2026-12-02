#define _GNU_SOURCE
#include "import_worker.h"
#include "settings.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void wait_tick(void) {
    const struct timespec interval ← {0, 1000000};
    nanosleep(&interval, NULL);
}

static ImportWorkerResult wait_result(ImportWorker *worker, uint64_t generation) {
    assert(generation);
    for (int attempt ← 0; attempt < 5000; attempt++) {
        ImportWorkerResult report;
        if (poll_import_worker(worker, &report)) {
            assert(report.generation == generation);
            return report;
        }
        wait_tick();
    }
    assert(!"import worker result timed out");
    return (ImportWorkerResult){0};
}

static void wait_saved(ImportWorker *worker, uint64_t expected) {
    for (int attempt ← 0; attempt < 5000; attempt++) {
        uint64_t generation;
        ImportReadingResult result;
        if (poll_import_worker_persistence(worker, &generation, &result) && generation == expected) {
            assert(result == IMPORT_READING_OK);
            return;
        }
        wait_tick();
    }
    assert(!"import cursor save timed out");
}

static void selected(ImportWorkerResult report, const char *message, uint64_t offset) {
    assert(report.mode == IMPORT_ROUTE_IMPORTED && report.result == IMPORT_READING_OK && report.has_view);
    assert(!strcmp(report.view.cursor.message, message) && report.view.cursor.offset == offset);
}

static void make_path(char *out, size_t capacity, const char *parent, const char *name) {
    int length ← snprintf(out, capacity, "%s/%s", parent, name);
    assert(length > 0 && (size_t)length < capacity);
}

/* A digest-shaped name can appear without a readable snapshot. Browsing it
   must leave the live route untouched and allow the next choice. */
static void unavailable_middle(const char *directory, const char *store) {
    assert(mkdir(store, 0700) == 0);
    int parent ← open(store, O_RDONLY | O_DIRECTORY);
    assert(parent >= 0);
    char digests[3][65];
    for (unsigned i ← 0; i < 3; i++) {
        memset(digests[i], '1' + i, 64);
        digests[i][64] ← 0;
        assert(symlinkat("unavailable", parent, digests[i]) == 0);
    }
    ImportWorker *worker ← start_import_worker(directory, store);
    assert(worker && wait_result(worker, 1).mode == IMPORT_ROUTE_LIVE);
    ImportWorkerResult report ← wait_result(worker, import_worker_browse(worker, digests[0], 0));
    assert(report.mode == IMPORT_ROUTE_LIVE && report.choice && !strcmp(report.digest, digests[1]));
    assert(report.result == IMPORT_READING_INVALID && report.previous_choice && report.next_choice);
    assert(!accept_import_worker(worker, report.generation));
    report ← wait_result(worker, import_worker_open(worker, digests[1]));
    assert(report.mode == IMPORT_ROUTE_LIVE && !report.has_view && report.result == IMPORT_READING_INVALID);
    report ← wait_result(worker, import_worker_browse(worker, digests[1], 0));
    assert(report.choice && !strcmp(report.digest, digests[2]) && report.previous_choice && !report.next_choice);
    ImportRoute stored;
    assert(load_import_route(directory, &stored) == IMPORT_READING_OK && stored.mode == IMPORT_ROUTE_LIVE);
    stop_import_worker(worker);
    for (unsigned i ← 0; i < 3; i++) assert(unlinkat(parent, digests[i], 0) == 0);
    assert(close(parent) == 0 && rmdir(store) == 0);
}

/* Simulate an upgrade with only the legacy active A route, before startup's
   displayed page has been acknowledged. B must not consume A's cursor. */
static void switch_positions(ImportWorker *worker, const char *directory, const char *a, const char *b) {
    ImportRoute position_a, position_b, active;
    assert(load_import_position(directory, a, &position_a) == IMPORT_READING_END);
    assert(load_import_position(directory, b, &position_b) == IMPORT_READING_END);
    char pending_name[80], pending[4096];
    snprintf(pending_name, sizeof(pending_name), ".%s.pending", a);
    make_path(pending, sizeof(pending), directory, pending_name);
    assert(mkfifo(pending, 0600) == 0);
    ImportWorkerResult report ← wait_result(worker, import_worker_open(worker, b));
    assert(report.result == IMPORT_READING_IO && report.keep_view);
    assert(load_import_route(directory, &active) == IMPORT_READING_OK && !strcmp(active.digest, a));
    assert(unlink(pending) == 0);
    report ← wait_result(worker, import_worker_open(worker, b));
    selected(report, "lead", 0);
    assert(!strcmp(report.digest, b));
    assert(accept_import_worker(worker, report.generation));
    report ← wait_result(worker, import_worker_move(worker, IMPORT_VIEW_NEXT_EXCHANGE));
    selected(report, "first-prompt", 0);
    assert(accept_import_worker(worker, report.generation));
    report ← wait_result(worker, import_worker_move(worker, IMPORT_VIEW_NEXT_MESSAGE));
    selected(report, "question", 0);
    uint64_t unaccepted ← report.generation;
    report ← wait_result(worker, import_worker_open(worker, a));
    assert(!accept_import_worker(worker, unaccepted));
    selected(report, "reply-long", IMPORT_PAGE_STRIDE);
    assert(!strcmp(report.digest, a));
    assert(load_import_position(directory, a, &position_a) == IMPORT_READING_OK);
    assert(load_import_position(directory, b, &position_b) == IMPORT_READING_OK);
    assert(!strcmp(position_b.cursor.message, "first-prompt"));
    unsigned char wrong[IMPORT_CURSOR_BYTES];
    size_t size;
    assert(encode_imported_cursor(&position_a.cursor, wrong, sizeof(wrong), &size));
    assert(private_file_write(directory, b, wrong, size) == FC_OK);
    report ← wait_result(worker, import_worker_open(worker, b));
    assert(report.result == IMPORT_READING_INVALID && report.keep_view);
    assert(load_import_route(directory, &active) == IMPORT_READING_OK && same_import_route(&active, &position_a));
    ImportedReadingCursor out_of_range ← position_b.cursor;
    out_of_range.offset ← IMPORT_PAGE_STRIDE;
    assert(save_import_position(directory, &out_of_range) == IMPORT_READING_OK);
    report ← wait_result(worker, import_worker_open(worker, b));
    assert(report.result == IMPORT_READING_INVALID && report.keep_view);
    assert(load_import_route(directory, &active) == IMPORT_READING_OK && same_import_route(&active, &position_a));
    assert(save_import_position(directory, &position_b.cursor) == IMPORT_READING_OK);
    report ← wait_result(worker, import_worker_open(worker, b));
    selected(report, "first-prompt", 0);
    report ← wait_result(worker, import_worker_open(worker, a));
    selected(report, "reply-long", IMPORT_PAGE_STRIDE);
    puts("PASS legacy cursor, A/B/A restore, unaccepted move, failed checkpoint, foreign and out-of-range cursor");
}

int main(int argc, char **argv) {
    if (argc != 5) {
        fputs("usage: import-worker-test TWO-STORE ONE-STORE ADMITTED-DIGEST SCRATCH\n", stderr);
        return 2;
    }
    const char *digest ← argv[3];
    char root[4096], directory[4096], route_path[4096], missing[4096], pending[4096];
    make_path(root, sizeof(root), argv[4], "fastchat-worker-XXXXXX");
    assert(mkdtemp(root));
    make_path(directory, sizeof(directory), root, "imported-reading");
    make_path(missing, sizeof(missing), root, "missing-imports");
    make_path(route_path, sizeof(route_path), directory, "imported-route");
    make_path(pending, sizeof(pending), directory, ".imported-route.pending");

    ImportWorker *worker ← start_import_worker(directory, missing);
    assert(worker);
    ImportWorkerResult report ← wait_result(worker, 1);
    assert(report.mode == IMPORT_ROUTE_LIVE && report.result == IMPORT_READING_OK && !report.has_view);
    struct stat state;
    assert(stat(directory, &state) == 0 && (state.st_mode & 0777) == 0700);
    report ← wait_result(worker, import_worker_open_available(worker));
    assert(report.mode == IMPORT_ROUTE_LIVE && report.result == IMPORT_READING_END);
    assert(lstat(route_path, &state) < 0);
    stop_import_worker(worker);

    unavailable_middle(directory, missing);
    worker ← start_import_worker(directory, argv[1]);
    assert(worker && wait_result(worker, 1).mode == IMPORT_ROUTE_LIVE);
    report ← wait_result(worker, import_worker_open_available(worker));
    assert(report.mode == IMPORT_ROUTE_LIVE && report.choice && report.result == IMPORT_READING_OK);
    assert(!report.previous_choice && report.next_choice);
    assert(!report.has_view && !accept_import_worker(worker, report.generation));
    char first[65], second[65];
    strcpy(first, report.digest);
    assert(!import_worker_browse(worker, "../", 0));
    report ← wait_result(worker, import_worker_browse(worker, first, 0));
    assert(report.mode == IMPORT_ROUTE_LIVE && report.choice && report.result == IMPORT_READING_OK);
    assert(report.previous_choice && !report.next_choice && strcmp(first, report.digest) < 0);
    strcpy(second, report.digest);
    assert(!strcmp(digest, first) || !strcmp(digest, second));
    report ← wait_result(worker, import_worker_browse(worker, second, 1));
    assert(report.choice && !strcmp(first, report.digest));
    assert(lstat(route_path, &state) < 0);
    report ← wait_result(worker, import_worker_open(worker, first));
    selected(report, "lead", 0);
    assert(!strcmp(report.digest, first));
    report ← wait_result(worker, import_worker_open(worker, second));
    selected(report, "lead", 0);
    assert(!strcmp(report.digest, second));
    report ← wait_result(worker, import_worker_open(worker, digest));
    selected(report, "lead", 0);
    ImportRoute persisted;
    assert(load_import_route(directory, &persisted) == IMPORT_READING_OK
        && persisted.mode == IMPORT_ROUTE_IMPORTED && !persisted.has_cursor && !strcmp(persisted.digest, digest));
    assert(!import_worker_move(worker, IMPORT_VIEW_NEXT_MESSAGE));
    assert(!accept_import_worker(worker, report.generation - 1));
    assert(accept_import_worker(worker, report.generation));
    wait_saved(worker, report.generation);
    assert(!accept_import_worker(worker, report.generation));

    uint64_t stale ← import_worker_move(worker, IMPORT_VIEW_PREVIOUS_MESSAGE);
    assert(stale);
    uint64_t fresh ← import_worker_move(worker, IMPORT_VIEW_NEXT_EXCHANGE);
    assert(fresh > stale && !accept_import_worker(worker, stale));
    report ← wait_result(worker, fresh);
    selected(report, "first-prompt", 0);
    assert(accept_import_worker(worker, fresh));
    report ← wait_result(worker, import_worker_move(worker, IMPORT_VIEW_NEXT_MESSAGE));
    selected(report, "question", 0);
    assert(accept_import_worker(worker, report.generation));
    report ← wait_result(worker, import_worker_move(worker, IMPORT_VIEW_NEXT_MESSAGE));
    selected(report, "reply-long", 0);
    assert(accept_import_worker(worker, report.generation));
    report ← wait_result(worker, import_worker_move(worker, IMPORT_VIEW_NEXT_PAGE));
    selected(report, "reply-long", IMPORT_PAGE_STRIDE);
    assert(accept_import_worker(worker, report.generation));
    stop_import_worker(worker);

    /* A replacement worker starts immediately. Accepted state must drain
       before it decides which route and exact byte position to restore. */
    worker ← start_import_worker(directory, argv[1]);
    assert(worker);
    report ← wait_result(worker, 1);
    selected(report, "reply-long", IMPORT_PAGE_STRIDE);
    const char *other ← strcmp(first, digest) ? first : second;
    switch_positions(worker, directory, digest, other);
    stop_import_worker(worker);
    worker ← start_import_worker(directory, argv[1]);
    assert(worker);
    report ← wait_result(worker, 1);
    selected(report, "reply-long", IMPORT_PAGE_STRIDE);
    assert(accept_import_worker(worker, report.generation));
    wait_saved(worker, report.generation);
    assert(mkfifo(pending, 0600) == 0);
    report ← wait_result(worker, import_worker_live(worker));
    assert(report.mode == IMPORT_ROUTE_IMPORTED && report.result == IMPORT_READING_IO && report.keep_view);
    assert(load_import_route(directory, &persisted) == IMPORT_READING_OK && persisted.has_cursor
        && persisted.cursor.offset == IMPORT_PAGE_STRIDE);
    assert(unlink(pending) == 0);
    report ← wait_result(worker, import_worker_live(worker));
    assert(report.mode == IMPORT_ROUTE_LIVE && report.result == IMPORT_READING_OK);
    assert(load_import_route(directory, &persisted) == IMPORT_READING_OK && persisted.mode == IMPORT_ROUTE_LIVE);
    stop_import_worker(worker);
    puts("PASS route authority, preview-only selection across snapshots, missing store, accepted generation, async drain, restore and explicit atomic live");

    worker ← start_import_worker(directory, argv[2]);
    assert(worker && wait_result(worker, 1).mode == IMPORT_ROUTE_LIVE);
    report ← wait_result(worker, import_worker_open_available(worker));
    selected(report, "reply-long", IMPORT_PAGE_STRIDE);
    assert(!strcmp(report.digest, digest));
    stop_import_worker(worker);
    assert(private_file_write(directory, "imported-route", NULL, 0) == FC_OK);
    worker ← start_import_worker(directory, argv[2]);
    assert(worker);
    report ← wait_result(worker, 1);
    assert(report.mode == IMPORT_ROUTE_RECOVERY && report.result == IMPORT_READING_INVALID);
    assert(!import_worker_move(worker, IMPORT_VIEW_NEXT_MESSAGE));
    assert(!accept_import_worker(worker, report.generation));
    report ← wait_result(worker, import_worker_live(worker));
    assert(report.mode == IMPORT_ROUTE_LIVE && report.result == IMPORT_READING_OK);
    stop_import_worker(worker);
    int parent ← open(directory, O_RDONLY | O_DIRECTORY);
    assert(parent >= 0 && unlinkat(parent, first, 0) == 0 && unlinkat(parent, second, 0) == 0 && close(parent) == 0);
    assert(unlink(route_path) == 0 && rmdir(directory) == 0 && rmdir(root) == 0);
    puts("PASS unique available snapshot and malformed startup stays in explicit recovery");
    return 0;
}
