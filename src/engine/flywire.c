#define _POSIX_C_SOURCE 200809L
#include "engine/bdr.h"
#include "engine/flywire.h"
#include "engine/flywire_cluster.h"
#include "engine/flywire_anti_entropy.h"
#include "engine/flywire_status.h"
#include "engine/flywire_sync.h"
#include "engine/forkgate.h"
#include "auth/auth.h"
#include "db/db.h"
#include "db/db_internal.h"
#include "db/db_portability.h"
#include "db/db_sync_anti_entropy.h"
#include "config/config.h"
#include "utils/utils.h"
#include "utils/post_schedule.h"
#include <cwist/core/log.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/http/http.h>
#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <curl/header.h>
#include <openssl/crypto.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <ctype.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <stdint.h>
#define CWIST_INTERCEPT_MALLOC
#include <cwist/core/mem/intercept.h>

/* FlyWire: primary/replica site synchronization.
 *
 * Primary: every content mutation appends a row to sync_journal
 * (src/db/db_sync.c) and serves GET /flywire/feed?since=<seq> to replicas
 * that present the shared token.
 *
 * Replica: a background loop in the supervisor process polls the feed every
 * poll_seconds, applies each row idempotently (upserts are full-row snapshots
 * keyed by the row id, so re-applying is harmless), and advances the
 * checkpoint marker data/.flywire_seq after every row. A replica is
 * read-only: global_middleware rejects mutating methods (handlers.c).
 *
 * File bytes (Phase 2): when a "file" upsert arrives whose file_path is set
 * but missing on disk (or a different size than the row says), the id is
 * queued and fetched with a plain HTTPS GET of /file/download/<id>
 * (Range-resumed, token-authenticated) into <file_path>.part, renamed into
 * place only once the body is a 2xx of the expected size. This
 * universal mechanism always works; a TASFA server-side pull can replace it
 * later (the TASFA JS client path is src/handlers/tasfa/download.c).
 * Profile images follow users.profile_pic URLs through the same temporary-file
 * mechanism, including the protected local administrator account.
 *
 * NOTE: view_count and download_count counters are not synced. */

#define FLYWIRE_SEQ_PATH "data/.flywire_seq"
#define FLYWIRE_FEED_LIMIT 5000
#define FLYWIRE_PENDING_MAX 64

static const char FLYWIRE_SEQ_TMP[] = "data/.flywire_seq.tmp";

/* ---- Checkpoint marker ---- */

long long flywire_checkpoint_read(void) {
    FILE *f = fopen(FLYWIRE_SEQ_PATH, "r");
    if (!f) return 0;
    long long v = 0;
    if (fscanf(f, "%lld", &v) != 1) v = 0;
    fclose(f);
    if (v < 0) v = 0;
    return v;
}

bool flywire_checkpoint_write(long long seq) {
    FILE *f = fopen(FLYWIRE_SEQ_TMP, "w");
    if (!f) return false;
    fprintf(f, "%lld\n", seq);
    if (fclose(f) != 0) return false;
    return rename(FLYWIRE_SEQ_TMP, FLYWIRE_SEQ_PATH) == 0;
}

/* Constant-time token comparison (never strcmp on a secret). */
static bool flywire_token_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t a_len = strlen(a);
    size_t b_len = strlen(b);
    if (a_len != b_len) return false;
    return CRYPTO_memcmp(a, b, a_len) == 0;
}

bool flywire_request_authorized(cwist_http_request *req) {
    if (!req) return false;
    const char *want = flywire_token();
    if (!want || !want[0]) return false;
    const char *token = cwist_http_header_get(req->headers, "X-FlyWire-Token");
    return token && token[0] && flywire_token_eq(token, want);
}

/* Point @p curl at <path_and_query> on the current primary: in a failover
 * cluster, whichever node holds the role now; otherwise primary_url. Returns
 * a list to free after the transfer (may be NULL). */
static struct curl_slist *flywire_route_primary(CURL *curl, const char *path_and_query) {
    if (flywire_cluster_active())
        return flywire_curl_target(curl, flywire_cluster_current_primary(), path_and_query);
    char url[2048];
    const char *base = flywire_primary_url();
    size_t bl = strlen(base);
    snprintf(url, sizeof(url), "%.*s%s", (int)(bl > 0 && base[bl - 1] == '/' ? bl - 1 : bl), base, path_and_query);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    return NULL;
}

/* ---- Site version (advertised in the feed for auto-upgrade) ---- */

/* Journal-row gap (primary's MAX(seq) minus the applied checkpoint) at which
 * a replica logs a WARN. Normal poll cadence keeps this near zero; a large
 * gap means the replica is silently serving stale content. */
static long long flywire_lag_alert_rows(void) {
    static long long cached = -1;
    if (cached < 0) {
        const char *v = getenv("FLYWIRE_LAG_ALERT_ROWS");
        long parsed = (v && v[0]) ? strtol(v, NULL, 10) : 200;
        cached = (parsed > 0) ? parsed : 200;
    }
    return cached;
}

/* Resolved lazily on first use and cached in a static: data/.flywire_version
 * if present, else `git rev-parse --short HEAD` when running from a git
 * checkout, else "unknown". */
const char *flywire_site_version(void) {
    static char version[64] = {0};
    static bool resolved = false;
    if (resolved) return version;
    resolved = true;

    FILE *f = fopen("data/.flywire_version", "r");
    if (f) {
        if (fgets(version, sizeof(version), f)) {
            size_t n = strlen(version);
            while (n > 0 && isspace((unsigned char)version[n - 1])) version[--n] = '\0';
        }
        fclose(f);
        if (version[0]) return version;
    }

    struct stat st;
    if (stat(".git", &st) == 0) {
        int pfd[2];
        if (pipe(pfd) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                close(pfd[0]);
                if (dup2(pfd[1], STDOUT_FILENO) < 0) _exit(127);
                close(pfd[1]);
                int devnull = open("/dev/null", O_RDWR);
                if (devnull >= 0) {
                    dup2(devnull, STDIN_FILENO);
                    dup2(devnull, STDERR_FILENO);
                    if (devnull > STDERR_FILENO) close(devnull);
                }
                char *argv[] = {"git", "rev-parse", "--short", "HEAD", NULL};
                execvp("git", argv);
                _exit(127);
            }
            close(pfd[1]);
            if (pid > 0) {
                size_t total = 0;
                while (total + 1 < sizeof(version)) {
                    ssize_t r = read(pfd[0], version + total, sizeof(version) - 1 - total);
                    if (r < 0 && errno == EINTR) continue;
                    if (r <= 0) break;
                    total += (size_t)r;
                }
                version[total] = '\0';
                close(pfd[0]);
                int status = 0;
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                    size_t n = strlen(version);
                    while (n > 0 && isspace((unsigned char)version[n - 1])) version[--n] = '\0';
                    if (version[0]) return version;
                }
                version[0] = '\0';
            } else {
                close(pfd[0]);
            }
        }
    }
    snprintf(version, sizeof(version), "%s", "unknown");
    return version;
}

/* ---- Replica auto-upgrade ---- */

static char g_upgrade_spawned_for[64] = {0};

/* Spawn ./flywire-upgrade.sh detached (double fork like backup_spawn()). The
 * script does git pull/build/restart; the C code never runs git or make
 * itself. At most one spawn per primary version: g_upgrade_spawned_for
 * remembers the version we already tried, so a failed upgrade is retried
 * only when the primary moves to yet another version. */
static void flywire_maybe_auto_upgrade(const char *primary_version) {
    if (!primary_version || !primary_version[0]) return;
    const char *local = flywire_site_version();
    if (strcmp(primary_version, local) == 0) return;
    if (!flywire_auto_upgrade()) return;
    if (strcmp(g_upgrade_spawned_for, primary_version) == 0) return;
    struct stat st;
    if (stat("./flywire-upgrade.sh", &st) != 0 || !S_ISREG(st.st_mode) || !(st.st_mode & S_IXUSR)) {
        CWIST_LOG_WARN("FlyWire: primary runs version %s, local %s, but ./flywire-upgrade.sh "
                       "is missing or not executable; not upgrading", primary_version, local);
        snprintf(g_upgrade_spawned_for, sizeof(g_upgrade_spawned_for), "%s", primary_version);
        return;
    }
    snprintf(g_upgrade_spawned_for, sizeof(g_upgrade_spawned_for), "%s", primary_version);
    CWIST_LOG_INFO("FlyWire: primary runs version %s, local %s - spawning flywire-upgrade.sh",
                   primary_version, local);
    pid_t pid = fork();
    if (pid < 0) {
        CWIST_LOG_ERROR("FlyWire: fork for flywire-upgrade.sh failed: %s", strerror(errno));
        return;
    }
    if (pid == 0) {
        if (fork() != 0) _exit(0);
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
        if (close_range(3, ~0U, 0) != 0) {
            for (int fd = 3; fd < 65536; fd++) close(fd);
        }
        execl("/bin/sh", "sh", "./flywire-upgrade.sh", (char *)NULL);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
}


/* ---- Feed endpoint (primary side) ---- */

static void flywire_send_json(cwist_http_response *res, cJSON *obj, int status) {
    char *body = obj ? cJSON_PrintUnformatted(obj) : NULL;
    res->status_code = status;
    cwist_http_header_add(&res->headers, "Content-Type", "application/json; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-store");
    cwist_sstring_assign(res->body, body ? body : "{}");
    free(body);
}

/* GET /flywire/feed?since=<seq>&limit=<n> (token via X-FlyWire-Token header
 * or ?token= for curl debugging). Primary mode only; anything else 404s.
 * Immediate response, no long-poll: replicas poll every couple of seconds. */
void flywire_appearance_digest(char *out, size_t out_size);
void flywire_appearance_note_primary(const char *digest);
void flywire_appearance_sync(void);

void handler_flywire_feed(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    if (!flywire_is_primary()) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not found");
        return;
    }
    const char *token = cwist_http_header_get(req->headers, "X-FlyWire-Token");
    if (!token || !token[0]) token = cwist_query_map_get(req->query_params, "token");
    if (!flywire_token_eq(token ? token : "", flywire_token())) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "unauthorized");
        flywire_send_json(res, err, CWIST_HTTP_UNAUTHORIZED);
        cJSON_Delete(err);
        return;
    }
    flywire_status_record_peer(req);

    long long since = 0;
    const char *since_s = cwist_query_map_get(req->query_params, "since");
    if (since_s && since_s[0]) since = atoll(since_s);
    if (since < 0) since = 0;
    int limit = 500;
    const char *limit_s = cwist_query_map_get(req->query_params, "limit");
    if (limit_s && limit_s[0]) limit = atoi(limit_s);
    if (limit < 1) limit = 500;
    if (limit > 5000) limit = 5000;

    sqlite3 *conn = fly_db_conn(req->db);

    /* Gap detection: if the requested checkpoint fell off the 7-day purge
     * window, the replica cannot catch up from the feed anymore. */
    long long min_seq = 0;
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(conn, "SELECT MIN(seq) FROM sync_journal", -1, &st, NULL) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) {
                min_seq = sqlite3_column_int64(st, 0);
            }
            sqlite3_finalize(st);
        }
    }
    if (since > 0 && min_seq > 0 && since < min_seq - 1) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "journal_purged");
        flywire_send_json(res, err, CWIST_HTTP_OK);
        cJSON_Delete(err);
        return;
    }

    cJSON *doc = cJSON_CreateObject();
    cJSON_AddBoolToObject(doc, "ok", true);
    cJSON *rows = cJSON_AddArrayToObject(doc, "rows");
    long long next_since = since;
    const char *sql = "SELECT seq, entity, entity_id, op, payload FROM sync_journal WHERE seq>? ORDER BY seq LIMIT ?";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, since);
        sqlite3_bind_int(st, 2, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            cJSON *row = cJSON_CreateObject();
            long long seq = sqlite3_column_int64(st, 0);
            cJSON_AddNumberToObject(row, "seq", (double)seq);
            cJSON_AddStringToObject(row, "entity", (const char *)sqlite3_column_text(st, 1));
            cJSON_AddNumberToObject(row, "id", sqlite3_column_int(st, 2));
            cJSON_AddStringToObject(row, "op", (const char *)sqlite3_column_text(st, 3));
            const char *payload = (const char *)sqlite3_column_text(st, 4);
            cJSON *pj = (payload && payload[0]) ? cJSON_Parse(payload) : NULL;
            if (pj) cJSON_AddItemToObject(row, "payload", pj);
            else cJSON_AddObjectToObject(row, "payload");
            cJSON_AddItemToArray(rows, row);
            next_since = seq;
        }
        sqlite3_finalize(st);
    }
    cJSON_AddNumberToObject(doc, "next_since", (double)next_since);
    /* Replica drift monitoring: advertise the newest journal row so a
     * replica can tell "caught up" from "primary is far ahead". */
    long long latest_seq = next_since;
    {
        sqlite3_stmt *st2 = NULL;
        if (sqlite3_prepare_v2(conn, "SELECT MAX(seq) FROM sync_journal", -1, &st2, NULL) == SQLITE_OK) {
            if (sqlite3_step(st2) == SQLITE_ROW && sqlite3_column_type(st2, 0) != SQLITE_NULL)
                latest_seq = sqlite3_column_int64(st2, 0);
            sqlite3_finalize(st2);
        }
    }
    cJSON_AddNumberToObject(doc, "latest_seq", (double)latest_seq);
    cJSON_AddStringToObject(doc, "version", flywire_site_version());
    {
        char digest[32];
        flywire_appearance_digest(digest, sizeof(digest));
        cJSON_AddStringToObject(doc, "appearance", digest);
    }
    if (flywire_cluster_active()) cJSON_AddNumberToObject(doc, "epoch", (double)flywire_cluster_epoch());
    cJSON_AddItemToObject(doc, "nodes", flywire_status_nodes_for_feed());
    flywire_send_json(res, doc, CWIST_HTTP_OK);
    cJSON_Delete(doc);
}

