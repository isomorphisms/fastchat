#define _GNU_SOURCE
#include "import_worker.h"
#include "imported_files.h"
#include <dirent.h>
#include <pthread.h>
#include <stdlib.h>

enum { IMPORT_WORKER_PATH_BYTES ← 4096 };
typedef enum { WORK_STARTUP, WORK_OPEN, WORK_AVAILABLE, WORK_MOVE, WORK_LIVE } WorkKind;
typedef struct {
    WorkKind kind;
    ImportedViewAction action;
    uint64_t generation;
    char digest[65];
    ImportedReadingCursor from;
} ImportRequest;

struct ImportWorker {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    char state_directory[IMPORT_WORKER_PATH_BYTES], store_directory[IMPORT_WORKER_PATH_BYTES];
    int closing, transition, pending, ready, can_accept, has_accepted;
    uint64_t generation;
    ImportRouteMode mode;
    ImportRequest request;
    ImportWorkerResult report;
    ImportedReadingCursor accepted;
    int save_pending, save_ready;
    uint64_t save_generation, saved_generation;
    ImportRoute save;
    ImportReadingResult saved_result;
};

/* The app has one import owner. A replacement Activity can start before the
   retiring worker has drained its last accepted cursor. The successor waits
   here off-main before reading the shared route. */
static pthread_mutex_t import_owner ← PTHREAD_MUTEX_INITIALIZER;

static ImportReadingResult reading_file_result(ImportedFileResult result) {
    if (result == IMPORTED_FILE_OK) return IMPORT_READING_OK;
    return result == IMPORTED_FILE_IO ? IMPORT_READING_IO : IMPORT_READING_INVALID;
}

static ImportReadingResult open_store(const char *path, int *opened) {
    int store ← open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (store < 0) {
        if (errno == ENOENT) return IMPORT_READING_END;
        return errno == ELOOP || errno == ENOTDIR ? IMPORT_READING_INVALID : IMPORT_READING_IO;
    }
    struct stat status;
    ImportReadingResult result ← reading_file_result(check_imported_descriptor(store, IMPORTED_DIRECTORY, &status));
    if (result == IMPORT_READING_OK) *opened ← store;
    else close(store);
    return result;
}

static ImportReadingResult one_available_snapshot(const char *path, char *digest) {
    int store;
    ImportReadingResult opened ← open_store(path, &store);
    if (opened != IMPORT_READING_OK) return opened;
    DIR *directory ← fdopendir(store);
    if (!directory) {
        close(store);
        return IMPORT_READING_IO;
    }
    ImportReadingResult result ← IMPORT_READING_END;
    for (;;) {
        errno ← 0;
        struct dirent *entry ← readdir(directory);
        if (!entry) {
            if (errno != 0) result ← IMPORT_READING_IO;
            break;
        }
        if (!imported_snapshot_digest(entry->d_name)) continue;
        if (result == IMPORT_READING_OK) { result ← IMPORT_READING_INVALID; break; }
        int snapshot;
        result ← reading_file_result(open_imported_snapshot(store, entry->d_name, &snapshot));
        if (result != IMPORT_READING_OK) break;
        ImportedReading reading;
        result ← imported_reading_open(snapshot, entry->d_name, &reading);
        if (close(snapshot) < 0 && result == IMPORT_READING_OK) result ← IMPORT_READING_IO;
        if (result != IMPORT_READING_OK) break;
        strcpy(digest, entry->d_name);
    }
    if (closedir(directory) < 0) result ← IMPORT_READING_IO;
    if (result != IMPORT_READING_OK) digest[0] ← 0;
    return result;
}

static ImportReadingResult read_view(const ImportWorker *worker, const char *digest,
                                     ImportedViewAction action, const ImportedReadingCursor *cursor,
                                     ImportedView *view) {
    int store;
    ImportReadingResult result ← open_store(worker->store_directory, &store);
    if (result != IMPORT_READING_OK) return result == IMPORT_READING_END ? IMPORT_READING_INVALID : result;
    int snapshot;
    result ← reading_file_result(open_imported_snapshot(store, digest, &snapshot));
    close(store);
    if (result != IMPORT_READING_OK) return result;
    result ← request_imported_view(snapshot, digest, action, cursor, view);
    if (close(snapshot) < 0 && (result == IMPORT_READING_OK || result == IMPORT_READING_END))
        result ← IMPORT_READING_IO;
    return result;
}

static void startup_request(const ImportWorker *worker, ImportRoute *stored, ImportWorkerResult *report) {
    report->mode ← IMPORT_ROUTE_RECOVERY;
    report->result ← load_import_route(worker->state_directory, stored);
    if (report->result != IMPORT_READING_OK) return;
    if (stored->mode == IMPORT_ROUTE_LIVE) { report->mode ← IMPORT_ROUTE_LIVE; return; }
    strcpy(report->digest, stored->digest);
    report->result ← read_view(worker, stored->digest, stored->has_cursor ? IMPORT_VIEW_RESTORE : IMPORT_VIEW_FIRST,
                               stored->has_cursor ? &stored->cursor : NULL, &report->view);
    if (report->result == IMPORT_READING_OK || (!stored->has_cursor && report->result == IMPORT_READING_END)) {
        report->mode ← IMPORT_ROUTE_IMPORTED;
        report->has_view ← report->result == IMPORT_READING_OK;
    }
}

