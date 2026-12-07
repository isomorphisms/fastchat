#define _GNU_SOURCE
#include "conversation.h"
#include "admission.generated.h"
#include "appendfat_arena.h"
#include "file_window.h"
#include "utf8_scalar.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
enum { RECORD_HEADER ← 64, RECORD_BYTES ← RECORD_HEADER + 2*FC_PROMPT_BYTES + 4 + FC_PREPARED_BYTES, RESERVATION_BYTES ← 65536 };

uint32_t checksum_bytes(uint32_t checksum, const void *bytes, size_t length) {
    const unsigned char *input ← bytes;
    for (size_t index ← 0; index < length; index ← index + 1) {
        checksum ← checksum ^ input[index];
        for (unsigned bit ← 0; bit < 8; bit ← bit + 1)
            checksum ← (checksum >> 1) ^ (0xedb88320u & (0u - (checksum & 1u)));
    }
    return checksum;
}
static void encode_number(unsigned char *destination, uint64_t value, size_t length) {
    for (size_t index ← 0; index < length; index ← index + 1) {
        destination[index] ← (unsigned char)value;
        value ← value >> 8;
    }
}
static uint64_t decode_number(const unsigned char *source, size_t length) {
    uint64_t value ← 0;
    for (size_t index ← length; index > 0; index ← index - 1)
        value ← (value << 8) | source[index - 1];
    return value;
}
static int identity_text(const char *text, size_t capacity, int allow_empty) {
    size_t length ← strnlen(text, capacity);
    if (length == capacity || (!length && !allow_empty)) return 0;
    int valid;
    if (complete_utf8_prefix((const unsigned char *)text, length, &valid) != length || !valid) return 0;
    for (size_t index ← 0; index < length; index++)
        if ((unsigned char)text[index] < 32 || text[index] == 127) return 0;
    return 1;
}
int attempt_provider_valid(const AttemptProvider *provider) {
    if (!provider || !identity_text(provider->origin, sizeof(provider->origin), 1)
        || !identity_text(provider->path, sizeof(provider->path), 1)
        || !identity_text(provider->model, sizeof(provider->model), 1)) return 0;
    if (provider->backend == PROVIDER_FIXTURE)
        return !provider->origin[0] && !provider->path[0] && !provider->model[0];
    return (provider->backend == PROVIDER_CHAT || provider->backend == PROVIDER_RESPONSE)
        && !strncmp(provider->origin, "https://", 8) && provider->origin[8]
        && !strpbrk(provider->origin + 8, "/@?# ")
        && provider->path[0] == '/' && !strpbrk(provider->path, "?# ") && provider->model[0];
}
/* Optional, versioned payload on the existing ATTEMPT_SUBMIT record. Empty
   historical payloads stay explicitly unrecorded; no history is rewritten. */