/* ---- Optional deterministic mutation-union anti-entropy ---- */

bool flywire_anti_entropy_enabled(void) {
    const char *value = getenv("FLYWIRE_ANTI_ENTROPY");
    return value && strcmp(value, "1") == 0;
}

void handler_flywire_anti_entropy(cwist_http_request *req, cwist_http_response *res) {
    if (!flywire_cluster_active() || !flywire_anti_entropy_enabled()) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not found");
        return;
    }
    if (!flywire_request_authorized(req)) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "unauthorized");
        flywire_send_json(res, err, CWIST_HTTP_UNAUTHORIZED);
        cJSON_Delete(err);
        return;
    }
    const char *cursor = cwist_query_map_get(req->query_params, "cursor");
    int limit = 200;
    const char *limit_s = cwist_query_map_get(req->query_params, "limit");
    if (limit_s && limit_s[0]) limit = atoi(limit_s);
    if (limit < 1) limit = 200;
    if (limit > 500) limit = 500;

    sqlite3 *conn = fly_db_conn(req->db);
    if (!db_sync_anti_entropy_init(conn)) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "mutation_log_unavailable");
        flywire_send_json(res, err, CWIST_HTTP_INTERNAL_SERVER_ERROR);
        cJSON_Delete(err);
        return;
    }
    cJSON *doc = cJSON_CreateObject();
    cJSON_AddBoolToObject(doc, "ok", true);
    cJSON *rows = cJSON_AddArrayToObject(doc, "rows");
    sqlite3_stmt *st = NULL;
    const char *sql = "SELECT mutation_id,entity,entity_id,op,payload,changed_at,payload_hash FROM sync_mutation_log "
                      "WHERE mutation_id>? ORDER BY mutation_id LIMIT ?";
    char next_cursor[129] = {0};
    if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, cursor ? cursor : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, limit + 1);
        int count = 0;
        while (sqlite3_step(st) == SQLITE_ROW && count < limit) {
            const char *mutation_id = (const char *)sqlite3_column_text(st, 0);
            cJSON *row = cJSON_CreateObject();
            cJSON_AddStringToObject(row, "mutation_id", mutation_id);
            cJSON_AddStringToObject(row, "entity", (const char *)sqlite3_column_text(st, 1));
            cJSON_AddNumberToObject(row, "id", sqlite3_column_int(st, 2));
            cJSON_AddStringToObject(row, "op", (const char *)sqlite3_column_text(st, 3));
            const char *payload = (const char *)sqlite3_column_text(st, 4);
            cJSON *parsed = payload && payload[0] ? cJSON_Parse(payload) : NULL;
            if (parsed) cJSON_AddItemToObject(row, "payload", parsed);
            else cJSON_AddObjectToObject(row, "payload");
            cJSON_AddNumberToObject(row, "changed_at", (double)sqlite3_column_int64(st, 5));
            cJSON_AddStringToObject(row, "payload_hash", (const char *)sqlite3_column_text(st, 6));
            cJSON_AddItemToArray(rows, row);
            snprintf(next_cursor, sizeof(next_cursor), "%s", mutation_id);
            count++;
        }
        cJSON_AddBoolToObject(doc, "has_more", count == limit && sqlite3_step(st) == SQLITE_ROW);
        sqlite3_finalize(st);
    } else {
        cJSON_AddBoolToObject(doc, "has_more", false);
    }
    cJSON_AddStringToObject(doc, "next_cursor", next_cursor);
    flywire_send_json(res, doc, CWIST_HTTP_OK);
    cJSON_Delete(doc);
}

/* ---- Entity -> table mapping ---- */

typedef enum {
    FLYWIRE_DB_MAIN,     /* data/blog.db */
    FLYWIRE_DB_COMMENTS, /* data/comments.db */
    FLYWIRE_DB_TREE,     /* data/board_tree.db */
} flywire_db_kind;

typedef struct {
    const char *entity;
    const char *table;
    flywire_db_kind db;
    bool special;        /* payload is not a plain row snapshot */
} flywire_entity_t;

static const flywire_entity_t k_entities[] = {
    { "post",       "posts",           FLYWIRE_DB_MAIN,     false },
    { "board",      "boards",          FLYWIRE_DB_MAIN,     false },
    { "board_perm", "board_permissions", FLYWIRE_DB_MAIN,   true  },
    { "board_delegation", "board_delegations", FLYWIRE_DB_MAIN, false },
    { "file",       "files",           FLYWIRE_DB_MAIN,     false },
    { "series",     "series",          FLYWIRE_DB_MAIN,     false },
    { "tag",        "tags",            FLYWIRE_DB_MAIN,     false },
    { "tag_link",   "post_tags",       FLYWIRE_DB_MAIN,     true  },
    { "vote",       "post_votes",      FLYWIRE_DB_MAIN,     false },
    { "vote_anon",  "post_votes_anon", FLYWIRE_DB_MAIN,     false },
    { "i18n",       "i18n",            FLYWIRE_DB_MAIN,     true  },
    { "comment",    "comments",        FLYWIRE_DB_COMMENTS, false },
    { "board_tree", "board_tree",      FLYWIRE_DB_TREE,     false },
    { "user",       "users",           FLYWIRE_DB_MAIN,     false },
    { "email",      "emails",          FLYWIRE_DB_MAIN,     false },
    { "guestbook",  "guestbook",       FLYWIRE_DB_MAIN,     false },
    { "bookmark",   "bookmarks",       FLYWIRE_DB_MAIN,     false },
    { "user_block", "user_blocks",     FLYWIRE_DB_MAIN,     false },
};

static const flywire_entity_t *flywire_entity(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof(k_entities) / sizeof(k_entities[0]); i++) {
        if (strcmp(k_entities[i].entity, name) == 0) return &k_entities[i];
    }
    return NULL;
}

static sqlite3 *flywire_conn(flywire_db_kind kind) {
    switch (kind) {
        case FLYWIRE_DB_COMMENTS: return db_comment_conn();
        case FLYWIRE_DB_TREE:     return db_board_tree_conn();
        default:                  return NULL; /* caller passes the main conn */
    }
}

/* Column whitelist cache: INSERT OR REPLACE only touches columns that exist
 * in the target table, so a payload from a newer primary cannot break an
 * older replica (unknown keys are dropped defensively). */
#define FLYWIRE_COLS_MAX 32
typedef struct {
    char name[FLYWIRE_COLS_MAX][48];
    int n;
    bool loaded;
} flywire_cols_t;

static pthread_mutex_t g_cols_mtx = PTHREAD_MUTEX_INITIALIZER;
static flywire_cols_t g_cols[16];

static flywire_cols_t *flywire_cols_slot(const char *table) {
    static const struct { const char *t; int slot; } map[] = {
        { "posts", 0 }, { "boards", 1 }, { "files", 2 }, { "series", 3 },
        { "tags", 4 }, { "post_votes", 5 }, { "post_votes_anon", 6 },
        { "comments", 7 }, { "board_tree", 8 }, { "users", 9 },
        { "emails", 10 }, { "guestbook", 11 }, { "board_delegations", 12 },
        { "bookmarks", 13 }, { "user_blocks", 14 },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcmp(map[i].t, table) == 0) return &g_cols[map[i].slot];
    }
    return NULL;
}

static bool flywire_table_cols(sqlite3 *conn, const char *table, flywire_cols_t *out) {
    if (out->loaded) return true;
    char sql[128];
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK) return false;
    out->n = 0;
    while (sqlite3_step(st) == SQLITE_ROW && out->n < FLYWIRE_COLS_MAX) {
        const char *name = (const char *)sqlite3_column_text(st, 1);
        if (!name) continue;
        snprintf(out->name[out->n], sizeof(out->name[out->n]), "%s", name);
        out->n++;
    }
    sqlite3_finalize(st);
    out->loaded = out->n > 0;
    return out->loaded;
}

/* Generic idempotent upsert of a full-row snapshot. The payload object keys
 * are used as column names (filtered against the real table columns); the
 * row id inside the payload preserves the primary's id. ON CONFLICT DO
 * UPDATE is used instead of INSERT OR REPLACE: REPLACE is a DELETE+INSERT
 * and would fire ON DELETE CASCADE on child rows (post_votes, post_tags)
 * that the primary did not touch. */
static bool flywire_apply_upsert(sqlite3 *conn, const flywire_entity_t *e, cJSON *payload) {
    if (!conn || !e || !payload || !cJSON_IsObject(payload)) return false;
    flywire_cols_t *cols = flywire_cols_slot(e->table);
    if (!cols) return false;
    pthread_mutex_lock(&g_cols_mtx);
    bool have = flywire_table_cols(conn, e->table, cols);
    pthread_mutex_unlock(&g_cols_mtx);
    if (!have) {
        CWIST_LOG_ERROR("flywire: no columns for table %s", e->table);
        return false;
    }

    const char *key_col = strcmp(e->entity, "board_tree") == 0 ? "board_id" : "id";

    char sql[2048];
    size_t off = (size_t)snprintf(sql, sizeof(sql), "INSERT INTO %s (", e->table);
    int col_count = 0;
    bool has_key = false;
    for (int i = 0; i < cols->n; i++) {
        cJSON *v = cJSON_GetObjectItem(payload, cols->name[i]);
        if (!v) continue; /* column absent from snapshot: keep default */
        if (strcmp(cols->name[i], key_col) == 0) has_key = true;
        if (col_count > 0 && off < sizeof(sql) - 64) off += (size_t)snprintf(sql + off, sizeof(sql) - off, ",");
        off += (size_t)snprintf(sql + off, sizeof(sql) - off, "%s", cols->name[i]);
        col_count++;
    }
    if (col_count == 0 || !has_key) return false;
    off += (size_t)snprintf(sql + off, sizeof(sql) - off, ") VALUES (");
    for (int i = 0; i < col_count && off < sizeof(sql) - 4; i++) {
        off += (size_t)snprintf(sql + off, sizeof(sql) - off, i == col_count - 1 ? "?" : "?,");
    }
    off += (size_t)snprintf(sql + off, sizeof(sql) - off, ") ON CONFLICT(%s) DO UPDATE SET ", key_col);
    bool first_set = true;
    for (int i = 0; i < cols->n; i++) {
        cJSON *v = cJSON_GetObjectItem(payload, cols->name[i]);
        if (!v || strcmp(cols->name[i], key_col) == 0) continue;
        if (!first_set && off < sizeof(sql) - 64) off += (size_t)snprintf(sql + off, sizeof(sql) - off, ",");
        off += (size_t)snprintf(sql + off, sizeof(sql) - off, "%s=excluded.%s", cols->name[i], cols->name[i]);
        first_set = false;
    }
    if (first_set) {
        /* Only the key column was present: nothing to update. */
        off += (size_t)snprintf(sql + off, sizeof(sql) - off, "%s=%s", key_col, key_col);
    }

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK) {
        CWIST_LOG_ERROR("flywire: upsert prepare failed on %s: %s", e->table, sqlite3_errmsg(conn));
        return false;
    }
    int idx = 1;
    for (int i = 0; i < cols->n; i++) {
        cJSON *v = cJSON_GetObjectItem(payload, cols->name[i]);
        if (!v) continue;
        if (cJSON_IsNumber(v)) {
            sqlite3_bind_double(st, idx++, v->valuedouble);
        } else if (cJSON_IsString(v) && v->valuestring) {
            sqlite3_bind_text(st, idx++, v->valuestring, -1, SQLITE_TRANSIENT);
        } else {
            sqlite3_bind_null(st, idx++);
        }
    }
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE;
}

