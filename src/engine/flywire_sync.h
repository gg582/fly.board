#ifndef ENGINE_FLYWIRE_SYNC_H
#define ENGINE_FLYWIRE_SYNC_H

#include <stdbool.h>
#include <stddef.h>
#include <cwist/net/http/http.h>

/* Read by fly-autoupdate: align this checkout with the latest release. */
#define FLYWIRE_SYNC_REQUEST_PATH "data/.autoupdate.sync"
/* Read by the FlyWire thread: look for missing files now. */
#define FLYWIRE_RESCAN_PATH "data/.flywire_rescan"

typedef struct {
    int from;         /* nodes= index of the sender */
    int to;           /* nodes= index of the intended receiver */
    long long ts_ms;  /* sender's wall clock */
} flywire_sync_msg_t;

/* Encrypt/decrypt a sync request with a key derived from the cluster token
 * (AES-256-GCM). The sealed form is hex text. */
bool flywire_sync_seal(const flywire_sync_msg_t *msg, char *out, size_t out_size);
bool flywire_sync_open(const char *sealed, flywire_sync_msg_t *msg);

/* POST /flywire/sync: a peer asks this node to align itself. */
void handler_flywire_sync(cwist_http_request *req, cwist_http_response *res);

/* fly_board --flywire-sync: ask every other node. Returns an exit code. */
int flywire_sync_cli(void);

#endif
