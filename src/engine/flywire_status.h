#ifndef ENGINE_FLYWIRE_STATUS_H
#define ENGINE_FLYWIRE_STATUS_H

#include <stdbool.h>
#include <cjson/cJSON.h>
#include <cwist/net/http/http.h>

/* FlyWire node status: every node keeps a small JSON report of its own
 * health (role, version, sync lag, files missing on disk, last fetch error,
 * last autoupdate cycle) in data/flywire/self.json. Replicas send it to the
 * primary on each feed poll (X-FlyWire-Node-Status); the primary keeps one
 * file per reporting node under data/flywire/peers/ and returns every report
 * in the feed, which replicas keep in data/flywire/view.json. The admin
 * dashboard can then show every node from whichever node serves it. */

/* ---- FlyWire thread (supervisor process) ---- */

/* Outcome of one replica feed poll; @p error is NULL on success. */
void flywire_status_note_feed(bool ok, const char *error, long long latest_seq);
/* Outcome of one missing-file fetch. */
void flywire_status_note_fetch(int file_id, bool ok, int curl_rc, long http_status);
/* Refresh and persist this node's report when due (rate-limited inside:
 * the report every 15 s, the missing-file count every 5 min). */
void flywire_status_tick(void);
/* Compact JSON of the last persisted report, for the feed poll header.
 * Returns a malloc'd string the caller frees, or NULL. */
char *flywire_status_header_value(void);
/* Replica: keep the primary's view of every node from a feed response. */
void flywire_status_store_view(cJSON *nodes);
/* Non-cluster primary: start the thread that keeps self.json fresh. */
bool flywire_status_start_primary_thread(void);

/* ---- Request handlers (worker processes) ---- */

/* Primary feed handler: store the report a replica attached, if any. */
void flywire_status_record_peer(cwist_http_request *req);
/* Primary feed handler: every known node report (own first), for the feed. */
cJSON *flywire_status_nodes_for_feed(void);
/* Admin dashboard: every node report visible from this node, own first.
 * Each entry gains "self" (bool) and "age" (seconds since the report). */
cJSON *flywire_status_nodes_view(void);

#endif