/* file_path, thumb_path and preview_path of a files row, for removing the
 * replica's local copies once the row is deleted. */
static void flywire_file_local_paths(sqlite3 *conn, int id, char out[3][PATH_MAX]) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(conn, "SELECT file_path, thumb_path, preview_path FROM files WHERE id=?",
                           -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int(st, 1, id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        for (int i = 0; i < 3; i++) {
            const char *v = (const char *)sqlite3_column_text(st, i);
            if (v) snprintf(out[i], PATH_MAX, "%s", v);
        }
        /* The preview of a non-media file is the file itself. */
        if (out[2][0] && strcmp(out[2], out[0]) == 0) out[2][0] = '\0';
    }
    sqlite3_finalize(st);
}

static bool flywire_apply_delete(sqlite3 *conn, const flywire_entity_t *e, int entity_id, cJSON *payload) {
    if (!conn || !e || entity_id <= 0) return false;
    char sql[256];
    if (strcmp(e->entity, "board_perm") == 0 && payload) {
        int board_id = cJSON_GetObjectItem(payload, "board_id") ? cJSON_GetObjectItem(payload, "board_id")->valueint : entity_id;
        int user_id = cJSON_GetObjectItem(payload, "user_id") ? cJSON_GetObjectItem(payload, "user_id")->valueint : 0;
        snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE board_id=? AND user_id=?", e->table);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, board_id);
        sqlite3_bind_int(st, 2, user_id);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    }
    if (strcmp(e->entity, "tag_link") == 0 && payload) {
        int post_id = cJSON_GetObjectItem(payload, "post_id") ? cJSON_GetObjectItem(payload, "post_id")->valueint : entity_id;
        snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE post_id=?", e->table);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, post_id);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    }
    if (strcmp(e->entity, "i18n") == 0 && payload) {
        const char *kind = cJSON_GetObjectItem(payload, "kind") && cJSON_IsString(cJSON_GetObjectItem(payload, "kind"))
                               ? cJSON_GetObjectItem(payload, "kind")->valuestring : "post";
        snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE kind=? AND item_id=?", e->table);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, kind, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, entity_id);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    }
    const char *key_col = strcmp(e->entity, "board_tree") == 0 ? "board_id" : "id";
    snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE %s=?", e->table, key_col);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK) return false;
    sqlite3_bind_int(st, 1, entity_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE;
}

/* Special non-row payloads. */
static bool flywire_apply_special(sqlite3 *conn, const flywire_entity_t *e, const char *op, int entity_id, cJSON *payload) {
    if (!conn || !e || !payload) return false;
    char sql[256];
    sqlite3_stmt *st = NULL;
    int rc = SQLITE_ERROR;
    if (strcmp(e->entity, "board_perm") == 0) {
        int board_id = cJSON_GetObjectItem(payload, "board_id") ? cJSON_GetObjectItem(payload, "board_id")->valueint : entity_id;
        int user_id = cJSON_GetObjectItem(payload, "user_id") ? cJSON_GetObjectItem(payload, "user_id")->valueint : 0;
        if (strcmp(op, "delete") == 0) return flywire_apply_delete(conn, e, entity_id, payload);
        snprintf(sql, sizeof(sql), "INSERT OR IGNORE INTO %s (board_id, user_id) VALUES (?,?)", e->table);
        if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, board_id);
        sqlite3_bind_int(st, 2, user_id);
        rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    }
    if (strcmp(e->entity, "tag_link") == 0) {
        int post_id = cJSON_GetObjectItem(payload, "post_id") ? cJSON_GetObjectItem(payload, "post_id")->valueint : entity_id;
        int tag_id = cJSON_GetObjectItem(payload, "tag_id") ? cJSON_GetObjectItem(payload, "tag_id")->valueint : 0;
        if (strcmp(op, "delete") == 0 || tag_id <= 0) {
            return flywire_apply_delete(conn, e, entity_id, payload);
        }
        snprintf(sql, sizeof(sql), "INSERT OR IGNORE INTO %s (post_id, tag_id) VALUES (?,?)", e->table);
        if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_int(st, 1, post_id);
        sqlite3_bind_int(st, 2, tag_id);
        rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    }
    if (strcmp(e->entity, "i18n") == 0) {
        if (strcmp(op, "delete") == 0) return flywire_apply_delete(conn, e, entity_id, payload);
        const char *kind = cJSON_GetObjectItem(payload, "kind") && cJSON_IsString(cJSON_GetObjectItem(payload, "kind"))
                               ? cJSON_GetObjectItem(payload, "kind")->valuestring : "post";
        const char *lang = cJSON_GetObjectItem(payload, "lang") && cJSON_IsString(cJSON_GetObjectItem(payload, "lang"))
                               ? cJSON_GetObjectItem(payload, "lang")->valuestring : "";
        int grp = cJSON_GetObjectItem(payload, "grp") ? cJSON_GetObjectItem(payload, "grp")->valueint : 0;
        snprintf(sql, sizeof(sql),
                 "INSERT INTO %s (kind, item_id, lang, grp) VALUES (?,?,?,?)"
                 " ON CONFLICT(kind, item_id) DO UPDATE SET lang=excluded.lang, grp=excluded.grp", e->table);
        if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, kind, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, entity_id);
        sqlite3_bind_text(st, 3, lang, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 4, grp);
        rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    }
    return false;
}

/* ---- Pending file-byte fetches (Phase 2) ---- */

static pthread_mutex_t g_pending_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_pending_files[FLYWIRE_PENDING_MAX];
static int g_pending_len = 0;

/* Returns false only when the queue is full and the id was dropped. */
static bool flywire_enqueue_file(int file_id) {
    if (file_id <= 0) return true;
    bool ok = true;
    pthread_mutex_lock(&g_pending_mtx);
    for (int i = 0; i < g_pending_len; i++) {
        if (g_pending_files[i] == file_id) { pthread_mutex_unlock(&g_pending_mtx); return true; }
    }
    if (g_pending_len < FLYWIRE_PENDING_MAX) g_pending_files[g_pending_len++] = file_id;
    else ok = false;
    pthread_mutex_unlock(&g_pending_mtx);
    return ok;
}



static int flywire_dequeue_file(void) {
    pthread_mutex_lock(&g_pending_mtx);
    int id = 0;
    if (g_pending_len > 0) {
        id = g_pending_files[0];
        memmove(g_pending_files, g_pending_files + 1, (size_t)(g_pending_len - 1) * sizeof(int));
        g_pending_len--;
    }
    pthread_mutex_unlock(&g_pending_mtx);
    return id;
}

bool flywire_profile_local_path(const char *profile_url, char *out, size_t out_size) {
    static const char prefix[] = "/assets/profile/";
    if (!profile_url || !out || out_size == 0 ||
        strncmp(profile_url, prefix, sizeof(prefix) - 1) != 0) return false;
    const char *name = profile_url + sizeof(prefix) - 1;
    if (!is_safe_filename_segment(name)) return false;
    int written = snprintf(out, out_size, "public/profile/%s", name);
    return written >= 0 && (size_t)written < out_size;
}

typedef struct {
    int user_id;
    char source_path[PATH_MAX];
    char file_path[PATH_MAX];
} flywire_pending_profile;

static flywire_pending_profile g_pending_profiles[FLYWIRE_PENDING_MAX];
static int g_pending_profiles_len = 0;

static void flywire_enqueue_profile(int user_id, const char *profile_url) {
    flywire_pending_profile item = { .user_id = user_id };
    if (user_id <= 0 || !flywire_profile_local_path(profile_url, item.file_path, sizeof(item.file_path))) return;
    int written = snprintf(item.source_path, sizeof(item.source_path), "%s?raw=1", profile_url);
    if (written < 0 || (size_t)written >= sizeof(item.source_path)) return;
    pthread_mutex_lock(&g_pending_mtx);
    for (int i = 0; i < g_pending_profiles_len; i++) {
        if (g_pending_profiles[i].user_id == user_id) {
            g_pending_profiles[i] = item;
            pthread_mutex_unlock(&g_pending_mtx);
            return;
        }
    }
    if (g_pending_profiles_len < FLYWIRE_PENDING_MAX)
        g_pending_profiles[g_pending_profiles_len++] = item;
    pthread_mutex_unlock(&g_pending_mtx);
}

static int flywire_pending_file_count(void) {
    pthread_mutex_lock(&g_pending_mtx);
    int n = g_pending_len;
    pthread_mutex_unlock(&g_pending_mtx);
    return n;
}

static bool flywire_pending_any(void) {
    pthread_mutex_lock(&g_pending_mtx);
    bool any = g_pending_len > 0 || g_pending_profiles_len > 0;
    pthread_mutex_unlock(&g_pending_mtx);
    return any;
}

static flywire_pending_profile flywire_dequeue_profile(void) {
    pthread_mutex_lock(&g_pending_mtx);
    flywire_pending_profile item = {0};
    if (g_pending_profiles_len > 0) {
        item = g_pending_profiles[0];
        memmove(g_pending_profiles, g_pending_profiles + 1,
                (size_t)(g_pending_profiles_len - 1) * sizeof(g_pending_profiles[0]));
        g_pending_profiles_len--;
    }
    pthread_mutex_unlock(&g_pending_mtx);
    return item;
}

typedef struct {
    FILE *f;
    CURL *curl;
    long have;
    bool checked;
} flywire_download_ctx;

/* Only a 200/206 body is file bytes: an error page (403, 404, 503) written
 * here would be served to readers as the file. A 200 to a Range request
 * restarts the file from byte 0. */
static size_t flywire_download_write(void *ptr, size_t size, size_t nmemb, void *userdata) {
    flywire_download_ctx *ctx = (flywire_download_ctx *)userdata;
    if (!ctx->checked) {
        long status = 0;
        curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &status);
        if (status != 200 && status != 206) return 0;
        if (status == 200 && ctx->have > 0) {
            fflush(ctx->f);
            if (ftruncate(fileno(ctx->f), 0) != 0) return 0;
            rewind(ctx->f);
        }
        ctx->checked = true;
    }
    return fwrite(ptr, size, nmemb, ctx->f);
}

/* The bytes on disk match the row: present and, when the row knows its size,
 * exactly that size. */
static bool flywire_file_bytes_ok(const char *file_path, long long expected) {
    struct stat fst;
    if (stat(file_path, &fst) != 0 || !S_ISREG(fst.st_mode)) return false;
    return expected > 0 ? (long long)fst.st_size == expected : fst.st_size > 0;
}

/* Look up the queued file's target path and size.  Pure SQLite: runs inside
 * the fork gate.  Returns false when the row is gone or has no path. */
static bool flywire_fetch_file_path(int file_id, sqlite3 *main_conn, char *file_path, size_t path_size,
                                    long long *expected) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(main_conn, "SELECT file_path, size FROM files WHERE id=?", -1, &st, NULL) != SQLITE_OK) return false;
    sqlite3_bind_int(st, 1, file_id);
    bool ok = false;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *p = (const char *)sqlite3_column_text(st, 0);
        if (p) {
            snprintf(file_path, path_size, "%s", p);
            *expected = sqlite3_column_int64(st, 1);
            ok = true;
        }
    }
    sqlite3_finalize(st);
    return ok;
}

/* Queue every file whose bytes are missing or the wrong size: catches files
 * an older replica stored badly (an error page saved as the file), fetches
 * that failed, and files lost on disk. Runs at startup and periodically
 * (flywire_replica_iteration), inside the fork gate. Returns true when the
 * pending queue filled up before the end of the table; the next call then
 * continues after the last queued id. Restarting from the top instead would
 * refill the queue with the same files whenever it holds ones no node can
 * serve, and nothing behind them would ever be fetched. */
static int g_scan_cursor = 0;

