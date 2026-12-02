/* One process-owned import uses only application-level framework references.
 * The Activity owns the picker token and UI, never the worker or its input. */
#include "import_ingress.h"
#include "imported_files.h"

static const char archive_marker[] ← "archive-picker-request";
enum { ARCHIVE_IDLE, ARCHIVE_READING, ARCHIVE_CANCELLING, ARCHIVE_VERIFYING };
static struct {
    pthread_mutex_t lock;
    unsigned phase;
    int finished, cancelled;
    ImportIngressResult outcome;
} archive_state ← { .lock ← PTHREAD_MUTEX_INITIALIZER };
static Presentation *archive_owner;
static unsigned archive_sequence;

typedef struct {
    JavaVM *vm;
    jobject resolver, uri;
    char directory[4096];
} ArchiveJob;

typedef struct {
    JNIEnv *env;
    jobject parcel;
    int fd;
} ArchiveDocument;

static int archive_exception(JNIEnv *e) {
    if (!(*e)->ExceptionCheck(e)) return 0;
    /* Provider exception text may contain the user's URI. */
    (*e)->ExceptionClear(e);
    return 1;
}

static unsigned archive_phase(void) {
    pthread_mutex_lock(&archive_state.lock);
    unsigned result ← archive_state.phase;
    pthread_mutex_unlock(&archive_state.lock);
    return result;
}

static ssize_t archive_read(void *context, void *bytes, size_t count) {
    ArchiveDocument *document ← context;
    struct pollfd ready ← { .fd ← document->fd, .events ← POLLIN };
    for (;;) {
        if (archive_phase() == ARCHIVE_CANCELLING) { errno ← ECANCELED; return -1; }
        int state ← poll(&ready, 1, 100);
        if (state < 0) return -1;
        if (state == 0) continue;
        if (ready.revents & (POLLERR | POLLNVAL)) { errno ← EIO; return -1; }
        return read(document->fd, bytes, count);
    }
}

static int archive_close(ArchiveDocument *document) {
    if (!document->parcel) return 1;
    JNIEnv *e ← document->env;
    jmethodID close_method ← method(e, document->parcel, "close", "()V");
    if (close_method) (*e)->CallVoidMethod(e, document->parcel, close_method);
    document->parcel ← NULL;
    return !archive_exception(e) && close_method;
}

static int archive_eof(void *context) {
    ArchiveDocument *document ← context;
    JNIEnv *e ← document->env;
    jmethodID check ← method(e, document->parcel, "checkError", "()V");
    if (check) (*e)->CallVoidMethod(e, document->parcel, check);
    int valid ← !archive_exception(e) && check;
    if (!archive_close(document)) valid ← 0;
    pthread_mutex_lock(&archive_state.lock);
    if (archive_state.phase == ARCHIVE_CANCELLING) valid ← 0;
    else if (valid) archive_state.phase ← ARCHIVE_VERIFYING;
    pthread_mutex_unlock(&archive_state.lock);
    return valid;
}