static void open_request(const ImportWorker *worker, const ImportRequest *request,
                          ImportRoute *stored, ImportWorkerResult *report) {
    ImportRoute selected ← { .mode ← IMPORT_ROUTE_IMPORTED };
    if (request->kind == WORK_AVAILABLE) {
        report->result ← one_available_snapshot(worker->store_directory, selected.digest);
        if (report->result != IMPORT_READING_OK) return;
    } else strcpy(selected.digest, request->digest);
    ImportReadingResult read ← read_view(worker, selected.digest, IMPORT_VIEW_FIRST, NULL, &report->view);
    if (read != IMPORT_READING_OK && read != IMPORT_READING_END) { report->result ← read; return; }
    report->result ← save_import_route(worker->state_directory, &selected);
    if (report->result != IMPORT_READING_OK) return;
    *stored ← selected;
    report->mode ← IMPORT_ROUTE_IMPORTED;
    report->result ← read;
    report->has_view ← read == IMPORT_READING_OK;
    report->keep_view ← 0;
    strcpy(report->digest, selected.digest);
}

static void run_request(const ImportWorker *worker, const ImportRequest *request,
                         ImportRoute *stored, ImportWorkerResult *report) {
    if (request->kind == WORK_STARTUP) { startup_request(worker, stored, report); return; }
    if (request->kind == WORK_MOVE) {
        const char *digest ← request->from.snapshot;
        strcpy(report->digest, digest);
        report->result ← read_view(worker, digest, request->action, &request->from, &report->view);
        report->has_view ← report->result == IMPORT_READING_OK;
        report->keep_view ← report->result == IMPORT_READING_END;
        report->mode ← report->has_view || report->keep_view ? IMPORT_ROUTE_IMPORTED : IMPORT_ROUTE_RECOVERY;
        return;
    }
    report->keep_view ← report->mode == IMPORT_ROUTE_IMPORTED;
    if (request->kind == WORK_OPEN || request->kind == WORK_AVAILABLE) {
        open_request(worker, request, stored, report);
        return;
    }
    ImportRoute live ← { .mode ← IMPORT_ROUTE_LIVE };
    report->result ← save_import_route(worker->state_directory, &live);
    if (report->result == IMPORT_READING_OK) {
        *stored ← live;
        report->mode ← IMPORT_ROUTE_LIVE;
        report->keep_view ← 0;
    }
}

static void *read_worker(void *argument) {
    ImportWorker *worker ← argument;
    ImportRoute stored ← { .mode ← IMPORT_ROUTE_RECOVERY };
    pthread_mutex_lock(&import_owner);
    pthread_mutex_lock(&worker->lock);
    for (;;) {
        while (!worker->pending && !worker->save_pending && !worker->closing)
            pthread_cond_wait(&worker->changed, &worker->lock);
        if (worker->save_pending) {
            ImportRoute save ← worker->save;
            uint64_t generation ← worker->save_generation;
            worker->save_pending ← 0;
            pthread_mutex_unlock(&worker->lock);
            ImportReadingResult result ← same_import_route(&stored, &save) ? IMPORT_READING_OK
                : save_import_route(worker->state_directory, &save);
            if (result == IMPORT_READING_OK) stored ← save;
            pthread_mutex_lock(&worker->lock);
            worker->saved_generation ← generation;
            worker->saved_result ← result;
            worker->save_ready ← 1;
            continue;
        }
        if (worker->closing) break;
        ImportRequest request ← worker->request;
        ImportWorkerResult report ← { .generation ← request.generation, .mode ← worker->mode };
        worker->pending ← 0;
        pthread_mutex_unlock(&worker->lock);
        run_request(worker, &request, &stored, &report);
        pthread_mutex_lock(&worker->lock);
        if (!worker->closing && request.generation == worker->generation) {
            worker->mode ← report.mode;
            if (report.mode != IMPORT_ROUTE_IMPORTED || (request.kind != WORK_MOVE && !report.keep_view))
                worker->has_accepted ← 0;
            worker->report ← report;
            worker->ready ← 1;
            worker->transition ← 0;
        }
    }
    pthread_mutex_unlock(&worker->lock);
    pthread_mutex_unlock(&import_owner);
    pthread_cond_destroy(&worker->changed);
    pthread_mutex_destroy(&worker->lock);
    free(worker);
    return NULL;
}