static bool flywire_queue_bad_files(sqlite3 *main_conn) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(main_conn, "SELECT id, file_path, size FROM files "
                                      "WHERE file_path LIKE 'public/uploads/%' AND id>?1 ORDER BY id",
                           -1, &st, NULL) != SQLITE_OK) return false;
    sqlite3_bind_int(st, 1, g_scan_cursor);
    int missing = 0;
    bool overflow = false;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *p = (const char *)sqlite3_column_text(st, 1);
        if (!p || flywire_file_bytes_ok(p, sqlite3_column_int64(st, 2))) continue;
        int id = sqlite3_column_int(st, 0);
        if (!flywire_enqueue_file(id)) {
            overflow = true;
            break;
        }
        missing++;
        g_scan_cursor = id;
    }
    sqlite3_finalize(st);
    if (!overflow) g_scan_cursor = 0;
    if (missing > 0) CWIST_LOG_WARN("flywire: %d file(s) missing or the wrong size on disk; refetching", missing);
    return overflow;
}

static void flywire_queue_missing_profiles(sqlite3 *main_conn) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(main_conn, "SELECT id, profile_pic FROM users WHERE profile_pic LIKE '/assets/profile/%'",
                           -1, &st, NULL) != SQLITE_OK) return;
    int queued = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *url = (const char *)sqlite3_column_text(st, 1);
        char path[PATH_MAX];
        if (!flywire_profile_local_path(url, path, sizeof(path)) ||
            flywire_file_bytes_ok(path, 0)) continue;
        flywire_enqueue_profile(sqlite3_column_int(st, 0), url);
        queued++;
    }
    sqlite3_finalize(st);
    if (queued > 0) CWIST_LOG_INFO("flywire: %d profile image(s) missing on disk; refetching", queued);
}

static long long flywire_part_size(const char *part_path) {
    struct stat st;
    return stat(part_path, &st) == 0 && S_ISREG(st.st_mode) ? (long long)st.st_size : 0;
}

/* Download an asset into a temporary file and rename it only after a complete
 * 2xx response. Contains no SQLite calls and runs outside the fork gate. */
/* One fetch of @p source_path into <file_path>.part from @p node_idx (a
 * nodes= entry), or from the configured/current primary when node_idx < 0.
 * Renames the part into place on a complete 2xx of the expected size.
 * A failed attempt keeps the bytes received so far: a node answering 404
 * says nothing about the part another node is in the middle of serving. */
static bool flywire_download_attempt(int entity_id, const char *source_path, const char *file_path,
                                     long long expected, const char *part_path, int node_idx,
                                     CURLcode *rc_out, long *status_out) {
    *rc_out = CURLE_OK;
    *status_out = 0;
    FILE *f = fopen(part_path, "ab");
    if (!f) {
        CWIST_LOG_ERROR("flywire: cannot open %s for download: %s", part_path, strerror(errno));
        return false;
    }
    long have = ftell(f);
    if (expected > 0 && have >= expected) {
        if (ftruncate(fileno(f), 0) == 0) rewind(f);
        have = ftell(f);
    }
    CURL *curl = curl_easy_init();
    if (!curl) { fclose(f); return false; }
    char range_hdr[64];
    struct curl_slist *headers = NULL;
    if (have > 0) {
        snprintf(range_hdr, sizeof(range_hdr), "Range: bytes=%ld-", have);
        headers = curl_slist_append(headers, range_hdr);
    }
    char token_hdr[192];
    snprintf(token_hdr, sizeof(token_hdr), "X-FlyWire-Token: %s", flywire_token());
    headers = curl_slist_append(headers, token_hdr);
    flywire_download_ctx ctx = { .f = f, .curl = curl, .have = have };
    struct curl_slist *route = node_idx < 0 ? flywire_route_primary(curl, source_path)
                                            : flywire_curl_target(curl, node_idx, source_path);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, flywire_download_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_slist_free_all(route);
    curl_easy_cleanup(curl);
    *rc_out = rc;
    *status_out = status;
    bool ok = (rc == CURLE_OK) && (status == 200 || status == 206);
    if (fclose(f) != 0) ok = false;
    if (ok && !flywire_file_bytes_ok(part_path, expected)) {
        CWIST_LOG_WARN("flywire: asset %d fetched with the wrong size (expected %lld)", entity_id, expected);
        unlink(part_path);
        return false;
    }
    if (ok && rename(part_path, file_path) != 0) {
        CWIST_LOG_ERROR("flywire: cannot move %s into place: %s", part_path, strerror(errno));
        ok = false;
    }
    /* 416: the part does not fit the source file. */
    if (!ok && (status == 416 || flywire_part_size(part_path) == 0)) unlink(part_path);
    return ok;
}

/* Fetch an asset this node is missing. The current primary is asked first;
 * in a failover cluster every other node is then tried in nodes= order, since
 * a node promoted after a failover may itself lack bytes that a peer holds.
 * This also lets a primary repair its own missing files from its peers.
 * Returns true when the asset is still incomplete but this call received
 * more of it, so the caller should come back for the rest. */
static const char *flywire_allowed_download_base(const char *file_path) {
    if (!file_path || !file_path[0] || file_path[0] == '/') return NULL;
    for (const unsigned char *c = (const unsigned char *)file_path; *c; c++) {
        if (*c == '\\' || *c < 0x20 || *c == 0x7f) return NULL;
        if (*c == '.' && c[1] == '.') return NULL;
    }
    static const char *const bases[] = {
        "public/uploads",
        "public/profile",
        "public/fonts",
        "public/js",
    };
    for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
        size_t blen = strlen(bases[i]);
        if (strncmp(file_path, bases[i], blen) == 0 && file_path[blen] == '/' && file_path[blen + 1] != '\0') {
            return bases[i];
        }
    }
    return NULL;
}

static bool flywire_download_bytes(int entity_id, const char *source_path,
                                   const char *file_path, long long expected) {
    if (!source_path || !source_path[0] || !file_path || !file_path[0]) return false;
    const char *base_dir = flywire_allowed_download_base(file_path);
    if (!base_dir) {
        CWIST_LOG_ERROR("flywire: refusing unsafe file_path %s", file_path);
        return false;
    }
    if (!dir_ensure(base_dir)) return false;
    char part_path[PATH_MAX];
    if (snprintf(part_path, sizeof(part_path), "%s.part", file_path) >= (int)sizeof(part_path)) return false;
    if (!path_is_within_dir(base_dir, file_path) || !path_is_within_dir(base_dir, part_path)) {
        CWIST_LOG_ERROR("flywire: file_path escapes %s: %s", base_dir, file_path);
        return false;
    }
    if (flywire_file_bytes_ok(file_path, expected)) return false;

    char dirs[PATH_MAX];
    snprintf(dirs, sizeof(dirs), "%s", file_path);
    char *slash = strrchr(dirs, '/');
    if (slash) {
        *slash = '\0';
        for (char *p = dirs + 1; *p; p++) {
            if (*p != '/') continue;
            *p = '\0';
            mkdir(dirs, 0755);
            *p = '/';
        }
        mkdir(dirs, 0755);
    }

    long long had = flywire_part_size(part_path);
    CURLcode rc = CURLE_OK;
    long status = 0;
    bool cluster = flywire_cluster_active();
    int self = cluster ? g_flywire.self_idx : -1;
    int primary = cluster ? flywire_cluster_current_primary() : -1;
    bool ok = false;
    if (!cluster) {
        if (!flywire_is_primary())
            ok = flywire_download_attempt(entity_id, source_path, file_path, expected, part_path, -1, &rc, &status);
    } else {
        if (primary >= 0 && primary != self)
            ok = flywire_download_attempt(entity_id, source_path, file_path, expected, part_path, primary, &rc, &status);
        for (int i = 0; !ok && i < g_flywire.n_nodes; i++) {
            if (i == self || i == primary) continue;
            ok = flywire_download_attempt(entity_id, source_path, file_path, expected, part_path, i, &rc, &status);
            if (ok) CWIST_LOG_INFO("flywire: asset %d taken from peer %s", entity_id, g_flywire.nodes[i]);
        }
    }
    long long have = ok ? 0 : flywire_part_size(part_path);
    if (have > had) {
        CWIST_LOG_INFO("flywire: asset %d partly fetched (%lld of %lld bytes); resuming", entity_id, have, expected);
        return true;
    }
    flywire_status_note_fetch(entity_id, ok, (int)rc, status);
    if (ok) {
        CWIST_LOG_INFO("flywire: fetched asset %d bytes (%s)", entity_id, file_path);
    } else {
        CWIST_LOG_WARN("flywire: asset %d fetch failed on every source (last curl=%d http=%ld); "
                       "the periodic file scan retries it", entity_id, (int)rc, status);
    }
    return false;
}

static void flywire_download_file_bytes(int file_id, const char *file_path, long long expected) {
    char source_path[64];
    snprintf(source_path, sizeof(source_path), "/file/download/%d", file_id);
    /* A file too large for one transfer window resumes on a later round,
     * behind whatever else is waiting. */
    if (flywire_download_bytes(file_id, source_path, file_path, expected)) flywire_enqueue_file(file_id);
}

/* ---- Feed response buffer ---- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} flywire_buf;

static size_t flywire_feed_write(void *ptr, size_t size, size_t nmemb, void *userdata) {
    flywire_buf *b = (flywire_buf *)userdata;
    size_t need = b->len + size * nmemb + 1;
    if (need > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 8192;
        while (cap < need) cap *= 2;
        char *g = realloc(b->data, cap);
        if (!g) return 0;
        b->data = g;
        b->cap = cap;
    }
    memcpy(b->data + b->len, ptr, size * nmemb);
    b->len += size * nmemb;
    b->data[b->len] = '\0';
    return size * nmemb;
}

/* fly_board --flywire-status: one-shot operator view of replication state.
 * Exit code 0 on success (lag warnings are informational), 1 when the
 * primary could not be queried from a replica. */
int flywire_status_cli(void) {
    bool primary = flywire_is_primary();
    printf("mode: %s\n", primary ? "primary" : "replica");
    printf("version: %s\n", flywire_site_version());
    if (primary) return 0;

    long long cp = flywire_checkpoint_read();
    printf("checkpoint seq: %lld\n", cp);
    const char *base = flywire_primary_url();
    if (!base || !base[0]) {
        printf("primary url: (not configured)\n");
        return 0;
    }
    char url[768];
    size_t bl = strlen(base);
    snprintf(url, sizeof(url), "%s%s/flywire/feed?since=%lld&limit=1",
             base, (bl > 0 && base[bl - 1] == '/') ? "" : "", cp);

    flywire_buf buf = {0};
    CURL *curl = curl_easy_init();
    if (!curl) return 1;
    char token_hdr[192];
    snprintf(token_hdr, sizeof(token_hdr), "X-FlyWire-Token: %s", flywire_token());
    struct curl_slist *headers = curl_slist_append(NULL, token_hdr);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, flywire_feed_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK || status != 200) {
        free(buf.data);
        printf("primary: UNREACHABLE (curl=%d http=%ld)\n", (int)rc, status);
        return 1;
    }
    cJSON *doc = cJSON_Parse(buf.data ? buf.data : "");
    free(buf.data);
    if (!doc) {
        printf("primary: unparseable feed response\n");
        return 1;
    }
    cJSON *latest = cJSON_GetObjectItem(doc, "latest_seq");
    if (!cJSON_IsNumber(latest)) {
        printf("primary: feed does not advertise latest_seq (older primary?)\n");
        cJSON_Delete(doc);
        return 1;
    }
    long long latest_seq = (long long)latest->valuedouble;
    long long lag = latest_seq - cp;
    printf("primary seq: %lld\n", latest_seq);
    printf("lag: %lld journal rows%s\n", lag,
           lag >= flywire_lag_alert_rows() ? "  <-- RESEED or check connectivity" : "");
    cJSON_Delete(doc);
    return 0;
}

/* Apply one journal row to the local databases. Unknown entities are skipped
 * (logged, checkpoint advanced) rather than wedging the loop: a replica that
 * predates a feature must keep syncing everything it does know. Individual
 * SQL errors are likewise logged and skipped so one bad row cannot wedge the
 * loop. */
