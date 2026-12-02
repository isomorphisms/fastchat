#ifndef FASTCHAT_IMPORT_WORKER_H
#define FASTCHAT_IMPORT_WORKER_H
#include "import_route.h"

typedef struct ImportWorker ImportWorker;
typedef struct {
    uint64_t generation;
    ImportRouteMode mode;
    ImportReadingResult result;
    char digest[65];
    /* A choice is a preview only. Opening it is a separate request. */
    int choice, previous_choice, next_choice;
    int has_view, keep_view;
    ImportedView view;
} ImportWorkerResult;

/* All calls are from one Activity owner. Startup (generation 1) determines
   mode. The store is exclusively managed by the trusted import publisher. */
ImportWorker *start_import_worker(const char *state_directory, const char *store_directory);
uint64_t import_worker_open(ImportWorker *worker, const char *admitted_digest);
uint64_t import_worker_open_available(ImportWorker *worker);
uint64_t import_worker_browse(ImportWorker *worker, const char *after_or_before, int previous);
uint64_t import_worker_move(ImportWorker *worker, ImportedViewAction action);
uint64_t import_worker_live(ImportWorker *worker);

/* Poll consumes a ready result. A fresh imported result can be accepted
   after its view is displayed. Only accepted cursors are saved. */
int poll_import_worker(ImportWorker *worker, ImportWorkerResult *result);
int accept_import_worker(ImportWorker *worker, uint64_t generation);
int poll_import_worker_persistence(ImportWorker *worker, uint64_t *generation, ImportReadingResult *result);

/* Signals close and relinquishes the pointer immediately. The worker drains
   accepted state, closes its descriptors and frees itself off the UI thread. */
void stop_import_worker(ImportWorker *worker);
#endif
