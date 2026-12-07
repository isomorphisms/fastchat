#ifndef FASTCHAT_PAULY_SEND_H
#define FASTCHAT_PAULY_SEND_H
#include "transport_boundary.h"
#include "pauly-config.h"
Result pauly_submit(Conversation *, const char *, size_t, const AttemptProvider *, const PaulyConfig *);
Result pauly_send(TransportBoundary *, const char *, const char *);
#endif