static bool flywire_apply_row(sqlite3 *main_conn, long long seq, const char *entity, int entity_id,
                              const char *op, const char *payload_json) {
    const flywire_entity_t *e = flywire_entity(entity);
    if (!e) {
        CWIST_LOG_WARN("flywire: unknown entity '%s' at seq %lld; skipped", entity ? entity : "?", seq);
        return true;
    }
    sqlite3 *conn = e->db == FLYWIRE_DB_MAIN ? main_conn : flywire_conn(e->db);
    if (!conn) return false;

    bool ok;
    if (strcmp(e->entity, "user") == 0 && strcmp(op, "upsert") == 0) {
        /* Never clobber the replica's own admin identity with a full user
         * upsert. The security-only snapshot above is the exception: it keeps
         * TOTP and disabled state consistent without replacing the local row. */
        cJSON *payload = cJSON_Parse(payload_json && payload_json[0] ? payload_json : "{}");
        cJSON *profile = payload ? cJSON_GetObjectItem(payload, "profile_pic") : NULL;
        if (cJSON_IsString(profile)) {
            char profile_path[PATH_MAX];
            if (flywire_profile_local_path(profile->valuestring, profile_path, sizeof(profile_path)) &&
                !flywire_file_bytes_ok(profile_path, 0))
                flywire_enqueue_profile(entity_id, profile->valuestring);
        }
        const char *uname = payload && cJSON_IsString(cJSON_GetObjectItem(payload, "username"))
                                ? cJSON_GetObjectItem(payload, "username")->valuestring : "";
        if (entity_id > 0 && entity_id == auth_site_admin_uid() && uname[0] &&
            strcmp(uname, auth_admin_username()) == 0) {
            /* Keep the node-local identity, but never let its password-only
             * login bypass a TOTP policy or disabled state set on the primary. */
            bool applied = db_user_apply_replicated_security(conn, entity_id, payload);
            if (!applied) {
                CWIST_LOG_WARN("flywire: Local Admin security sync failed at seq %lld: %s",
                               seq, sqlite3_errmsg(conn));
            }
            if (payload) cJSON_Delete(payload);
            return true;
        }
        if (uname[0] && strcmp(uname, auth_admin_username()) == 0) {
            CWIST_LOG_WARN("flywire: skipped user upsert for local admin username '%s' at seq %lld",
                           uname, seq);
            if (payload) cJSON_Delete(payload);
            return true;
        }
        if (entity_id > 0 && entity_id == auth_site_admin_uid()) {
            CWIST_LOG_WARN("flywire: skipped user upsert for local admin.settings row (id %d) at seq %lld",
                           entity_id, seq);
            if (payload) cJSON_Delete(payload);
            return true;
        }
        ok = payload ? flywire_apply_upsert(conn, e, payload) : false;
        if (payload) cJSON_Delete(payload);
    } else if (e->special && strcmp(op, "upsert") == 0) {
        cJSON *payload = cJSON_Parse(payload_json && payload_json[0] ? payload_json : "{}");
        ok = payload ? flywire_apply_special(conn, e, op, entity_id, payload) : false;
        if (payload) cJSON_Delete(payload);
    } else if (strcmp(op, "delete") == 0) {
        bool is_file = strcmp(e->entity, "file") == 0;
        char paths[3][PATH_MAX] = {{0}};
        if (is_file) flywire_file_local_paths(conn, entity_id, paths);
        cJSON *payload = e->special ? cJSON_Parse(payload_json && payload_json[0] ? payload_json : "{}") : NULL;
        ok = flywire_apply_delete(conn, e, entity_id, payload);
        if (payload) cJSON_Delete(payload);
        /* The row going away is not enough: the bytes this replica fetched
         * (Phase 2) would stay on disk with nothing pointing at them. */
        if (ok && is_file) {
            for (int i = 0; i < 3; i++)
                if (paths[i][0] && is_safe_public_path(paths[i])) unlink(paths[i]);
        }
    } else {
        cJSON *payload = cJSON_Parse(payload_json && payload_json[0] ? payload_json : "{}");
        ok = payload ? flywire_apply_upsert(conn, e, payload) : false;
        if (ok && payload && strcmp(e->entity, "post") == 0) {
            /* Keep the replica's trigram search index in step with posts. */
            cwist_db db = { .conn = main_conn };
            db_search_index_post(&db, entity_id);
        }
        if (ok && payload && strcmp(e->entity, "file") == 0) {
            /* Queue byte fetch when the file is missing on disk (Phase 2). */
            cJSON *fp = cJSON_GetObjectItem(payload, "file_path");
            cJSON *sz = cJSON_GetObjectItem(payload, "size");
            long long expected = cJSON_IsNumber(sz) ? (long long)sz->valuedouble : 0;
            if (cJSON_IsString(fp) && fp->valuestring && fp->valuestring[0] &&
                !flywire_file_bytes_ok(fp->valuestring, expected))
                flywire_enqueue_file(entity_id);
        }
        if (payload) cJSON_Delete(payload);
    }
    if (ok && strcmp(e->entity, "user_block") == 0) engine_bdr_bump_blocks();
    if (!ok) {
        CWIST_LOG_WARN("flywire: apply %s %d (%s) at seq %lld failed: %s",
                       entity, entity_id, op, seq, sqlite3_errmsg(conn));
    }
    return true;
}

static char g_anti_entropy_cursor[FLYWIRE_MAX_NODES][129];

int flywire_anti_entropy_peer_iteration(int node_idx) {
    if (!flywire_anti_entropy_enabled() || !flywire_cluster_active() ||
        node_idx < 0 || node_idx >= g_flywire.n_nodes || node_idx == g_flywire.self_idx) return 0;
    char path[256];
    snprintf(path, sizeof(path), "/flywire/anti-entropy?cursor=%s&limit=200",
             g_anti_entropy_cursor[node_idx]);
    flywire_buf buf = {0};
    CURL *curl = curl_easy_init();
    if (!curl) return -1;
    char token_hdr[192];
    snprintf(token_hdr, sizeof(token_hdr), "X-FlyWire-Token: %s", flywire_token());
    struct curl_slist *headers = curl_slist_append(NULL, token_hdr);
    struct curl_slist *route = flywire_curl_target(curl, node_idx, path);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, flywire_feed_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_slist_free_all(route);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK || status != 200) {
        free(buf.data);
        return -1;
    }
    cJSON *doc = cJSON_Parse(buf.data ? buf.data : "");
    free(buf.data);
    if (!doc || !cJSON_IsTrue(cJSON_GetObjectItem(doc, "ok"))) {
        if (doc) cJSON_Delete(doc);
        return -1;
    }

    int imported = 0;
    int rejected = 0;
    fly_forkgate_enter();
    sqlite3 *conn = NULL;
    bool open_ok = fly_db_open_main(&conn) == SQLITE_OK;
    if (open_ok) open_ok = db_configure_connection(conn) && db_sync_anti_entropy_init(conn);
    cJSON *rows = cJSON_GetObjectItem(doc, "rows");
    cJSON *row = NULL;
    if (open_ok && cJSON_IsArray(rows)) cJSON_ArrayForEach(row, rows) {
        cJSON *mid = cJSON_GetObjectItem(row, "mutation_id");
        cJSON *entity = cJSON_GetObjectItem(row, "entity");
        cJSON *id = cJSON_GetObjectItem(row, "id");
        cJSON *op = cJSON_GetObjectItem(row, "op");
        cJSON *changed_at = cJSON_GetObjectItem(row, "changed_at");
        cJSON *hash = cJSON_GetObjectItem(row, "payload_hash");
        cJSON *payload = cJSON_GetObjectItem(row, "payload");
        if (!cJSON_IsString(mid) || !cJSON_IsString(entity) || !cJSON_IsNumber(id) ||
            !cJSON_IsString(op) || !cJSON_IsNumber(changed_at) || !cJSON_IsString(hash)) {
            rejected++;
            continue;
        }
        char *payload_str = cJSON_IsObject(payload) ? cJSON_PrintUnformatted(payload) : NULL;
        db_sync_mutation mutation = {
            mid->valuestring, entity->valuestring, id->valueint, op->valuestring,
            payload_str ? payload_str : "", (long long)changed_at->valuedouble, hash->valuestring
        };
        bool inserted = false;
        if (!db_sync_anti_entropy_import(conn, &mutation, &inserted)) {
            rejected++;
        } else {
            db_sync_mutation_owned winner;
            if (db_sync_anti_entropy_winner(conn, entity->valuestring, id->valueint, &winner)) {
                flywire_apply_row(conn, 0, winner.entity, winner.entity_id, winner.op, winner.payload);
                db_sync_mutation_free(&winner);
            }
            if (inserted) imported++;
        }
        cwist_free(payload_str);
    }
    if (conn) sqlite3_close(conn);
    fly_forkgate_leave();
    if (imported > 0 || cJSON_GetArraySize(rows) > 0) engine_bdr_bump();

    cJSON *next = cJSON_GetObjectItem(doc, "next_cursor");
    bool has_more = cJSON_IsTrue(cJSON_GetObjectItem(doc, "has_more"));
    if (has_more && cJSON_IsString(next) && next->valuestring[0]) {
        snprintf(g_anti_entropy_cursor[node_idx], sizeof(g_anti_entropy_cursor[node_idx]), "%s", next->valuestring);
    } else {
        g_anti_entropy_cursor[node_idx][0] = '\0';
    }
    cJSON_Delete(doc);
    if (imported > 0 || rejected > 0) {
        CWIST_LOG_INFO("flywire: anti-entropy peer %d imported %d mutation(s), rejected %d",
                       node_idx, imported, rejected);
    }
    return open_ok ? 0 : -1;
}

/* ---- Replica loop ---- */

static _Atomic bool g_flywire_running = false;

/* Poll one feed batch and apply it. Returns -1 on network/parse failure
 * (retry next iteration), 0 when caught up, 1 when the journal has been
 * purged past our checkpoint (operator must reseed). */