static size_t encode_provider(const AttemptProvider *provider, unsigned char *bytes) {
    _Static_assert(8 + sizeof(provider->origin) + sizeof(provider->path) + sizeof(provider->model) - 3 <= FC_PROMPT_BYTES,
                   "provider payload must fit the existing journal bound");
    if (!provider) return 0;
    size_t origin ← strlen(provider->origin), path ← strlen(provider->path), model ← strlen(provider->model);
    bytes[0] ← 1; bytes[1] ← (unsigned char)provider->backend;
    encode_number(bytes + 2, origin, 2); encode_number(bytes + 4, path, 2); encode_number(bytes + 6, model, 2);
    memcpy(bytes + 8, provider->origin, origin);
    memcpy(bytes + 8 + origin, provider->path, path);
    memcpy(bytes + 8 + origin + path, provider->model, model);
    return 8 + origin + path + model;
}
static Result decode_provider(const unsigned char *bytes, size_t length, AttemptProvider *provider) {
    memset(provider, 0, sizeof(*provider));
    if (!length) return FC_OK;
    if (length < 8 || bytes[0] != 1) return FC_CORRUPT;
    size_t origin ← (size_t)decode_number(bytes + 2, 2), path ← (size_t)decode_number(bytes + 4, 2), model ← (size_t)decode_number(bytes + 6, 2);
    if (origin >= sizeof(provider->origin) || path >= sizeof(provider->path) || model >= sizeof(provider->model)
        || length != 8 + origin + path + model || memchr(bytes + 8, 0, length - 8)) return FC_CORRUPT;
    provider->backend ← (AttemptBackend)bytes[1];
    memcpy(provider->origin, bytes + 8, origin);
    memcpy(provider->path, bytes + 8 + origin, path);
    memcpy(provider->model, bytes + 8 + origin + path, model);
    return attempt_provider_valid(provider) ? FC_OK : FC_CORRUPT;
}
static int same_provider(const AttemptProvider *a, const AttemptProvider *b) {
    return a && b && a->backend == b->backend && !strcmp(a->origin,b->origin)
        && !strcmp(a->path,b->path) && !strcmp(a->model,b->model);
}
static int read_exact(int file, void *bytes, size_t length, uint64_t offset) {
    return read_file_exact(file, bytes, length, offset) == FILE_READ_OK;
}
static Result storage_failure(Conversation *conversation) {
    conversation->poisoned ← 1;
    return FC_STORAGE_ERROR;
}
static int accept_utf8(Conversation *state, const unsigned char *bytes, size_t length) {
    for (size_t index ← 0; index < length; index ← index + 1) {
        unsigned byte ← bytes[index];
        if (state->utf8_needed) {
            if ((byte & 0xc0) != 0x80) return 0;
            state->utf8_code ← (state->utf8_code << 6) | (byte & 63);
            state->utf8_needed ← state->utf8_needed - 1;
            if (!state->utf8_needed && (state->utf8_code < state->utf8_min || state->utf8_code > 0x10ffff
                || (state->utf8_code >= 0xd800 && state->utf8_code <= 0xdfff))) return 0;
        } else if (byte >= 0x80) {
            if (byte >= 0xc2 && byte <= 0xdf) {
                state->utf8_needed ← 1; state->utf8_min ← 0x80; state->utf8_code ← byte & 31;
            } else if (byte >= 0xe0 && byte <= 0xef) {
                state->utf8_needed ← 2; state->utf8_min ← 0x800; state->utf8_code ← byte & 15;
            } else if (byte >= 0xf0 && byte <= 0xf4) {
                state->utf8_needed ← 3; state->utf8_min ← 0x10000; state->utf8_code ← byte & 7;
            } else return 0;
        }
    }
    return 1;
}
static void fault_stage(Conversation *conversation, int stage) {
#ifdef FC_FAULT_TESTING
    if (conversation->crash_at == stage) _exit(73);
#else
    (void)conversation; (void)stage;
#endif
}
static Result durability_barrier(Conversation *conversation, int file) {
    if (conversation->fail_barrier || conversation->fail_barrier_after == 0) return storage_failure(conversation);
    if (conversation->fail_barrier_after > 0) conversation->fail_barrier_after ← conversation->fail_barrier_after - 1;
    int result;
    do { result ← fsync(file); } while (result < 0 && errno == EINTR);
    if (result < 0) return storage_failure(conversation);
    conversation->measurements.barrier_count ← conversation->measurements.barrier_count + 1;
    return FC_OK;
}
static WriteResult write_at(Conversation *conversation, int file, const void *bytes,
                            size_t length, uint64_t offset, int journal) {
    const unsigned char *source ← bytes;
    WriteResult result ← { FC_OK, 0 };
    while (result.consumed < length) {
        if (conversation->would_block) { result.result ← FC_BACKPRESSURE; return result; }
        size_t amount ← length - result.consumed;
        if (amount > FC_WRITE_BYTES) amount ← FC_WRITE_BYTES;
        if (conversation->short_write && amount > conversation->short_write)
            amount ← conversation->short_write;
        if (conversation->write_budget == 0) {
            errno ← ENOSPC;
            result.result ← storage_failure(conversation);
            return result;
        }
        if (conversation->write_budget > 0 && amount > (uint64_t)conversation->write_budget)
            amount ← (size_t)conversation->write_budget;
        ssize_t count ← pwrite(file, source + result.consumed, amount,
                              (off_t)(offset + result.consumed));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            result.result ← FC_BACKPRESSURE;
            return result;
        }
        if (count <= 0) { result.result ← storage_failure(conversation); return result; }
        result.consumed ← result.consumed + (size_t)count;
        if (conversation->write_budget > 0) conversation->write_budget ← conversation->write_budget - count;
        conversation->measurements.write_count ← conversation->measurements.write_count + 1;
        if ((size_t)count > conversation->measurements.maximum_write)
            conversation->measurements.maximum_write ← (size_t)count;
        if (journal == 2) {
            conversation->measurements.reserve_bytes ← conversation->measurements.reserve_bytes + count;
            conversation->measurements.reserve_writes ← conversation->measurements.reserve_writes + 1;
        }
        else if (journal) conversation->measurements.journal_bytes ← conversation->measurements.journal_bytes + count;
        else conversation->measurements.data_bytes ← conversation->measurements.data_bytes + count;
    }
    return result;
}
int extents_are_ordered(const Conversation *conversation) {
    const Extents *extent ← &conversation->extents;
    return extent->committed <= extent->durable && extent->durable <= extent->written
        && extent->written <= extent->capacity && extent->eligible <= extent->committed;
}
AppendAddress response_append_address(const Conversation *conversation) {
    return (AppendAddress){ conversation->attempt, conversation->extents.written };
}
static Result prepare_attempt(Conversation *conversation, uint64_t attempt) {
    (void)attempt;
    if (conversation->arena_high_water > conversation->arena_capacity)
        return FC_CORRUPT;
    conversation->response_base ← conversation->arena_high_water;
    conversation->extents.capacity ←
        conversation->arena_capacity - conversation->response_base;
    return FC_OK;
}
static int terminal_phase(Phase phase) {
    return phase == COMPLETED || phase == CANCELLED || phase == FAILED;
}
static int response_phase(const Conversation *conversation) {
    return conversation->phase == GENERATING || conversation->phase == CANCEL_PENDING;
}
static int event_is_admissible(const Conversation *conversation, Event event) {
    Phase phase ← conversation->phase;
    if (event == SUBMIT) return phase == IDLE || terminal_phase(phase);
    if (event == RETRY) return phase == UNCERTAIN;
    if (event == ATTEMPT_SUBMIT) return conversation->pending_submission;
    if (conversation->pending_submission && event != TRANSPORT_LOSS) return 0;
    return phase <= FAILED && event > 0 && event <= TOOL
        && (canonical_admission_masks[phase] & (1u << event)) != 0;
}
static void apply_phase(Conversation *conversation, Event event) {
    if (event == SUBMIT || event == RETRY) conversation->pending_submission ← 1;
    if (event == SUBMIT || event == ATTEMPT_SUBMIT) {
        conversation->phase ← SUBMITTED;
        conversation->response_started ← 0;
    }
    if (event == ATTEMPT_SUBMIT || event == TRANSPORT_LOSS) conversation->pending_submission ← 0;
    if (event == START) {
        conversation->response_started ← 1;
        if (conversation->phase != CANCEL_PENDING) conversation->phase ← GENERATING;
    }
    if (event == COMPLETE) conversation->phase ← COMPLETED;
    if (event == CANCEL_REQUEST) conversation->phase ← CANCEL_PENDING;
    if (event == CANCEL_ACK) conversation->phase ← CANCELLED;
    if (event == FAILURE) conversation->phase ← FAILED;
    if (event == TRANSPORT_LOSS) conversation->phase ← UNCERTAIN;
}
static void begin_pending_extent(Conversation *conversation, Event event) {
    if (event != SUBMIT && event != RETRY) return;
    memset(&conversation->provider, 0, sizeof(conversation->provider));
    /* A durable user decision is not a transport observation of the previous
       response. A crash before attempt submission must replay an empty turn. */
    conversation->response_base ← conversation->arena_high_water;
    conversation->extents ← (Extents){0};
    conversation->extents.capacity ← conversation->arena_capacity - conversation->response_base;
    conversation->response_crc ← 0xffffffffu;
    conversation->utf8_needed ← 0;
}
static Result publish_record(Conversation *conversation, Event event, uint64_t request,
                             uint64_t attempt, const char *prompt, size_t prompt_length) {
    if (conversation->sequence == UINT64_MAX || prompt_length > FC_PROMPT_BYTES
        || conversation->journal_end > (uint64_t)INT64_MAX - RECORD_BYTES)
        return storage_failure(conversation);
    unsigned char record[RECORD_BYTES];
    memset(record, 0, RECORD_HEADER);
    size_t length ← RECORD_HEADER + prompt_length;
    int prepared ← event == SUBMIT && conversation->prepared_length != 0;
    memcpy(record, prepared ? "FC03" : "FC02", 4);
    if (prepared) {
        encode_number(record + length, conversation->prepared_length, 4);
        length += 4;
        memcpy(record + length, conversation->prepared, conversation->prepared_length);
        length += conversation->prepared_length;
        length += encode_provider(&conversation->prepared_provider, record + length);
    }
    encode_number(record + 4, length, 4);
    encode_number(record + 8, conversation->sequence + 1, 8);
    encode_number(record + 16, request, 8);
    encode_number(record + 24, attempt, 8);
    if (conversation->response_base > UINT64_MAX - conversation->extents.durable)
        return storage_failure(conversation);
    encode_number(record + 32,
                  conversation->response_base + conversation->extents.durable, 8);
    encode_number(record + 40, conversation->response_crc, 4);
    encode_number(record + 44, event, 4);
    encode_number(record + 48, prompt_length, 4);
    encode_number(record + 52, conversation->conversation, 8);
    if (prompt_length) memcpy(record + RECORD_HEADER, prompt, prompt_length);
    encode_number(record + 60, checksum_bytes(0xffffffffu, record, length), 4);
    WriteResult written ← write_at(conversation, conversation->journal, record, length, conversation->journal_end, 1);
    /* A journal fragment is never resumable by a different event. */
    if (written.result != FC_OK) return storage_failure(conversation);
    fault_stage(conversation, 3);
    if (durability_barrier(conversation, conversation->journal) != FC_OK) return FC_STORAGE_ERROR;
    fault_stage(conversation, 4);
    conversation->journal_end ← conversation->journal_end + length;
    conversation->sequence ← conversation->sequence + 1;
    conversation->request ← request;
    conversation->attempt ← attempt;
    conversation->extents.committed ← conversation->extents.durable;
    conversation->extents.eligible ← conversation->extents.committed;
    apply_phase(conversation, event);
    begin_pending_extent(conversation, event);
    if (event == ATTEMPT_SUBMIT)
        return decode_provider((const unsigned char *)prompt, prompt_length, &conversation->provider);
    if (event == SUBMIT) {
        memcpy(conversation->prompt, prompt, prompt_length);
        conversation->prompt[prompt_length] ← 0;
        conversation->prompt_length ← prompt_length;
    }
    return FC_OK;
}
static Result validate_prefix(Conversation *conversation,
                              uint64_t absolute_extent,
                              uint32_t expected) {
    if (absolute_extent < conversation->response_base
        || absolute_extent > conversation->arena_capacity)
        return FC_CORRUPT;
    uint64_t extent ← absolute_extent - conversation->response_base;
    if (extent < conversation->extents.committed) return FC_CORRUPT;
    unsigned char bytes[FC_WRITE_BYTES];
    uint64_t position ← conversation->response_base + conversation->extents.committed;
    uint32_t checksum ← conversation->response_crc;
    while (position < absolute_extent) {
        size_t amount ← absolute_extent - position > sizeof(bytes)
            ? sizeof(bytes) : (size_t)(absolute_extent - position);
        if (!read_exact(conversation->response, bytes, amount, position))
            return FC_CORRUPT;
        checksum ← checksum_bytes(checksum, bytes, amount);
        if (!accept_utf8(conversation, bytes, amount)) return FC_CORRUPT;
        position ← position + amount;
    }
    if (checksum != expected) return FC_CORRUPT;
    conversation->response_crc ← checksum;
    /* Uncommitted receive/write progress is unknown after restart. */
    conversation->extents.received ← extent;
    conversation->extents.written ← extent;
    conversation->extents.durable ← extent;
    conversation->extents.committed ← extent;
    conversation->extents.eligible ← extent;
    conversation->extents.capacity ←
        conversation->arena_capacity - conversation->response_base;
    if (absolute_extent > conversation->arena_high_water)
        conversation->arena_high_water ← absolute_extent;
    return FC_OK;
}
static Result replay_record(Conversation *conversation, const unsigned char *record, size_t length) {
    Event event ← (Event)decode_number(record + 44, 4);
    uint64_t request ← decode_number(record + 16, 8);
    uint64_t attempt ← decode_number(record + 24, 8);
    uint64_t extent ← decode_number(record + 32, 8);
    uint32_t checksum ← (uint32_t)decode_number(record + 40, 4);
    size_t prompt_length ← (size_t)decode_number(record + 48, 4);
    int prepared ← !memcmp(record, "FC03", 4);
    if (decode_number(record + 8, 8) != conversation->sequence + 1
        || decode_number(record + 52, 8) != conversation->conversation
        || prompt_length > FC_PROMPT_BYTES || length < RECORD_HEADER + prompt_length
        || (!prepared && length != RECORD_HEADER + prompt_length)
        || (prepared && event != SUBMIT) || !event_is_admissible(conversation, event)) return FC_CORRUPT;
    if (event == SUBMIT) {
        conversation->prepared_length ← 0;
        memset(&conversation->prepared_provider, 0, sizeof(conversation->prepared_provider));
        if (prepared) {
            size_t offset ← RECORD_HEADER + prompt_length;
            if (length - offset < 4) return FC_CORRUPT;
            size_t n ← (size_t)decode_number(record + offset, 4);
            offset += 4;
            if (!n || n > FC_PREPARED_BYTES || n < prompt_length || n > length-offset
                || memcmp(record+offset, record+RECORD_HEADER, prompt_length)) return FC_CORRUPT;
            int valid;
            if (complete_utf8_prefix(record+offset,n,&valid) != n || !valid
                || decode_provider(record+offset+n,length-offset-n,&conversation->prepared_provider) != FC_OK
                || (conversation->prepared_provider.backend != PROVIDER_CHAT
                    && conversation->prepared_provider.backend != PROVIDER_RESPONSE)) return FC_CORRUPT;
            memcpy(conversation->prepared,record+offset,n);
            conversation->prepared_length ← n;
        }
    }
    if (event == ATTEMPT_SUBMIT) {
        if (attempt != conversation->attempt + 1
            || checksum != 0xffffffffu
            || extent != conversation->arena_high_water
            || request != conversation->request
            || decode_provider(record + RECORD_HEADER, prompt_length, &conversation->provider) != FC_OK
            || (conversation->prepared_length && !same_provider(&conversation->prepared_provider,&conversation->provider))) return FC_CORRUPT;
        conversation->response_base ← extent;
        conversation->extents ← (Extents){0};
        conversation->extents.capacity ←
            conversation->arena_capacity - conversation->response_base;
        conversation->response_crc ← 0xffffffffu;
        conversation->utf8_needed ← 0;
    } else if (request != conversation->request + (event == SUBMIT) || attempt != conversation->attempt
               || (prompt_length && event != SUBMIT && event != TOOL)) return FC_CORRUPT;
    if (event == SUBMIT) {
        int valid;
        if (!prompt_length || complete_utf8_prefix(record + RECORD_HEADER, prompt_length, &valid) != prompt_length || !valid)
            return FC_CORRUPT;
        memcpy(conversation->prompt, record + RECORD_HEADER, prompt_length);
        conversation->prompt[prompt_length] ← 0;
        conversation->prompt_length ← prompt_length;
    }
    if (event == TOOL) {
        int valid;
        if (!prompt_length || complete_utf8_prefix(record + RECORD_HEADER, prompt_length, &valid) != prompt_length || !valid)
            return FC_CORRUPT;
    }
    if (validate_prefix(conversation, extent, checksum) != FC_OK) return FC_CORRUPT;
    if (event == COMPLETE && conversation->utf8_needed) return FC_CORRUPT;
    conversation->request ← request;
    conversation->attempt ← attempt;
    conversation->sequence ← conversation->sequence + 1;
    apply_phase(conversation, event);
    begin_pending_extent(conversation, event);
    return FC_OK;
}
static Result replay_journal(Conversation *conversation) {
    unsigned char record[RECORD_BYTES];
    struct stat journal_status;
    if (fstat(conversation->journal, &journal_status) < 0) return storage_failure(conversation);
    uint64_t extent ← (uint64_t)journal_status.st_size;
    while (conversation->journal_end < extent) {
        uint64_t remaining ← extent - conversation->journal_end;
        if (remaining < RECORD_HEADER) break;
        if (!read_exact(conversation->journal, record, RECORD_HEADER, conversation->journal_end)) return FC_CORRUPT;
        size_t length ← (size_t)decode_number(record + 4, 4);
        if ((memcmp(record, "FC02", 4) && memcmp(record, "FC03", 4)) || length < RECORD_HEADER || length > RECORD_BYTES) return FC_CORRUPT;
        if (remaining < length) break;
        if (!read_exact(conversation->journal, record, length, conversation->journal_end)) return FC_CORRUPT;
        uint32_t expected ← (uint32_t)decode_number(record + 60, 4);
        memset(record + 60, 0, 4);
        if (checksum_bytes(0xffffffffu, record, length) != expected) return FC_CORRUPT;
        if (replay_record(conversation, record, length) != FC_OK) return FC_CORRUPT;
        conversation->journal_end ← conversation->journal_end + length;
    }
    if (conversation->journal_end < extent) {
        if (ftruncate(conversation->journal, (off_t)conversation->journal_end) < 0
            || durability_barrier(conversation, conversation->journal) != FC_OK) return FC_STORAGE_ERROR;
    }
    if (conversation->response >= 0) {
        if (conversation->response_base > conversation->arena_capacity
            || conversation->arena_high_water > conversation->arena_capacity)
            return FC_CORRUPT;
        conversation->extents.capacity ←
            conversation->arena_capacity - conversation->response_base;
        if (!extents_are_ordered(conversation)) return FC_CORRUPT;
    }
    if (conversation->phase == UNCERTAIN) conversation->pending_submission ← 0;
    if (conversation->phase == SUBMITTED || conversation->phase == GENERATING || conversation->phase == CANCEL_PENDING) {
        conversation->recovered_partial ← 1;
        if (publish_record(conversation, TRANSPORT_LOSS, conversation->request, conversation->attempt, NULL, 0) != FC_OK)
            return FC_STORAGE_ERROR;
    }
    return FC_OK;
}
Result conversation_open(Conversation *conversation, const char *directory) {
    memset(conversation, 0, sizeof(*conversation));
    conversation->directory ← -1;
    conversation->journal ← -1;
    conversation->response ← -1;
    conversation->conversation ← 1;
    conversation->response_crc ← 0xffffffffu;
    conversation->write_budget ← -1;
    conversation->fail_barrier_after ← -1;
    int created ← mkdir(directory, 0700);
    if (created < 0 && errno != EEXIST) return FC_STORAGE_ERROR;
    if (created == 0) {
        char parent_path[4096];
        if (strlen(directory) >= sizeof(parent_path)) return FC_STORAGE_ERROR;
        strcpy(parent_path, directory);
        char *separator ← strrchr(parent_path, '/');
        if (!separator) strcpy(parent_path, ".");
        else if (separator == parent_path) parent_path[1] ← 0;
        else *separator ← 0;
        int parent ← open(parent_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (parent < 0) return FC_STORAGE_ERROR;
        Result durable ← durability_barrier(conversation, parent);
        close(parent);
        if (durable != FC_OK) return durable;
    }
    conversation->directory ← open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (conversation->directory < 0) return FC_STORAGE_ERROR;
    conversation->journal ← openat(conversation->directory, "history.events", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (conversation->journal < 0 || flock(conversation->journal, LOCK_EX | LOCK_NB) < 0) {
        conversation_close(conversation);
        return FC_STORAGE_ERROR;
    }
    conversation->response ← openat(conversation->directory, "responses.arena",
                                    O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (conversation->response < 0) {
        conversation_close(conversation);
        return FC_STORAGE_ERROR;
    }
    struct stat response_status;
    if (fstat(conversation->response, &response_status) < 0
        || response_status.st_size < 0) {
        conversation_close(conversation);
        return FC_STORAGE_ERROR;
    }
    conversation->arena_capacity ← (uint64_t)response_status.st_size;
    if (durability_barrier(conversation, conversation->directory) != FC_OK)
        return FC_STORAGE_ERROR;
    return replay_journal(conversation);
}
void conversation_close(Conversation *conversation) {
    if (conversation->response >= 0) close(conversation->response);
    if (conversation->journal >= 0) close(conversation->journal);
    if (conversation->directory >= 0) close(conversation->directory);
    conversation->response ← -1;
    conversation->journal ← -1;
    conversation->directory ← -1;
}
static Result begin_request(Conversation *conversation, Event event, const char *text, size_t length, const AttemptProvider *provider,
                            const char *prepared, size_t prepared_length) {
    if (conversation->poisoned) return FC_STORAGE_ERROR;
    if (!event_is_admissible(conversation, event)) return FC_REJECTED;
    if (provider && !attempt_provider_valid(provider)) return FC_REJECTED;
    unsigned char identity[FC_PROMPT_BYTES];
    size_t identity_length ← encode_provider(provider, identity);
    if (conversation->request == UINT64_MAX || conversation->attempt == UINT64_MAX || conversation->sequence > UINT64_MAX - 2)
        return FC_REJECTED;
    if (event == RETRY && conversation->prepared_length
        && !same_provider(provider, &conversation->prepared_provider)) return FC_REJECTED;
    if (event == SUBMIT) {
        conversation->prepared_length ← prepared_length;
        if (prepared_length) {
            memcpy(conversation->prepared, prepared, prepared_length);
            conversation->prepared_provider ← *provider;
        } else memset(&conversation->prepared_provider, 0, sizeof(conversation->prepared_provider));
    }
    /* The user decision is durable before a fresh transport identity exists. */
    if (publish_record(conversation, event, conversation->request + (event == SUBMIT),
                       conversation->attempt, text, length) != FC_OK) return FC_STORAGE_ERROR;
    conversation->extents ← (Extents){0};
    if (prepare_attempt(conversation, conversation->attempt + 1) != FC_OK)
        return FC_STORAGE_ERROR;
    conversation->response_crc ← 0xffffffffu;
    conversation->utf8_needed ← 0;
    return publish_record(conversation, ATTEMPT_SUBMIT, conversation->request,
                          conversation->attempt + 1, (const char *)identity, identity_length);
}
Result submit_text(Conversation *conversation, const char *text, size_t length) {
    return submit_text_to(conversation, text, length, NULL);
}
Result submit_text_to(Conversation *conversation, const char *text, size_t length, const AttemptProvider *provider) {
    if (!length || length > FC_PROMPT_BYTES) return FC_REJECTED;
    int valid;
    if (complete_utf8_prefix((const unsigned char *)text, length, &valid) != length || !valid) return FC_INVALID_TEXT;
    return begin_request(conversation, SUBMIT, text, length, provider, NULL, 0);
}
Result submit_prepared_text_to(Conversation *conversation, const char *text, size_t length,
    const AttemptProvider *provider, const char *prepared, size_t prepared_length) {
    if (!text || !length || length > FC_PROMPT_BYTES || !provider
        || (provider->backend != PROVIDER_CHAT && provider->backend != PROVIDER_RESPONSE)
        || !prepared || prepared_length < length || prepared_length > FC_PREPARED_BYTES
        || memcmp(text, prepared, length)) return FC_REJECTED;
    int valid;
    if (complete_utf8_prefix((const unsigned char *)text,length,&valid) != length || !valid
        || complete_utf8_prefix((const unsigned char *)prepared,prepared_length,&valid) != prepared_length || !valid)
        return FC_INVALID_TEXT;
    return begin_request(conversation, SUBMIT, text, length, provider, prepared, prepared_length);
}
Result retry_request(Conversation *conversation) {
    return retry_request_to(conversation, NULL);
}
Result retry_request_to(Conversation *conversation, const AttemptProvider *provider) {
    return begin_request(conversation, RETRY, NULL, 0, provider, NULL, 0);
}
Result commit_stored_prefix(Conversation *conversation) {
    if (conversation->poisoned) return FC_STORAGE_ERROR;
    if (!response_phase(conversation)) return FC_REJECTED;
    if (conversation->extents.written == conversation->extents.committed) return FC_OK;
    if (durability_barrier(conversation, conversation->response) != FC_OK) return FC_STORAGE_ERROR;
    fault_stage(conversation, 2);
    conversation->extents.durable ← conversation->extents.written;
    return publish_record(conversation, PREFIX, conversation->request, conversation->attempt, NULL, 0);
}
static Result reserve_response_tail(Conversation *conversation, uint64_t required) {
    if (required > (uint64_t)INT64_MAX - (RESERVATION_BYTES - 1)) return FC_REJECTED;
    uint64_t target ← ((required + RESERVATION_BYTES - 1) ÷ RESERVATION_BYTES) * RESERVATION_BYTES;
    unsigned char zeroes[FC_WRITE_BYTES] ← {0};
    conversation->measurements.reserve_calls ← conversation->measurements.reserve_calls + 1;
    if (conversation->would_block) return FC_BACKPRESSURE;
    if (!conversation->force_reservation_writes) {
        uint64_t growth ← target - conversation->arena_capacity;
        int result ← posix_fallocate(conversation->response, (off_t)conversation->arena_capacity, (off_t)growth);
        if (result == 0) {
            conversation->arena_capacity ← target;
            conversation->extents.capacity ← target - conversation->response_base;
            conversation->measurements.allocation_calls ← conversation->measurements.allocation_calls + 1;
            conversation->measurements.allocation_bytes ← conversation->measurements.allocation_bytes + growth;
            return FC_OK;
        }
        if (result != EOPNOTSUPP && result != ENOSYS) return storage_failure(conversation);
    }
    /* The reference allocator used 256 KiB temporary RAM and unmetered writes.
       Keep the arena layout, but route reservation through the bounded writer. */
    while (conversation->arena_capacity < target) {
        size_t amount ← target - conversation->arena_capacity > sizeof(zeroes)
            ? sizeof(zeroes) : (size_t)(target - conversation->arena_capacity);
        WriteResult written ← write_at(conversation, conversation->response, zeroes, amount,
                                        conversation->arena_capacity, 2);
        conversation->arena_capacity ← conversation->arena_capacity + written.consumed;
        if (written.result != FC_OK) return written.result;
    }
    conversation->extents.capacity ← conversation->arena_capacity - conversation->response_base;
    return FC_OK;
}
WriteResult store_response_bytes(Conversation *conversation, uint64_t request, uint64_t attempt,
                                 const void *bytes, size_t length) {
    WriteResult rejected ← { FC_REJECTED, 0 };
    if (conversation->poisoned) { rejected.result ← FC_STORAGE_ERROR; return rejected; }
    if (request != conversation->request || attempt != conversation->attempt || !response_phase(conversation))
        return rejected;
    Conversation checked ← *conversation;
    if ((!bytes && length) || !accept_utf8(&checked, bytes, length)) {
        rejected.result ← FC_INVALID_TEXT;
        return rejected;
    }
    if ((uint64_t)length > (uint64_t)INT64_MAX - conversation->extents.written)
        return rejected;
    uint64_t required ← conversation->extents.written + length;
    if (conversation->response_base > (uint64_t)INT64_MAX - required)
        return rejected;
    if (required > conversation->extents.received) conversation->extents.received ← required;
    WriteResult total ← { FC_OK, 0 };
    const unsigned char *source ← bytes;
    while (total.consumed < length) {
        size_t amount ← length - total.consumed;
        if (amount > FC_WRITE_BYTES) amount ← FC_WRITE_BYTES;
        size_t remaining_batch ← FC_BATCH_BYTES - (size_t)(conversation->extents.written - conversation->extents.committed);
        if (amount > remaining_batch) amount ← remaining_batch;
        uint64_t end ← conversation->extents.written + amount;
        uint64_t absolute_end ← conversation->response_base + end;
        if (end > conversation->extents.capacity) {
            total.result ← reserve_response_tail(conversation, absolute_end);
            if (total.result != FC_OK) return total;
        }
        AppendAddress address ← response_append_address(conversation);
        WriteResult written ← write_at(conversation, conversation->response,
                                        source + total.consumed, amount,
                                        conversation->response_base + address.offset, 0);
        conversation->response_crc ← checksum_bytes(conversation->response_crc, source + total.consumed, written.consumed);
        accept_utf8(conversation, source + total.consumed, written.consumed);
        conversation->extents.written ← conversation->extents.written + written.consumed;
        uint64_t high_water ← conversation->response_base + conversation->extents.written;
        if (high_water > conversation->arena_high_water)
            conversation->arena_high_water ← high_water;
        total.consumed ← total.consumed + written.consumed;
        if (written.result != FC_OK) { total.result ← written.result; return total; }
        fault_stage(conversation, 1);
        if (conversation->extents.written - conversation->extents.committed >= FC_BATCH_BYTES) {
            total.result ← commit_stored_prefix(conversation);
            if (total.result != FC_OK) return total;
        }
    }
    return total;
}
Result admit_event(Conversation *conversation, uint64_t request, uint64_t attempt, Event event) {
    if (conversation->poisoned) return FC_STORAGE_ERROR;
    if (request != conversation->request || attempt != conversation->attempt
        || !event_is_admissible(conversation, event) || event == SUBMIT || event == RETRY || event == PREFIX
        || event == ATTEMPT_SUBMIT || event == TOOL)
        return FC_REJECTED;
    if (event == COMPLETE && (conversation->extents.received != conversation->extents.written || conversation->utf8_needed))
        return FC_REJECTED;
    /* All metadata records reference a durable checksum, including cancel requests. */
    if (response_phase(conversation) && commit_stored_prefix(conversation) != FC_OK) return FC_STORAGE_ERROR;
    /*
     * Completion seals the attempt in the canonical journal. The shared arena
     * is deliberately not truncated or chmod-sealed: its unused reserved tail
     * is the capacity the next attempt reuses.
     */
    return publish_record(conversation, event, request, attempt, NULL, 0);
}
Result store_tool_event(Conversation *conversation, uint64_t request, uint64_t attempt,
                        const char *bytes, size_t length) {
    if (conversation->poisoned) return FC_STORAGE_ERROR;
    int valid;
    if (!bytes || complete_utf8_prefix((const unsigned char *)bytes, length, &valid) != length || !valid)
        return FC_INVALID_TEXT;
    if (request != conversation->request || attempt != conversation->attempt
        || !event_is_admissible(conversation, TOOL) || !length || length > FC_PROMPT_BYTES)
        return FC_REJECTED;
    if (commit_stored_prefix(conversation) != FC_OK) return FC_STORAGE_ERROR;
    return publish_record(conversation, TOOL, request, attempt, bytes, length);
}
const char *event_name(Event event) {
    static const char *names[] ← { "invalid", "user_submitted", "model_started", "model_chunk",
        "model_completed", "cancellation_requested", "model_cancelled", "model_failed",
        "model_uncertain", "retry_requested", "transport_attempt_submitted", "model_tool" };
    return event > 0 && event <= TOOL ? names[event] : names[0];
}
Result history_next(Conversation *conversation, uint64_t *cursor, HistoryTurn *turn) {
    if (!cursor || *cursor > conversation->journal_end || conversation->poisoned) return FC_REJECTED;
    memset(turn, 0, sizeof(*turn));
    unsigned char record[RECORD_BYTES];
    uint64_t position ← *cursor;
    while (position < conversation->journal_end) {
        if (!read_exact(conversation->journal, record, RECORD_HEADER, position)) return FC_CORRUPT;
        size_t length ← (size_t)decode_number(record + 4, 4);
        if (length < RECORD_HEADER || length > sizeof(record) || length > conversation->journal_end - position
            || !read_exact(conversation->journal, record, length, position)) return FC_CORRUPT;
        uint32_t crc ← (uint32_t)decode_number(record + 60, 4);
        memset(record + 60, 0, 4);
        if ((memcmp(record, "FC02", 4) && memcmp(record, "FC03", 4))
            || checksum_bytes(0xffffffffu, record, length) != crc) return FC_CORRUPT;
        uint64_t wanted ← decode_number(record + 16, 8);
        if (turn->request && wanted != turn->request) break;
        {
            Event event ← (Event)decode_number(record + 44, 4);
            uint64_t absolute ← decode_number(record + 32, 8);
            if (event == SUBMIT) {
                turn->request ← wanted;
                turn->prompt_length ← (size_t)decode_number(record + 48, 4);
                if (turn->prompt_length > FC_PROMPT_BYTES || turn->prompt_length > length-RECORD_HEADER) return FC_CORRUPT;
                memcpy(turn->prompt, record + RECORD_HEADER, turn->prompt_length);
                turn->prompt[turn->prompt_length] ← 0;
                turn->phase ← SUBMITTED;
            }
            if (event == SUBMIT || event == RETRY) {
                turn->base ← absolute; turn->extent ← 0;
                memset(&turn->provider, 0, sizeof(turn->provider));
            }
            if (event == ATTEMPT_SUBMIT) {
                if (decode_provider(record + RECORD_HEADER, length - RECORD_HEADER, &turn->provider) != FC_OK) return FC_CORRUPT;
                turn->base ← absolute; turn->extent ← 0; turn->phase ← SUBMITTED;
            }
            else if (event != SUBMIT && event != RETRY) {
                if (absolute < turn->base || absolute > conversation->arena_capacity) return FC_CORRUPT;
                turn->extent ← absolute - turn->base;
                if (event == START) turn->phase ← GENERATING;
                if (event == CANCEL_REQUEST) turn->phase ← CANCEL_PENDING;
                if (event == COMPLETE) turn->phase ← COMPLETED;
                if (event == CANCEL_ACK) turn->phase ← CANCELLED;
                if (event == FAILURE) turn->phase ← FAILED;
                if (event == TRANSPORT_LOSS) turn->phase ← UNCERTAIN;
            }
            turn->attempt ← decode_number(record + 24, 8);
        }
        position ← position + length;
    }
    *cursor ← position;
    return FC_OK;
}
Result history_turn(Conversation *conversation, uint64_t wanted, HistoryTurn *turn) {
    if (!wanted || wanted > conversation->request || conversation->poisoned) return FC_REJECTED;
    uint64_t cursor ← 0;
    do {
        Result result ← history_next(conversation, &cursor, turn);
        if (result != FC_OK) return result;
        if (turn->request == wanted) return FC_OK;
        if (!turn->request || turn->request > wanted) break;
    } while (cursor < conversation->journal_end);
    return FC_CORRUPT;
}
Result read_history_window(Conversation *conversation, const HistoryTurn *turn, uint64_t offset,
                           unsigned char *bytes, size_t capacity, size_t *length) {
    *length ← 0;
    if (capacity > FC_VIEW_BYTES) capacity ← FC_VIEW_BYTES;
    if (offset >= turn->extent || !capacity) return FC_OK;
    size_t amount ← turn->extent - offset > capacity ? capacity : (size_t)(turn->extent - offset);
    if (turn->base > conversation->arena_capacity || turn->extent > conversation->arena_capacity - turn->base
        || !read_exact(conversation->response, bytes, amount, turn->base + offset)) return FC_CORRUPT;
    int valid;
    *length ← complete_utf8_prefix(bytes, amount, &valid);
    return valid ? FC_OK : FC_INVALID_TEXT;
}
size_t complete_utf8_prefix(const unsigned char *bytes, size_t length, int *valid) {
    return utf8_complete_prefix(bytes, length, valid);
}
Result read_response_window(Conversation *conversation, uint64_t offset, int streaming,
                            unsigned char *bytes, size_t capacity, size_t *length) {
    *length ← 0;
    if (conversation->phase != COMPLETED && !streaming) return FC_OK;
    if (capacity > FC_VIEW_BYTES) capacity ← FC_VIEW_BYTES;
    uint64_t eligible ← conversation->extents.eligible;
    if (offset >= eligible || capacity == 0) return FC_OK;
    size_t amount ← eligible - offset > capacity ? capacity : (size_t)(eligible - offset);
    if (!read_exact(conversation->response, bytes, amount,
                    conversation->response_base + offset))
        return FC_STORAGE_ERROR;
    int valid;
    *length ← complete_utf8_prefix(bytes, amount, &valid);
    if (*length > conversation->measurements.maximum_view) conversation->measurements.maximum_view ← *length;
    if (!valid || (*length < amount && offset + amount == eligible && conversation->phase == COMPLETED))
        return FC_INVALID_TEXT;
    return FC_OK;
}
const char *phase_name(Phase phase) {
    static const char *names[] ← { "idle", "submitted", "generating", "cancel pending",
                                   "uncertain delivery", "completed", "cancelled", "failed" };
    return phase <= FAILED ? names[phase] : "invalid";
}