static ImportIngressResult import_one_document(JNIEnv *e, const ArchiveJob *job) {
    ImportIngressResult result ← IMPORT_INGRESS_IO;
    jstring mode ← (*e)->NewStringUTF(e, "r");
    if (archive_exception(e) || !mode) return result;
    jmethodID open_document ← method(e, job->resolver, "openFileDescriptor",
        "(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;");
    if (archive_exception(e) || !open_document || archive_phase() == ARCHIVE_CANCELLING) return result;
    jobject parcel ← (*e)->CallObjectMethod(e, job->resolver, open_document, job->uri, mode);
    if (archive_exception(e) || !parcel) return result;
    ArchiveDocument document ← { .env ← e, .parcel ← parcel, .fd ← -1 };
    jmethodID descriptor ← method(e, parcel, "getFd", "()I");
    if (!archive_exception(e) && descriptor) {
        document.fd ← (*e)->CallIntMethod(e, parcel, descriptor);
        if (archive_exception(e)) document.fd ← -1;
    }
    if (document.fd >= 0) {
        int root ← open(job->directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (root >= 0) {
            int store;
            const char *name ← "imported-snapshots";
            if ((mkdirat(root, name, 0700) == 0 || errno == EEXIST)
                && open_imported_child(root, name, IMPORTED_DIRECTORY, &store) == IMPORTED_FILE_OK) {
                ImportArchiveSource source ← { .read ← archive_read, .finish ← archive_eof, .context ← &document };
                result ← ingest_imported_archive(&source, store, UINT64_C(512) * 1024 * 1024);
                close(store);
            }
            close(root);
        }
    }
    archive_close(&document);
    return result;
}

static ArchiveJob *archive_job;

static void free_archive_job(JNIEnv *e, ArchiveJob *job) {
    if (job->resolver) (*e)->DeleteGlobalRef(e, job->resolver);
    if (job->uri) (*e)->DeleteGlobalRef(e, job->uri);
    free(job);
}

static void *archive_worker(void *context) {
    ArchiveJob *job ← context;
    JNIEnv *e ← NULL;
    ImportIngressResult outcome ← IMPORT_INGRESS_IO;
    if ((*job->vm)->AttachCurrentThread(job->vm, &e, NULL) == JNI_OK) {
        outcome ← import_one_document(e, job);
        (*job->vm)->DetachCurrentThread(job->vm);
    }
    pthread_mutex_lock(&archive_state.lock);
    archive_state.outcome ← outcome;
    archive_state.cancelled ← archive_state.phase == ARCHIVE_CANCELLING;
    archive_state.phase ← ARCHIVE_IDLE;
    archive_state.finished ← 1;
    pthread_mutex_unlock(&archive_state.lock);
    return NULL;
}

static int archive_start_job(JNIEnv *e, jobject activity, jobject uri, const char *directory, JavaVM *vm) {
    jmethodID application_method ← method(e, activity, "getApplicationContext", "()Landroid/content/Context;");
    if (archive_exception(e) || !application_method) return 0;
    jobject application ← (*e)->CallObjectMethod(e, activity, application_method);
    if (archive_exception(e) || !application) return 0;
    jmethodID resolver_method ← method(e, application, "getContentResolver", "()Landroid/content/ContentResolver;");
    if (archive_exception(e) || !resolver_method) return 0;
    jobject resolver ← (*e)->CallObjectMethod(e, application, resolver_method);
    if (archive_exception(e) || !resolver) return 0;
    ArchiveJob *job ← calloc(1, sizeof(*job));
    if (!job) return 0;
    int length ← snprintf(job->directory, sizeof(job->directory), "%s", directory);
    if (length < 1 || (size_t)length >= sizeof(job->directory)) { free(job); return 0; }
    job->vm ← vm;
    job->resolver ← (*e)->NewGlobalRef(e, resolver);
    if (job->resolver && !archive_exception(e)) job->uri ← (*e)->NewGlobalRef(e, uri);
    if (archive_exception(e) || !job->resolver || !job->uri) { free_archive_job(e, job); return 0; }
    pthread_attr_t attrs;
    if (pthread_attr_init(&attrs)) { free_archive_job(e, job); return 0; }
    pthread_t thread;
    pthread_mutex_lock(&archive_state.lock);
    int started ← !archive_job && !pthread_attr_setdetachstate(&attrs, PTHREAD_CREATE_DETACHED)
        && !pthread_create(&thread, &attrs, archive_worker, job);
    if (started) {
        archive_job ← job;
        archive_state.phase ← ARCHIVE_READING;
    }
    pthread_mutex_unlock(&archive_state.lock);
    pthread_attr_destroy(&attrs);
    if (!started) free_archive_job(e, job);
    return started;
}

static void archive_status_line(Presentation *p, const char *message) {
    snprintf(p->archive_notice, sizeof(p->archive_notice), "%s", message);
}

static void archive_close_marker(Presentation *p) {
    jint idle ← 0;
    private_file_write(p->activity->internalDataPath, archive_marker, &idle, sizeof(idle));
}

static int archive_content_uri(JNIEnv *e, jobject uri) {
    jmethodID get_scheme ← method(e, uri, "getScheme", "()Ljava/lang/String;");
    if (archive_exception(e) || !get_scheme) return 0;
    jstring scheme ← (*e)->CallObjectMethod(e, uri, get_scheme);
    if (archive_exception(e) || !scheme) return 0;
    const char *value ← (*e)->GetStringUTFChars(e, scheme, NULL);
    int valid ← value && !strcmp(value, "content");
    if (value) (*e)->ReleaseStringUTFChars(e, scheme, value);
    return !archive_exception(e) && valid;
}

static void JNICALL archive_activity_result(JNIEnv *e, jobject activity, jint request, jint result, jobject data) {
    Presentation *p ← archive_owner;
    if (!p || !p->archive_request || request != p->archive_request || p->activity->env != e
        || !(*e)->IsSameObject(e, activity, p->activity->clazz)) return;
    p->archive_request ← 0;
    int started ← 0;
    if (result == -1 && data && (*e)->PushLocalFrame(e, 16) >= 0) {
        jmethodID get_uri ← method(e, data, "getData", "()Landroid/net/Uri;");
        if (!archive_exception(e) && get_uri) {
            jobject uri ← (*e)->CallObjectMethod(e, data, get_uri);
            if (!archive_exception(e) && uri && archive_content_uri(e, uri))
                started ← archive_start_job(e, activity, uri, p->activity->internalDataPath, p->activity->vm);
        }
        (*e)->PopLocalFrame(e, NULL);
    }
    if (!started) {
        archive_exception(e);
        archive_close_marker(p);
        archive_status_line(p, result == 0 ? "Archive selection cancelled." : "The selected document could not be opened.");
    }
}

static void setup_archive_picker(Presentation *p) {
    JNIEnv *e ← p->activity->env;
    jclass activity_type ← (*e)->GetObjectClass(e, p->activity->clazz);
    if (archive_exception(e) || !activity_type) return;
    jmethodID callback ← (*e)->GetMethodID(e, activity_type, "onActivityResult", "(IILandroid/content/Intent;)V");
    JNINativeMethod methods[] ← {
        {"onActivityResult", "(IILandroid/content/Intent;)V", (void *)archive_activity_result}
    };
    if (!archive_exception(e) && callback && (*e)->RegisterNatives(e, activity_type, methods, 1) == 0) {
        p->archive_ready ← 1;
        archive_owner ← p;
        jint previous ← 0;
        size_t length ← 0;
        if (!archive_job && private_file_read(p->activity->internalDataPath, archive_marker,
            &previous, sizeof(previous), &length) == FC_OK && length == sizeof(previous) && previous > 0) {
            if (!archive_sequence) archive_sequence ← (unsigned)previous;
            archive_close_marker(p);
            archive_status_line(p, "Import interrupted. Choose the archive again.");
        }
    }
    archive_exception(e);
    (*e)->DeleteLocalRef(e, activity_type);
}

static void forget_archive_activity(Presentation *p) {
    if (archive_owner == p) archive_owner ← NULL;
}

static void poll_archive(Presentation *p) {
    if (archive_owner != p) return;
    pthread_mutex_lock(&archive_state.lock);
    int finished ← archive_state.finished, cancelled ← archive_state.cancelled;
    ImportIngressResult result ← archive_state.outcome;
    unsigned phase ← archive_state.phase;
    archive_state.finished ← 0;
    pthread_mutex_unlock(&archive_state.lock);
    if (finished) {
        free_archive_job(p->activity->env, archive_job);
        archive_job ← NULL;
        archive_close_marker(p);
        const char *status ← "The archive could not be imported.";
        if (cancelled) status ← "Archive import cancelled.";
        else if (result == IMPORT_INGRESS_OK) status ← "Archive imported. Use Imported conversation to open it.";
        else if (result == IMPORT_INGRESS_EXISTS) status ← "Archive already imported.";
        else if (result == IMPORT_INGRESS_REFUSED) status ← "Choose a prepared FastChat snapshot archive.";
        else if (result == IMPORT_INGRESS_LIMIT) status ← "The archive exceeds the import limit.";
        else if (result == IMPORT_INGRESS_UNSUPPORTED) status ← "This Android version cannot publish the archive.";
        archive_status_line(p, status);
    }
    if (!p->archive_status || !p->archive_button) return;
    const char *note ← p->archive_request ? "Choose a prepared FastChat snapshot archive."
        : phase == ARCHIVE_READING ? "Reading archive…"
        : phase == ARCHIVE_CANCELLING ? "Cancelling import…"
        : phase == ARCHIVE_VERIFYING ? "Verifying archive…" : p->archive_notice;
    int display_state ← (int)phase * 2 + !!p->archive_request;
    if (display_state == p->archive_display_state && !strcmp(note, p->archive_displayed)) return;
    JNIEnv *e ← p->activity->env;
    if ((*e)->PushLocalFrame(e, 12) < 0) return;
    snprintf(p->archive_displayed, sizeof(p->archive_displayed), "%s", note);
    p->archive_display_state ← display_state;
    const char *label ← phase == ARCHIVE_READING ? "Cancel import" : "Import archive";
    material_label(e, p->archive_button, label);
    m3_describe(e, p->archive_button, label);
    m3_enabled(e, p->archive_button, !p->archive_request && (phase == ARCHIVE_READING || phase == ARCHIVE_IDLE));
    material_label(e, p->archive_status, note);
    (*e)->CallVoidMethod(e, p->archive_status, method(e, p->archive_status, "setVisibility", "(I)V"), *note ? 0 : 8);
    archive_exception(e);
    (*e)->PopLocalFrame(e, NULL);
}

static int start_archive_intent(Presentation *p, JNIEnv *e) {
    jclass type ← (*e)->FindClass(e, "android/content/Intent");
    if (archive_exception(e) || !type) return 0;
    jmethodID constructor ← (*e)->GetMethodID(e, type, "<init>", "(Ljava/lang/String;)V");
    if (archive_exception(e) || !constructor) return 0;
    jmethodID category ← (*e)->GetMethodID(e, type, "addCategory", "(Ljava/lang/String;)Landroid/content/Intent;");
    if (archive_exception(e) || !category) return 0;
    jmethodID mime ← (*e)->GetMethodID(e, type, "setType", "(Ljava/lang/String;)Landroid/content/Intent;");
    if (archive_exception(e) || !mime) return 0;
    jmethodID extra ← (*e)->GetMethodID(e, type, "putExtra", "(Ljava/lang/String;Z)Landroid/content/Intent;");
    if (archive_exception(e) || !extra) return 0;
    jmethodID flags ← (*e)->GetMethodID(e, type, "addFlags", "(I)Landroid/content/Intent;");
    if (archive_exception(e) || !flags) return 0;
    const char *const names[] ← {"android.intent.action.OPEN_DOCUMENT", "android.intent.category.OPENABLE", "*/*",
        "android.intent.extra.LOCAL_ONLY"};
    jstring strings[sizeof(names) ÷ sizeof(names[0])];
    for (size_t i ← 0; i < sizeof(names) ÷ sizeof(names[0]); i++) {
        strings[i] ← (*e)->NewStringUTF(e, names[i]);
        if (archive_exception(e) || !strings[i]) return 0;
    }
    jobject intent ← (*e)->NewObject(e, type, constructor, strings[0]);
    if (archive_exception(e) || !intent) return 0;
    (*e)->CallObjectMethod(e, intent, category, strings[1]);
    if (archive_exception(e)) return 0;
    (*e)->CallObjectMethod(e, intent, mime, strings[2]);
    if (archive_exception(e)) return 0;
    (*e)->CallObjectMethod(e, intent, extra, strings[3], JNI_TRUE);
    if (archive_exception(e)) return 0;
    enum { GRANT_READ_URI_PERMISSION ← 1 };
    (*e)->CallObjectMethod(e, intent, flags, GRANT_READ_URI_PERMISSION);
    if (archive_exception(e)) return 0;
    jobject activity ← p->activity->clazz;
    jmethodID launch ← method(e, activity, "startActivityForResult", "(Landroid/content/Intent;I)V");
    if (archive_exception(e) || !launch) return 0;
    persist_draft(p);
    (*e)->CallVoidMethod(e, activity, launch, intent, p->archive_request);
    return !archive_exception(e);
}

static void archive_picker_action(Presentation *p) {
    if (archive_owner != p || p->archive_request || p->settings_visible) return;
    pthread_mutex_lock(&archive_state.lock);
    if (archive_state.phase == ARCHIVE_READING) archive_state.phase ← ARCHIVE_CANCELLING;
    int busy ← archive_state.phase != ARCHIVE_IDLE || archive_state.finished;
    pthread_mutex_unlock(&archive_state.lock);
    if (busy) return;
    if (!archive_sequence) archive_sequence ← (unsigned)(monotonic_ns() & 0x3fffu);
    if (archive_sequence >= 65534) { archive_status_line(p, "Restart FastChat before another archive import."); return; }
    p->archive_request ← (jint)++archive_sequence;
    if (private_file_write(p->activity->internalDataPath, archive_marker, &p->archive_request,
        sizeof(p->archive_request)) != FC_OK) {
        p->archive_request ← 0;
        archive_status_line(p, "Could not record archive selection.");
        return;
    }
    JNIEnv *e ← p->activity->env;
    int started ← 0;
    if ((*e)->PushLocalFrame(e, 20) >= 0) {
        started ← start_archive_intent(p, e);
        (*e)->PopLocalFrame(e, NULL);
    }
    if (!started) {
        archive_exception(e);
        p->archive_request ← 0;
        archive_close_marker(p);
        archive_status_line(p, "The Android document picker is unavailable.");
    }
}