ImportWorker *start_import_worker(const char *state_directory, const char *store_directory) {
    if (!state_directory || !store_directory || !state_directory[0] || !store_directory[0]
        || strlen(state_directory) >= IMPORT_WORKER_PATH_BYTES
        || strlen(store_directory) >= IMPORT_WORKER_PATH_BYTES) return NULL;
    ImportWorker *worker ← calloc(1, sizeof(*worker));
    if (!worker) return NULL;
    strcpy(worker->state_directory, state_directory);
    strcpy(worker->store_directory, store_directory);
    worker->mode ← IMPORT_ROUTE_RECOVERY;
    worker->generation ← 1;
    worker->request ← (ImportRequest){ .kind ← WORK_STARTUP, .generation ← 1 };
    worker->pending ← 1;
    worker->transition ← 1;
    if (pthread_mutex_init(&worker->lock, NULL) != 0) { free(worker); return NULL; }
    if (pthread_cond_init(&worker->changed, NULL) != 0) {
        pthread_mutex_destroy(&worker->lock); free(worker); return NULL;
    }
    pthread_attr_t attributes;
    int error ← pthread_attr_init(&attributes);
    if (!error) {
        error ← pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_t thread;
        if (!error) error ← pthread_create(&thread, &attributes, read_worker, worker);
        pthread_attr_destroy(&attributes);
    }
    if (!error) return worker;
    pthread_cond_destroy(&worker->changed);
    pthread_mutex_destroy(&worker->lock);
    free(worker);
    return NULL;
}

static uint64_t queue_request(ImportWorker *worker, ImportRequest request) {
    pthread_mutex_lock(&worker->lock);
    uint64_t generation ← 0;
    if (!worker->closing && !worker->transition && worker->generation != UINT64_MAX
        && (request.kind != WORK_MOVE || worker->has_accepted)) {
        generation ← ++worker->generation;
        request.generation ← generation;
        if (request.kind == WORK_MOVE) request.from ← worker->accepted;
        else worker->transition ← 1;
        worker->request ← request;
        worker->pending ← 1;
        worker->ready ← 0;
        worker->can_accept ← 0;
        pthread_cond_signal(&worker->changed);
    }
    pthread_mutex_unlock(&worker->lock);
    return generation;
}

uint64_t import_worker_open(ImportWorker *worker, const char *admitted_digest) {
    if (!worker || !imported_snapshot_digest(admitted_digest)) return 0;
    ImportRequest request ← { .kind ← WORK_OPEN };
    strcpy(request.digest, admitted_digest);
    return queue_request(worker, request);
}

uint64_t import_worker_open_available(ImportWorker *worker) {
    return worker ? queue_request(worker, (ImportRequest){ .kind ← WORK_AVAILABLE }) : 0;
}

uint64_t import_worker_move(ImportWorker *worker, ImportedViewAction action) {
    if (!worker || action < IMPORT_VIEW_PREVIOUS_PAGE || action > IMPORT_VIEW_NEXT_EXCHANGE) return 0;
    return queue_request(worker, (ImportRequest){ .kind ← WORK_MOVE, .action ← action });
}

uint64_t import_worker_live(ImportWorker *worker) {
    return worker ? queue_request(worker, (ImportRequest){ .kind ← WORK_LIVE }) : 0;
}

int poll_import_worker(ImportWorker *worker, ImportWorkerResult *result) {
    if (!worker) return 0;
    pthread_mutex_lock(&worker->lock);
    int ready ← worker->ready;
    if (ready) {
        *result ← worker->report;
        worker->ready ← 0;
        worker->can_accept ← result->mode == IMPORT_ROUTE_IMPORTED && (result->has_view
            || (result->result == IMPORT_READING_END && !result->keep_view));
    }
    pthread_mutex_unlock(&worker->lock);
    return ready;
}

int accept_import_worker(ImportWorker *worker, uint64_t generation) {
    if (!worker) return 0;
    pthread_mutex_lock(&worker->lock);
    int current ← worker->can_accept && generation == worker->generation;
    if (current) {
        const ImportWorkerResult *report ← &worker->report;
        worker->can_accept ← 0;
        worker->has_accepted ← report->has_view;
        worker->save ← (ImportRoute){ .mode ← IMPORT_ROUTE_IMPORTED, .has_cursor ← report->has_view };
        strcpy(worker->save.digest, report->digest);
        if (report->has_view) worker->save.cursor ← worker->accepted ← report->view.cursor;
        worker->save_generation ← generation;
        worker->save_pending ← 1;
        pthread_cond_signal(&worker->changed);
    }
    pthread_mutex_unlock(&worker->lock);
    return current;
}

int poll_import_worker_persistence(ImportWorker *worker, uint64_t *generation, ImportReadingResult *result) {
    if (!worker) return 0;
    pthread_mutex_lock(&worker->lock);
    int ready ← worker->save_ready;
    if (ready) {
        *generation ← worker->saved_generation;
        *result ← worker->saved_result;
        worker->save_ready ← 0;
    }
    pthread_mutex_unlock(&worker->lock);
    return ready;
}

void stop_import_worker(ImportWorker *worker) {
    if (!worker) return;
    pthread_mutex_lock(&worker->lock);
    worker->closing ← 1;
    pthread_cond_signal(&worker->changed);
    pthread_mutex_unlock(&worker->lock);
}