static int flywire_poll_once(sqlite3 *main_conn, long long since) {
    char path[160];
    snprintf(path, sizeof(path), "/flywire/feed?since=%lld&limit=%d", since, FLYWIRE_FEED_LIMIT);

    flywire_buf buf = {0};
    CURL *curl = curl_easy_init();
    if (!curl) return -1;
    char token_hdr[192];
    snprintf(token_hdr, sizeof(token_hdr), "X-FlyWire-Token: %s", flywire_token());
    struct curl_slist *headers = curl_slist_append(NULL, token_hdr);
    /* This node's health report rides along for the primary's admin view. */
    char *report = flywire_status_header_value();
    if (report) {
        size_t hl = strlen(report) + 32;
        char *hdr = malloc(hl);
        if (hdr) {
            snprintf(hdr, hl, "X-FlyWire-Node-Status: %s", report);
            headers = curl_slist_append(headers, hdr);
            free(hdr);
        }
        free(report);
    }
    struct curl_slist *route = flywire_route_primary(curl, path);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, flywire_feed_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    /* A stalled primary used to pin this loop for the full 30 s per poll.
     * Fail fast on connect, and abort a response that stops flowing, while
     * still letting a large catch-up batch take as long as it keeps moving. */
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    /* Per-phase timings tell a network/accept stall (no connect or TLS)
     * apart from a primary that accepted but never answered (no first byte). */
    double t_conn = 0, t_tls = 0, t_first = 0, t_total = 0;
    curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME, &t_conn);
    curl_easy_getinfo(curl, CURLINFO_APPCONNECT_TIME, &t_tls);
    curl_easy_getinfo(curl, CURLINFO_STARTTRANSFER_TIME, &t_first);
    curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &t_total);
    curl_slist_free_all(headers);
    curl_slist_free_all(route);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK || status != 200) {
        free(buf.data);
        {
            char why[160];
            snprintf(why, sizeof(why), "feed fetch failed: curl=%d (%s) http=%ld", (int)rc, curl_easy_strerror(rc), status);
            flywire_status_note_feed(false, why, -1);
        }
        CWIST_LOG_WARN("flywire: feed fetch failed (curl=%d %s http=%ld connect=%.2fs tls=%.2fs "
                       "first_byte=%.2fs total=%.2fs); retrying",
                       (int)rc, curl_easy_strerror(rc), status, t_conn, t_tls, t_first, t_total);
        return -1;
    }

    cJSON *doc = cJSON_Parse(buf.data ? buf.data : "");
    free(buf.data);
    if (!doc) {
        CWIST_LOG_WARN("flywire: feed returned unparseable JSON; retrying");
        flywire_status_note_feed(false, "feed returned unparseable JSON", -1);
        return -1;
    }
    cJSON *okj = cJSON_GetObjectItem(doc, "ok");
    if (!cJSON_IsTrue(okj)) {        const char *err = cJSON_GetObjectItem(doc, "error") && cJSON_IsString(cJSON_GetObjectItem(doc, "error"))
                              ? cJSON_GetObjectItem(doc, "error")->valuestring : "?";
        {
            char why[160];
            snprintf(why, sizeof(why), "feed error: %s", err);
            flywire_status_note_feed(false, why, -1);
        }
        if (strcmp(err, "journal_purged") == 0) {
            CWIST_LOG_ERROR("flywire: the primary no longer has journal rows for our checkpoint "
                            "(seq %lld). RESEED this replica: fly_board --restore <archive from the primary>.", since);
            cJSON_Delete(doc);
            return 1;
        }
        CWIST_LOG_WARN("flywire: feed error '%s'; retrying", err);
        cJSON_Delete(doc);
        return -1;
    }

    if (flywire_cluster_active()) {
        /* Only apply the log of the primary of our current epoch: a stale
         * primary (older epoch) or one we have not adopted yet (newer epoch,
         * the cluster tick switches over first) is skipped this round. */
        cJSON *ep = cJSON_GetObjectItem(doc, "epoch");
        long long feed_epoch = cJSON_IsNumber(ep) ? (long long)ep->valuedouble : -1;
        if (feed_epoch != flywire_cluster_epoch()) {
            CWIST_LOG_WARN("flywire: feed epoch %lld does not match ours (%lld); skipped",
                           feed_epoch, flywire_cluster_epoch());
            cJSON_Delete(doc);
            return -1;
        }
    }

    {
        cJSON *ls = cJSON_GetObjectItem(doc, "latest_seq");
        flywire_status_note_feed(true, NULL, cJSON_IsNumber(ls) ? (long long)ls->valuedouble : -1);
        flywire_status_store_view(cJSON_GetObjectItem(doc, "nodes"));
    }
    cJSON *ver = cJSON_GetObjectItem(doc, "version");
    if (cJSON_IsString(ver) && ver->valuestring) flywire_maybe_auto_upgrade(ver->valuestring);
    cJSON *appearance = cJSON_GetObjectItem(doc, "appearance");
    if (cJSON_IsString(appearance)) flywire_appearance_note_primary(appearance->valuestring);

    cJSON *rows = cJSON_GetObjectItem(doc, "rows");
    int applied = 0;
    bool posts_applied = false;
    cJSON *row = NULL;
    cJSON_ArrayForEach(row, rows) {
        cJSON *seqj = cJSON_GetObjectItem(row, "seq");
        cJSON *ent = cJSON_GetObjectItem(row, "entity");
        cJSON *idj = cJSON_GetObjectItem(row, "id");
        cJSON *op = cJSON_GetObjectItem(row, "op");
        cJSON *payload = cJSON_GetObjectItem(row, "payload");
        if (!cJSON_IsNumber(seqj) || !cJSON_IsString(ent) || !cJSON_IsNumber(idj) || !cJSON_IsString(op)) continue;
        char *payload_str = payload && cJSON_IsObject(payload) ? cJSON_PrintUnformatted(payload) : NULL;
        bool ok = flywire_apply_row(main_conn, (long long)seqj->valuedouble, ent->valuestring, idj->valuedouble,
                                    op->valuestring, payload_str ? payload_str : "");
        /* In a failover cluster, keep the same row (same seq) in our own
         * journal so this node can serve the log if it takes over. */
        if (ok) ok = flywire_cluster_mirror_row(main_conn, (long long)seqj->valuedouble, ent->valuestring,
                                                (int)idj->valuedouble, op->valuestring,
                                                payload_str ? payload_str : "");
        /* cJSON print allocations route through cwist_malloc: release via
         * cwist_free so the full-GC sweep can never double-free them. */
        cwist_free(payload_str);
        /* Only advance the checkpoint on success: a failed row is retried
         * next poll instead of being silently skipped forever. */
        if (ok) {
            flywire_checkpoint_write((long long)seqj->valuedouble);
            applied++;
            if (strcmp(ent->valuestring, "post") == 0) posts_applied = true;
        } else {
            CWIST_LOG_ERROR("flywire: apply failed at seq %lld (%s %d %s); will retry",
                            (long long)seqj->valuedouble, ent->valuestring, (int)idj->valuedouble, op->valuestring);
            break;
        }
    }
    if (applied > 0) {
        CWIST_LOG_INFO("flywire: applied %d journal rows (now at seq %lld)", applied, flywire_checkpoint_read());
        /* Stale every cached reply in every worker process. Without this a
         * replica keeps serving its pre-apply pages (home/board listings
         * embedding the old content) indefinitely: the per-worker page cache
         * self-heals by TTL, but the route BDR is version-gated and nothing
         * on the apply path used to bump it. */
        engine_bdr_bump();
        /* Worker page caches key post pages on this shared generation. A
         * replicated post row may have just gained a password lock, so the
         * pages rendered before it must not outlive the apply. */
        if (posts_applied) post_schedule_bump();
    }
    /* Replica drift monitoring: the feed carries the primary's newest
     * journal seq; a large gap means this replica is silently serving stale
     * content. */
    cJSON *latest = cJSON_GetObjectItem(doc, "latest_seq");
    if (cJSON_IsNumber(latest)) {
        long long applied_seq = flywire_checkpoint_read();
        long long lag = (long long)latest->valuedouble - applied_seq;
        if (lag >= flywire_lag_alert_rows()) {
            CWIST_LOG_WARN("flywire: replica is %lld journal rows behind the primary "
                           "(applied seq %lld, primary seq %lld); check connectivity or reseed",
                           lag, applied_seq, (long long)latest->valuedouble);
        }
    }
    cJSON_Delete(doc);
    return 0;
}

/* One replica round: poll the current primary's feed, apply it, and fetch at
 * most one missing file. A dedicated short-lived connection per round:
 * nothing is held across cwist_app_listen()'s worker fork, and a crash never
 * loses more than the rows already checkpointed. All sqlite work of a round -
 * open, poll/apply, the file fetch's DB lookup, close - is ONE continuous
 * fork-gated section so a fork can never land mid-write and let a child
 * inherit a copied sqlite connection. The blocking file download itself (up
 * to 120 s) runs OUTSIDE the gate so the supervisor can keep forking workers
 * while a replica pulls a file. Returns flywire_poll_once()'s result. */
/* Missing-file scan cadence: once when the process starts, then hourly
 * (FLYWIRE_FILE_SCAN_SECONDS overrides). A scan that overflowed the pending
 * queue rescans as soon as the queue drains instead of waiting an hour. */
static long long flywire_file_scan_seconds(void) {
    static long long cached = -1;
    if (cached < 0) {
        const char *v = getenv("FLYWIRE_FILE_SCAN_SECONDS");
        long parsed = (v && v[0]) ? strtol(v, NULL, 10) : 3600;
        cached = (parsed > 0) ? parsed : 3600;
    }
    return cached;
}

static long long flywire_monotonic_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec;
}

static bool g_scanned_once = false;
static bool g_scan_overflowed = false;
static long long g_last_scan = 0;

/* Queue missing files and profile images when a scan is due. Inside the
 * fork gate, with an open main connection. Only the supervisor's FlyWire
 * thread calls this, so the scan state needs no lock. */
static bool flywire_missing_scan_due(void) {
    return !g_scanned_once || access(FLYWIRE_RESCAN_PATH, F_OK) == 0 ||
           flywire_monotonic_seconds() - g_last_scan >= flywire_file_scan_seconds() ||
           (g_scan_overflowed && flywire_pending_file_count() == 0);
}

static void flywire_maybe_scan_missing(sqlite3 *conn) {
    long long now = flywire_monotonic_seconds();
    if (!flywire_missing_scan_due()) return;
    if (unlink(FLYWIRE_RESCAN_PATH) == 0) g_scan_cursor = 0; /* a peer asked for a full scan */
    g_scan_overflowed = flywire_queue_bad_files(conn);
    flywire_queue_missing_profiles(conn);
    g_scanned_once = true;
    g_last_scan = now;
}

/* Cluster primary: repair this node's own missing files from its peers. A
 * node promoted after a failover holds the rows but may lack bytes that only
 * the old primary or another replica received. Same cadence as replicas;
 * at most one file and one profile image per call. */
void flywire_primary_file_repair_iteration(void) {
    if (!flywire_cluster_active() || g_flywire.n_nodes < 2) return;
    /* Nothing to scan or fetch: skip the DB open on this tick. */
    if (!flywire_missing_scan_due() && !flywire_pending_any()) return;
    char file_path[PATH_MAX] = {0};
    long long expected = 0;
    int file_id = 0;
    flywire_pending_profile profile = {0};

    fly_forkgate_enter();
    sqlite3 *conn = NULL;
    bool open_ok = fly_db_open_main(&conn) == SQLITE_OK;
    if (open_ok) open_ok = db_configure_connection(conn);
    if (!open_ok) {
        if (conn) sqlite3_close(conn);
        fly_forkgate_leave();
        return;
    }
    flywire_maybe_scan_missing(conn);
    file_id = flywire_dequeue_file();
    if (file_id > 0)
        flywire_fetch_file_path(file_id, conn, file_path, sizeof(file_path), &expected);
    profile = flywire_dequeue_profile();
    sqlite3_close(conn);
    fly_forkgate_leave();

    if (file_id > 0 && file_path[0])
        flywire_download_file_bytes(file_id, file_path, expected);
    if (profile.user_id > 0)
        flywire_download_bytes(profile.user_id, profile.source_path, profile.file_path, 0);
}

int flywire_replica_iteration(void) {
    char file_path[PATH_MAX] = {0};
    long long expected = 0;
    int file_id = 0;
    flywire_pending_profile profile = {0};

    fly_forkgate_enter();
    sqlite3 *conn = NULL;
    bool open_ok = fly_db_open_main(&conn) == SQLITE_OK;
    if (open_ok) open_ok = db_configure_connection(conn);
    if (!open_ok) {
        CWIST_LOG_ERROR("flywire: cannot open %s", fly_db_main_location());
        if (conn) sqlite3_close(conn);
        fly_forkgate_leave();
        return -1;
    }

    long long since = flywire_checkpoint_read();
    int rc = flywire_poll_once(conn, since);
    if (rc == 0) {
        flywire_maybe_scan_missing(conn);
        file_id = flywire_dequeue_file();
        if (file_id > 0)
            flywire_fetch_file_path(file_id, conn, file_path, sizeof(file_path), &expected);
        profile = flywire_dequeue_profile();
    }
    sqlite3_close(conn);
    fly_forkgate_leave();

    if (file_id > 0 && file_path[0])
        flywire_download_file_bytes(file_id, file_path, expected);
    if (profile.user_id > 0)
        flywire_download_bytes(profile.user_id, profile.source_path, profile.file_path, 0);
    if (rc == 0) flywire_appearance_sync();
    return rc;
}

static void *flywire_replica_loop(void *arg) {
    (void)arg;
    while (atomic_load_explicit(&g_flywire_running, memory_order_acquire)) {
        sleep((unsigned)flywire_poll_seconds());
        if (!atomic_load_explicit(&g_flywire_running, memory_order_acquire)) break;
        if (flywire_replica_iteration() == 1) {
            /* Journal purged past our checkpoint: back off hard and keep
             * telling the operator to reseed. Never auto-restore. */
            sleep(300);
        }
        flywire_status_tick();
        /* CWIST full GC is enabled process-wide; this long-lived thread would
         * otherwise accumulate tracked allocations until it exits. */
        cwist_gc_scope_flush();
    }
    return NULL;
}

bool flywire_start(void) {
    /* Failover cluster: one thread decides roles and, while this node is a
     * replica, also runs the apply rounds (flywire_cluster.c). */
    if (flywire_cluster_configured()) return flywire_cluster_start();
    /* A primary only keeps its own node report fresh for the admin view. */
    if (flywire_is_primary()) return flywire_status_start_primary_thread();
    if (!flywire_is_replica()) return true; /* off: nothing to spawn */
    atomic_store_explicit(&g_flywire_running, true, memory_order_release);
    pthread_t thread;
    if (pthread_create(&thread, NULL, flywire_replica_loop, NULL) != 0) {
        atomic_store_explicit(&g_flywire_running, false, memory_order_release);
        CWIST_LOG_ERROR("flywire: failed to start the replica apply loop");
        return false;
    }
    pthread_detach(thread);
    CWIST_LOG_INFO("flywire: replica mode, syncing from %s every %d s",
                   flywire_primary_url(), flywire_poll_seconds());
    return true;
}

void flywire_stop(void) {
    flywire_cluster_stop();
    atomic_store_explicit(&g_flywire_running, false, memory_order_release);
}

/* ---- Admin promotion request flow ----
 *
 * A user registered on a replica asks for admin; the replica forwards the
 * request to the primary's /flywire/promote-request (token-authenticated),
 * where a webmail message is created for the primary's first admin. Approval
 * itself happens through the existing admin dashboard role change, which is
 * journaled as a normal "user" upsert and therefore flows back to replicas. */

