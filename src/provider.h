#ifndef FASTCHAT_PROVIDER_H
#define FASTCHAT_PROVIDER_H
#include "conversation.h"
#include <sys/types.h>
enum { FC_PROVIDER_BYTES ← 8192, FC_JSON_TOKENS ← 256 };
typedef enum { PROVIDER_CHAT_COMPLETIONS, PROVIDER_RESPONSES } ProviderRequestFormat;
typedef struct {
    Conversation *conversation;
    uint64_t request, attempt;
    unsigned char pending[FC_PROVIDER_BYTES];
    size_t length, written;
    char tool[FC_PROMPT_BYTES];
    size_t tool_length;
    Event terminal;
    int poisoned;
} Provider;
void provider_open(Provider *, Conversation *);
Result provider_record(Provider *, const char *json, size_t length);
Result provider_resume(Provider *);
Result provider_terminal(Provider *, Event);
Result provider_decode_fixture_text(const unsigned char *, size_t, unsigned char *, size_t *);
/* Credential-free request adaptation. Authorization belongs to transport. */
Result provider_request_body(const char *model, const char *prompt, size_t length,
                             char *body, size_t capacity, size_t *written);
Result provider_request_body_for(ProviderRequestFormat, const char *model, const char *prompt,
                                 size_t length, char *body, size_t capacity, size_t *written);
/* Canonical durable history, bounded by the caller's wire-body capacity.
   Refusal never returns a partial body as a successful request. */
Result provider_conversation_body_for(ProviderRequestFormat, const char *model, Conversation *,
                                     char *body, size_t capacity, size_t *written);
/* Borrowed during a synchronous send. The caller captures the owner, identities
   and original text when it starts assembly, and supplies the saved outgoing
   text on explicit retry. Authorization and routing remain separate. */
typedef enum {
    PROVIDER_APPEND_PREPARED_MESSAGE,
    PROVIDER_COMPLETE_PREPARED_CONTEXT
} ProviderHandoffMode;
typedef struct {
    dev_t journal_device;
    ino_t journal_inode;
    uint64_t request, attempt;
    const char *original, *outgoing;
    size_t original_length, outgoing_length;
    ProviderHandoffMode mode;
} ProviderHandoff;
Result provider_bind_handoff(const Conversation *, ProviderHandoff *);
Result provider_conversation_body_with_handoff(ProviderRequestFormat, const char *model, Conversation *,
                                              const ProviderHandoff *, char *, size_t, size_t *);
#endif
