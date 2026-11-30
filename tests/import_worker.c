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

    worker ← start_import_worker(directory, argv[1]);
    assert(worker && wait_result(worker, 1).mode == IMPORT_ROUTE_LIVE);
    report ← wait_result(worker, import_worker_open_available(worker));
    assert(report.mode == IMPORT_ROUTE_LIVE && report.result == IMPORT_READING_INVALID);
    assert(lstat(route_path, &state) < 0);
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
    puts("PASS route authority, ambiguous/missing store, accepted generation, async drain, restore and explicit atomic live");

    worker ← start_import_worker(directory, argv[2]);
    assert(worker && wait_result(worker, 1).mode == IMPORT_ROUTE_LIVE);
    report ← wait_result(worker, import_worker_open_available(worker));
    selected(report, "lead", 0);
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
    assert(unlink(route_path) == 0 && rmdir(directory) == 0 && rmdir(root) == 0);
    puts("PASS unique available snapshot and malformed startup stays in explicit recovery");
    return 0;
}