static void flywire_redirect(cwist_http_response *res, const char *url) {
    res->status_code = (cwist_http_status_t)302;
    cwist_http_header_add(&res->headers, "Location", url);
    cwist_sstring_assign(res->body, "");
    cwist_http_header_add(&res->headers, "Content-Length", "0");
}

/* POST /flywire/request-admin - replica only (404 otherwise). Forwards the
 * current user's username/email/password_hash to the primary so the account
 * can be created (or matched) there and an admin notified. */
void handler_flywire_request_admin(cwist_http_request *req, cwist_http_response *res) {
    if (!flywire_is_replica()) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not found");
        return;
    }
    int uid = 0;
    char role[32] = {0};
    if (!auth_require_login(req, res, &uid, role, sizeof(role))) return;
    if (strcmp(role, "admin") == 0) {
        flywire_redirect(res, "/account/settings");
        return;
    }
    cJSON *user = db_user_get_by_id(req->db, uid);
    if (!user) {
        flywire_redirect(res, "/account/settings?msg=admin_request_failed");
        return;
    }
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "username",
        cJSON_GetObjectItem(user, "username") && cJSON_GetObjectItem(user, "username")->valuestring
            ? cJSON_GetObjectItem(user, "username")->valuestring : "");
    cJSON_AddStringToObject(body, "email",
        cJSON_GetObjectItem(user, "email") && cJSON_GetObjectItem(user, "email")->valuestring
            ? cJSON_GetObjectItem(user, "email")->valuestring : "");
    cJSON_AddStringToObject(body, "password_hash",
        cJSON_GetObjectItem(user, "password_hash") && cJSON_GetObjectItem(user, "password_hash")->valuestring
            ? cJSON_GetObjectItem(user, "password_hash")->valuestring : "");
    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    cJSON_Delete(user);
    if (!payload) {
        flywire_redirect(res, "/account/settings?msg=admin_request_failed");
        return;
    }


    flywire_buf buf = {0};
    CURL *curl = curl_easy_init();
    bool ok = false;
    if (curl) {
        char token_hdr[192];
        snprintf(token_hdr, sizeof(token_hdr), "X-FlyWire-Token: %s", flywire_token());
        struct curl_slist *headers = NULL;
        headers = curl_slist_append(headers, token_hdr);
        headers = curl_slist_append(headers, "Content-Type: application/json");
        struct curl_slist *route = flywire_route_primary(curl, "/flywire/promote-request");
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, flywire_feed_write);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        CURLcode rc = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_slist_free_all(headers);
        curl_slist_free_all(route);
        curl_easy_cleanup(curl);
        ok = (rc == CURLE_OK) && status >= 200 && status < 300;
    }
    free(buf.data);
    free(payload);
    if (!ok) CWIST_LOG_WARN("flywire: admin promotion request to primary failed");
    flywire_redirect(res, ok ? "/account/settings?msg=admin_requested"
                             : "/account/settings?msg=admin_request_failed");
}

/* POST /flywire/promote-request - primary only (404 otherwise), token
 * REQUIRED (constant-time compare, same as the feed). Creates the requesting
 * user locally when unknown, then notifies the first admin via webmail. */
void handler_flywire_promote_request(cwist_http_request *req, cwist_http_response *res) {
    if (!flywire_is_primary()) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not found");
        return;
    }
    const char *token = cwist_http_header_get(req->headers, "X-FlyWire-Token");
    if (!token || !token[0]) token = cwist_query_map_get(req->query_params, "token");
    if (!flywire_token_eq(token ? token : "", flywire_token())) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "unauthorized");
        flywire_send_json(res, err, CWIST_HTTP_UNAUTHORIZED);
        cJSON_Delete(err);
        return;
    }
    cJSON *doc = (req->body && req->body->data) ? cJSON_Parse(req->body->data) : NULL;
    if (!doc) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "bad_json");
        flywire_send_json(res, err, CWIST_HTTP_BAD_REQUEST);
        cJSON_Delete(err);
        return;
    }
    const char *username = cJSON_GetObjectItem(doc, "username") && cJSON_IsString(cJSON_GetObjectItem(doc, "username"))
                               ? cJSON_GetObjectItem(doc, "username")->valuestring : NULL;
    const char *email = cJSON_GetObjectItem(doc, "email") && cJSON_IsString(cJSON_GetObjectItem(doc, "email"))
                            ? cJSON_GetObjectItem(doc, "email")->valuestring : "";
    const char *password_hash = cJSON_GetObjectItem(doc, "password_hash") && cJSON_IsString(cJSON_GetObjectItem(doc, "password_hash"))
                                    ? cJSON_GetObjectItem(doc, "password_hash")->valuestring : "";
    if (!username || !username[0] || strlen(username) >= 128) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "missing_fields");
        flywire_send_json(res, err, CWIST_HTTP_BAD_REQUEST);
        cJSON_Delete(err);
        cJSON_Delete(doc);
        return;
    }

    cJSON *existing = db_user_get_by_username(req->db, username);
    if (!existing) {
        /* Unknown on the primary: create with role "user", verified, storing
         * the hash as given. db_user_create / db_user_set_email_verified
         * journal the row normally, so the replica that asked gets the
         * account back through the regular sync. */
        if (db_user_create(req->db, username, email, password_hash)) {
            cJSON *created = db_user_get_by_username(req->db, username);
            if (created) {
                int new_id = cJSON_GetObjectItem(created, "id") ? cJSON_GetObjectItem(created, "id")->valueint : 0;
                if (new_id > 0) db_user_set_email_verified(req->db, new_id, true);
                cJSON_Delete(created);
            }
            CWIST_LOG_INFO("flywire: promote-request created user '%s' on the primary", username);
        } else {
            CWIST_LOG_ERROR("flywire: promote-request could not create user '%s'", username);
        }
    }
    if (existing) cJSON_Delete(existing);

    /* Notify the primary's first admin by webmail. */
    int admin_id = 0;
    char admin_email[256] = {0};
    {
        sqlite3 *conn = fly_db_conn(req->db);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(conn, "SELECT id, email FROM users WHERE role='admin' ORDER BY id LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) {
                admin_id = sqlite3_column_int(st, 0);
                const char *e = (const char *)sqlite3_column_text(st, 1);
                if (e) snprintf(admin_email, sizeof(admin_email), "%s", e);
            }
            sqlite3_finalize(st);
        }
    }
    if (admin_id > 0) {
        char from[320];
        snprintf(from, sizeof(from), "postmaster@%s", fly_mail_domain());
        char subject[192];
        snprintf(subject, sizeof(subject), "Admin promotion request: %s", username);
        char body[1024];
        snprintf(body, sizeof(body),
                 "User '%s' (email: %s) registered on a FlyWire replica and requests the admin role.\n\n"
                 "Approve by promoting this user in the admin dashboard.\n",
                 username, email && email[0] ? email : "(none given)");
        if (db_email_create(req->db, admin_id, MAIL_FOLDER_INBOX, from, admin_email,
                            subject, body, NULL, NULL) > 0) {
            CWIST_LOG_INFO("flywire: admin promotion request for '%s' delivered to admin uid=%d",
                           username, admin_id);
        }
    } else {
        CWIST_LOG_WARN("flywire: promote-request for '%s' but no admin user exists on the primary",
                       username);
    }

    cJSON *out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", true);
    flywire_send_json(res, out, CWIST_HTTP_OK);
    cJSON_Delete(out);
    cJSON_Delete(doc);
}

/* ---- Replica write-through proxy ---- */

typedef struct {
    cwist_sstring *body;
} flywire_proxy_ctx;

static size_t flywire_proxy_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    flywire_proxy_ctx *ctx = (flywire_proxy_ctx *)userdata;
    cwist_sstring_append_len(ctx->body, (const char *)ptr, size * nmemb);
    return size * nmemb;
}

/* Request headers forwarded to the primary: everything the handler may
 * read except hop-by-hop and framing headers, which curl sets for its own
 * connection. Endpoints keep their state in custom headers (TASFA chunks
 * carry upload id, token, chunk index and hash tags in X-TASFA-*), so an
 * allowlist silently broke them with "missing headers". Accept-Encoding is
 * dropped too: the reply is relayed without its Content-Encoding. */
static bool flywire_proxy_fwd_header(const char *key) {
    static const char *const drop[] = {
        "Host", "Content-Length", "Connection", "Keep-Alive", "Transfer-Encoding",
        "TE", "Trailer", "Upgrade", "Expect", "Proxy-Connection", "Proxy-Authorization",
        "Accept-Encoding", "HTTP2-Settings", NULL
    };
    if (!key[0] || key[0] == ':') return false; /* HTTP/2 pseudo-headers */
    for (int i = 0; drop[i]; i++)
        if (strcasecmp(key, drop[i]) == 0) return false;
    return true;
}

/* Header names we relay back from the primary's response. */
static bool flywire_proxy_relay_header(const char *key) {
    return strcasecmp(key, "Location") == 0 ||
           strcasecmp(key, "Set-Cookie") == 0 ||
           strcasecmp(key, "Content-Type") == 0 ||
           strcasecmp(key, "Retry-After") == 0 ||
           strncasecmp(key, "X-TASFA-", 8) == 0;
}

bool flywire_proxy_write(cwist_http_request *req, cwist_http_response *res) {
    if (!flywire_cluster_active()) {
        const char *base = flywire_primary_url();
        if (!base || !base[0]) return false;
    }

    char url[2048];
    const char *path = (req->path && req->path->data) ? req->path->data : "/";
    const char *query = (req->query && req->query->data && req->query->size) ? req->query->data : NULL;
    snprintf(url, sizeof(url), "%s%s%s%s", path[0] == '/' ? "" : "/", path,
             query ? "?" : "", query ? query : "");

    const char *method = cwist_http_method_to_string(req->method);
    if (!method || !method[0]) method = "POST";

    struct curl_slist *headers = NULL;
    for (cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (!h->key || !h->key->data || !h->value || !h->value->data) continue;
        if (!flywire_proxy_fwd_header(h->key->data)) continue;
        char line[1400];
        snprintf(line, sizeof(line), "%s: %s", h->key->data, h->value->data);
        headers = curl_slist_append(headers, line);
    }
    /* curl would otherwise send Expect: 100-continue for a large body and
     * wait a round trip to the primary before streaming the chunk. */
    headers = curl_slist_append(headers, "Expect:");

    flywire_proxy_ctx ctx = { .body = res->body };
    cwist_sstring_assign(res->body, "");

    /* Thread-local easy handle: curl_easy_reset keeps the connection cache
     * (and TLS session) alive, so repeated writes to the primary skip the
     * ~0.3s handshake and pay one request RTT instead. Handles never escape
     * their worker thread, so no locking is needed. */
    static __thread CURL *t_curl = NULL;
    if (!t_curl) t_curl = curl_easy_init();
    CURL *curl = t_curl;
    if (!curl) {
        curl_slist_free_all(headers);
        return false;
    }
    curl_easy_reset(curl);
    struct curl_slist *route = flywire_route_primary(curl, url);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    if (req->body && req->body->data && req->body->size) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req->body->data);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)req->body->size);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, flywire_proxy_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    /* Chunked upload POSTs proxy large bodies; a video chunk over a slow
     * link easily exceeds a minute end-to-end. Allow generous headroom. */
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (rc != CURLE_OK || status <= 0) {
        CWIST_LOG_WARN("flywire: write proxy to %s %s failed: %s", method, url, curl_easy_strerror(rc));
        /* A handle that hit a transport error may hold a stale connection;
         * drop it so the next call starts clean. */
        curl_easy_cleanup(curl);
        t_curl = NULL;
        curl_slist_free_all(headers);
        curl_slist_free_all(route);
        return false;
    }

    res->status_code = (cwist_http_status_t)status;
    /* Relay selected response headers (multiple Set-Cookie supported). */
    struct curl_header *prev = NULL;
    struct curl_header *h = NULL;
    while ((h = curl_easy_nextheader(curl, CURLH_HEADER, 0, prev)) != NULL) {
        if (flywire_proxy_relay_header(h->name))
            cwist_http_header_add(&res->headers, h->name, h->value);
        prev = h;
    }
    CWIST_LOG_INFO("flywire: proxied %s %s -> %ld (%zu bytes)", method, path, status, res->body->size);
    /* Keep t_curl (and its warm connection cache) for the next write. */
    curl_slist_free_all(headers);
    curl_slist_free_all(route);
    return true;
}

/* ---- Appearance sync ----
 *
 * Appearance lives in files, not the journal: layout.settings,
 * fonts.settings, data/custom-theme.json, blog.settings use_special_modes
 * and the uploaded font/webfont files. The primary advertises a digest of
 * them in every feed response; a replica that sees a new digest pulls
 * GET /flywire/appearance, writes the files and bumps the shared appearance
 * version so its workers reload them. */

static const char *const FLYWIRE_APPEARANCE_TEXT[] = {"layout.settings", "fonts.settings", "data/custom-theme.json"};
#define FLYWIRE_APPEARANCE_TEXT_COUNT (sizeof(FLYWIRE_APPEARANCE_TEXT) / sizeof(FLYWIRE_APPEARANCE_TEXT[0]))
#define FLYWIRE_APPEARANCE_TEXT_MAX (1024 * 1024)

static char *flywire_read_text(const char *path, size_t max) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *data = malloc(max + 1);
    size_t n = data ? fread(data, 1, max + 1, f) : 0;
    fclose(f);
    if (!data || n > max) { free(data); return NULL; }
    data[n] = '\0';
    return data;
}

static void flywire_special_modes(char *out, size_t out_size) {
    out[0] = '\0';
    FILE *f = fopen("blog.settings", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "use_special_modes=", 18) != 0) continue;
        line[strcspn(line, "\r\n")] = '\0';
        snprintf(out, out_size, "%s", line + 18);
        break;
    }
    fclose(f);
}

static bool flywire_appearance_asset(const char *dir, const char *name) {
    if (name[0] == '.' || strstr(name, ".tmp.") || strstr(name, ".part")) return false;
    if (strcmp(dir, "public/js") == 0) return strcmp(name, "appearance-webfont.js") == 0;
    return strncmp(name, "appearance-", 11) == 0;
}

/* Calls @p fn for each uploaded appearance asset on this node. */
static void flywire_appearance_assets(void (*fn)(const char *path, long long size, void *ctx), void *ctx) {
    static const char *const dirs[] = {"public/fonts", "public/js"};
    for (size_t d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (!flywire_appearance_asset(dirs[d], entry->d_name)) continue;
            char path[PATH_MAX];
            struct stat st;
            snprintf(path, sizeof(path), "%s/%s", dirs[d], entry->d_name);
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) fn(path, (long long)st.st_size, ctx);
        }
        closedir(dir);
    }
}

static void flywire_fnv(uint64_t *h, const void *data, size_t len) {
    const unsigned char *p = data;
    for (size_t i = 0; i < len; i++) { *h ^= p[i]; *h *= 1099511628211ULL; }
}

static void flywire_digest_asset(const char *path, long long size, void *ctx) {
    uint64_t *h = ctx;
    flywire_fnv(h, path, strlen(path) + 1);
    flywire_fnv(h, &size, sizeof(size));
}

void flywire_appearance_digest(char *out, size_t out_size) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < FLYWIRE_APPEARANCE_TEXT_COUNT; i++) {
        char *text = flywire_read_text(FLYWIRE_APPEARANCE_TEXT[i], FLYWIRE_APPEARANCE_TEXT_MAX);
        flywire_fnv(&h, FLYWIRE_APPEARANCE_TEXT[i], strlen(FLYWIRE_APPEARANCE_TEXT[i]) + 1);
        if (text) flywire_fnv(&h, text, strlen(text));
        free(text);
    }
    char modes[256];
    flywire_special_modes(modes, sizeof(modes));
    flywire_fnv(&h, modes, strlen(modes) + 1);
    /* Uploaded files are named per upload, so path + size identify them. */
    flywire_appearance_assets(flywire_digest_asset, &h);
    snprintf(out, out_size, "%016llx", (unsigned long long)h);
}

static void flywire_list_asset(const char *path, long long size, void *ctx) {
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "path", path);
    cJSON_AddNumberToObject(item, "size", (double)size);
    cJSON_AddItemToArray((cJSON *)ctx, item);
}

/* GET /flywire/appearance (primary only, X-FlyWire-Token). */
void handler_flywire_appearance(cwist_http_request *req, cwist_http_response *res) {
    if (!flywire_is_primary()) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not found");
        return;
    }
    if (!flywire_request_authorized(req)) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", "unauthorized");
        flywire_send_json(res, err, CWIST_HTTP_UNAUTHORIZED);
        cJSON_Delete(err);
        return;
    }
    cJSON *doc = cJSON_CreateObject();
    cJSON_AddBoolToObject(doc, "ok", true);
    char digest[32];
    flywire_appearance_digest(digest, sizeof(digest));
    cJSON_AddStringToObject(doc, "digest", digest);
    cJSON *texts = cJSON_AddObjectToObject(doc, "files");
    for (size_t i = 0; i < FLYWIRE_APPEARANCE_TEXT_COUNT; i++) {
        char *text = flywire_read_text(FLYWIRE_APPEARANCE_TEXT[i], FLYWIRE_APPEARANCE_TEXT_MAX);
        if (text) cJSON_AddStringToObject(texts, FLYWIRE_APPEARANCE_TEXT[i], text);
        else cJSON_AddNullToObject(texts, FLYWIRE_APPEARANCE_TEXT[i]);
        free(text);
    }
    char modes[256];
    flywire_special_modes(modes, sizeof(modes));
    cJSON_AddStringToObject(doc, "special_modes", modes);
    cJSON *assets = cJSON_AddArrayToObject(doc, "assets");
    flywire_appearance_assets(flywire_list_asset, assets);
    flywire_send_json(res, doc, CWIST_HTTP_OK);
    cJSON_Delete(doc);
}

static bool flywire_write_atomic(const char *path, const char *data, size_t len) {
    char temporary[PATH_MAX];
    if (snprintf(temporary, sizeof(temporary), "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof(temporary)) return false;
    FILE *f = fopen(temporary, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, len, f) == len && fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(temporary, path) != 0) { unlink(temporary); return false; }
    return true;
}

/* Replace only the use_special_modes line: the rest of a replica's
 * blog.settings is its own (ports, TLS, advertised HTTP/3 port...). */
static bool flywire_set_special_modes(const char *modes) {
    if (!modes || !modes[0] || strchr(modes, '\n') || strchr(modes, '\r')) return false;
    char *text = flywire_read_text("blog.settings", FLYWIRE_APPEARANCE_TEXT_MAX);
    if (!text) return false;
    size_t cap = strlen(text) + strlen(modes) + 64;
    char *out = malloc(cap);
    if (!out) { free(text); return false; }
    size_t used = 0;
    bool replaced = false;
    for (char *line = text; *line;) {
        char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) + 1 : strlen(line);
        if (strncmp(line, "use_special_modes=", 18) == 0) {
            used += (size_t)snprintf(out + used, cap - used, "use_special_modes=%s\n", modes);
            replaced = true;
        } else {
            memcpy(out + used, line, len);
            used += len;
        }
        line += len;
    }
    if (!replaced) {
        if (used && out[used - 1] != '\n') out[used++] = '\n';
        used += (size_t)snprintf(out + used, cap - used, "use_special_modes=%s\n", modes);
    }
    bool ok = flywire_write_atomic("blog.settings", out, used);
    free(out);
    free(text);
    return ok;
}

static bool flywire_appearance_safe_asset(const char *path) {
    if (!path || strstr(path, "..") || strchr(path, '\\')) return false;
    const char *slash = strrchr(path, '/');
    if (!slash || !is_safe_filename_segment(slash + 1)) return false;
    char dir[64];
    size_t dl = (size_t)(slash - path);
    if (dl >= sizeof(dir)) return false;
    memcpy(dir, path, dl);
    dir[dl] = '\0';
    return (strcmp(dir, "public/fonts") == 0 || strcmp(dir, "public/js") == 0) &&
           flywire_appearance_asset(dir, slash + 1);
}

typedef struct { cJSON *assets; } flywire_prune_ctx;

/* Drop local uploads the primary no longer has (replaced or removed fonts). */
static void flywire_prune_asset(const char *path, long long size, void *ctx) {
    (void)size;
    cJSON *assets = ((flywire_prune_ctx *)ctx)->assets;
    cJSON *item;
    cJSON_ArrayForEach(item, assets) {
        cJSON *p = cJSON_GetObjectItem(item, "path");
        if (cJSON_IsString(p) && strcmp(p->valuestring, path) == 0) return;
    }
    unlink(path);
}

static char g_flywire_primary_appearance[32];
static char g_flywire_applied_appearance[32];

/* Pull and apply the primary's appearance. Returns true when applied. */
static bool flywire_appearance_pull(void) {
    flywire_buf buf = {0};
    CURL *curl = curl_easy_init();
    if (!curl) return false;
    char token_hdr[192];
    snprintf(token_hdr, sizeof(token_hdr), "X-FlyWire-Token: %s", flywire_token());
    struct curl_slist *headers = curl_slist_append(NULL, token_hdr);
    struct curl_slist *route = flywire_route_primary(curl, "/flywire/appearance");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, flywire_feed_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_slist_free_all(route);
    curl_easy_cleanup(curl);
    cJSON *doc = (rc == CURLE_OK && status == 200 && buf.data) ? cJSON_Parse(buf.data) : NULL;
    free(buf.data);
    if (!doc || !cJSON_IsTrue(cJSON_GetObjectItem(doc, "ok"))) {
        CWIST_LOG_WARN("flywire: appearance fetch failed (curl=%d http=%ld)", (int)rc, status);
        cJSON_Delete(doc);
        return false;
    }
    bool ok = true;
    /* Font and script files first, so the new settings never point at a
     * file this node does not have yet. */
    cJSON *assets = cJSON_GetObjectItem(doc, "assets");
    cJSON *item;
    cJSON_ArrayForEach(item, assets) {
        cJSON *p = cJSON_GetObjectItem(item, "path");
        cJSON *s = cJSON_GetObjectItem(item, "size");
        if (!cJSON_IsString(p) || !cJSON_IsNumber(s) || !flywire_appearance_safe_asset(p->valuestring)) continue;
        long long size = (long long)s->valuedouble;
        /* Fixed-name script: content can change at the same size. */
        if (strcmp(p->valuestring, "public/js/appearance-webfont.js") == 0) unlink(p->valuestring);
        char source[PATH_MAX];
        snprintf(source, sizeof(source), "/assets/%s", p->valuestring + 7); /* public/x -> /assets/x */
        flywire_download_bytes(0, source, p->valuestring, size);
        if (!flywire_file_bytes_ok(p->valuestring, size)) ok = false;
    }
    if (!ok) {
        CWIST_LOG_WARN("flywire: appearance assets incomplete; will retry");
        cJSON_Delete(doc);
        return false;
    }
    cJSON *files = cJSON_GetObjectItem(doc, "files");
    for (size_t i = 0; i < FLYWIRE_APPEARANCE_TEXT_COUNT; i++) {
        cJSON *t = cJSON_GetObjectItem(files, FLYWIRE_APPEARANCE_TEXT[i]);
        if (cJSON_IsString(t)) {
            if (!flywire_write_atomic(FLYWIRE_APPEARANCE_TEXT[i], t->valuestring, strlen(t->valuestring))) ok = false;
        } else if (cJSON_IsNull(t) && strcmp(FLYWIRE_APPEARANCE_TEXT[i], "data/custom-theme.json") == 0) {
            unlink(FLYWIRE_APPEARANCE_TEXT[i]);
        }
    }
    cJSON *modes = cJSON_GetObjectItem(doc, "special_modes");
    if (cJSON_IsString(modes) && modes->valuestring[0] && !flywire_set_special_modes(modes->valuestring)) ok = false;
    if (ok) {
        flywire_prune_ctx prune = {assets};
        flywire_appearance_assets(flywire_prune_asset, &prune);
        engine_bdr_bump_appearance();
        CWIST_LOG_INFO("flywire: appearance synced from the primary");
    }
    cJSON_Delete(doc);
    return ok;
}

void flywire_appearance_note_primary(const char *digest) {
    if (digest) snprintf(g_flywire_primary_appearance, sizeof(g_flywire_primary_appearance), "%s", digest);
}

void flywire_appearance_sync(void) {
    if (!g_flywire_primary_appearance[0] ||
        strcmp(g_flywire_primary_appearance, g_flywire_applied_appearance) == 0) return;
    char want[32];
    snprintf(want, sizeof(want), "%s", g_flywire_primary_appearance);
    if (flywire_appearance_pull())
        snprintf(g_flywire_applied_appearance, sizeof(g_flywire_applied_appearance), "%s", want);
}
