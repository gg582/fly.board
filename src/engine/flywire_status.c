#define _POSIX_C_SOURCE 200809L
#include "engine/flywire_status.h"
#include "engine/flywire.h"
#include "engine/flywire_cluster.h"
#include "engine/forkgate.h"
#include "db/db_internal.h"
#include "db/db_portability.h"
#include "config/config.h"
#include "utils/utils.h"
#include <cwist/core/log.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define CWIST_INTERCEPT_MALLOC
#include <cwist/core/mem/intercept.h>

#define STATUS_DIR "data/flywire"
#define STATUS_PEERS_DIR "data/flywire/peers"
#define STATUS_SELF_PATH "data/flywire/self.json"
#define STATUS_VIEW_PATH "data/flywire/view.json"
#define AUTOUPDATE_STATUS_PATH "data/.autoupdate.status"
#define AUTOUPDATE_STATE_PATH "data/.autoupdate.state"

#define STATUS_REPORT_SECONDS 15
#define STATUS_SCAN_SECONDS 300
#define STATUS_MISSING_SAMPLE 10
/* Peer reports older than this are dropped from the feed and the view. */
#define STATUS_PEER_KEEP_SECONDS (7 * 24 * 3600)
#define STATUS_HEADER_MAX 8192

/* ---- State gathered by the FlyWire thread ---- */

static pthread_mutex_t g_st_mtx = PTHREAD_MUTEX_INITIALIZER;
static long long g_feed_ok_at = 0;
static long long g_feed_err_at = 0;
static char g_feed_err[256] = "";
static long long g_latest_seq = -1;
static long long g_fetch_ok_at = 0;
static long long g_fetch_ok_count = 0;
static long long g_fetch_err_at = 0;
static int g_fetch_err_id = 0;
static char g_fetch_err[96] = "";
static long long g_scan_at = 0;
static int g_files_total = -1;
static int g_files_missing = -1;
static int g_missing_sample[STATUS_MISSING_SAMPLE];
static int g_missing_sample_n = 0;
static long long g_report_at = 0;
static char *g_report = NULL; /* last persisted self.json, compact */

static long long now_s(void) {
    return (long long)time(NULL);
}

static long long mono_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec;
}

void flywire_status_note_feed(bool ok, const char *error, long long latest_seq) {
    pthread_mutex_lock(&g_st_mtx);
    if (ok) {
        g_feed_ok_at = now_s();
        g_feed_err[0] = '\0';
        if (latest_seq >= 0) g_latest_seq = latest_seq;
    } else {
        g_feed_err_at = now_s();
        snprintf(g_feed_err, sizeof(g_feed_err), "%s", error ? error : "feed fetch failed");
    }
    pthread_mutex_unlock(&g_st_mtx);
}

void flywire_status_note_fetch(int file_id, bool ok, int curl_rc, long http_status) {
    pthread_mutex_lock(&g_st_mtx);
    if (ok) {
        g_fetch_ok_at = now_s();
        g_fetch_ok_count++;
        if (g_fetch_err_id == file_id) {
            g_fetch_err_id = 0;
            g_fetch_err[0] = '\0';
        }
    } else {
        g_fetch_err_at = now_s();
        g_fetch_err_id = file_id;
        snprintf(g_fetch_err, sizeof(g_fetch_err), "curl=%d http=%ld", curl_rc, http_status);
    }
    pthread_mutex_unlock(&g_st_mtx);
}

/* ---- Small file helpers ---- */

static bool write_atomic(const char *path, const char *data) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path) >= (int)sizeof(tmp)) return false;
    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    size_t len = strlen(data), off = 0;
    bool ok = fchmod(fd, 0644) == 0;
    while (ok && off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
        } else {
            off += (size_t)w;
        }
    }
    if (close(fd) != 0) ok = false;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static cJSON *read_json(const char *path) {
    size_t len = 0;
    char *data = file_read(path, &len);
    if (!data) return NULL;
    cJSON *j = cJSON_Parse(data);
    cwist_free(data);
    return j;
}

static void ensure_dirs(void) {
    dir_ensure(STATUS_DIR);
    dir_ensure(STATUS_PEERS_DIR);
}

/* Node names become file names on the primary: keep [A-Za-z0-9._-]. */
static void sanitize_name(const char *in, char *out, size_t out_size) {
    size_t n = 0;
    for (const char *p = in ? in : ""; *p && n + 1 < out_size; p++) {
        char c = *p;
        bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '-' || c == '_';
        out[n++] = keep ? c : '_';
    }
    out[n] = '\0';
    if (!out[0] || out[0] == '.') {
        char rest[128];
        snprintf(rest, sizeof(rest), "%s", out[0] ? out + 1 : "unknown");
        snprintf(out, out_size, "node_%.*s", (int)(out_size > 6 ? out_size - 6 : 0), rest);
    }
}

static void node_name(char *out, size_t out_size) {
    if (flywire_cluster_active() && g_flywire.self_idx >= 0 && g_flywire.self_idx < g_flywire.n_nodes) {
        snprintf(out, out_size, "%s", g_flywire.nodes[g_flywire.self_idx]);
        return;
    }
    char host[256] = {0};
    if (gethostname(host, sizeof(host) - 1) != 0 || !host[0]) snprintf(host, sizeof(host), "unknown");
    snprintf(out, out_size, "%s", host);
}

static const char *node_role(void) {
    if (flywire_cluster_active())
        return flywire_cluster_current_primary() == g_flywire.self_idx ? "primary" : "replica";
    const char *mode = flywire_mode();
    return (mode && mode[0]) ? mode : "off";
}

/* data/.autoupdate.status (written by fly-autoupdate after each cycle) and
 * data/.autoupdate.state (last applied / last failed release). */
static cJSON *autoupdate_json(void) {
    cJSON *o = NULL;
    const char *paths[2] = {AUTOUPDATE_STATUS_PATH, AUTOUPDATE_STATE_PATH};
    for (int i = 0; i < 2; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        if (!o) o = cJSON_CreateObject();
        char line[1024];
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = '\0';
            char *eq = strchr(line, '=');
            if (!eq || eq == line) continue;
            *eq = '\0';
            const char *key = line, *val = eq + 1;
            if (cJSON_GetObjectItem(o, key)) continue;
            if (!strcmp(key, "at") || !strcmp(key, "ok"))
                cJSON_AddNumberToObject(o, key, (double)atoll(val));
            else if (!strcmp(key, "last") || !strcmp(key, "failed") || !strcmp(key, "message"))
                cJSON_AddStringToObject(o, key, val);
        }
        fclose(f);
    }
    return o;
}

/* Count upload files whose bytes are missing or the wrong size. Pure
 * SQLite + stat; the caller holds the fork gate. */
static void scan_missing(sqlite3 *conn, long long *journal_max) {
    int total = 0, missing = 0, n = 0;
    int sample[STATUS_MISSING_SAMPLE];
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(conn, "SELECT id, file_path, size FROM files WHERE file_path LIKE 'public/uploads/%'",
                           -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            total++;
            const char *p = (const char *)sqlite3_column_text(st, 1);
            long long expected = sqlite3_column_int64(st, 2);
            struct stat fst;
            bool ok = p && stat(p, &fst) == 0 && S_ISREG(fst.st_mode) &&
                      (expected > 0 ? (long long)fst.st_size == expected : fst.st_size > 0);
            if (ok) continue;
            missing++;
            if (n < STATUS_MISSING_SAMPLE) sample[n++] = sqlite3_column_int(st, 0);
        }
        sqlite3_finalize(st);
    } else {
        total = -1;
        missing = -1;
    }
    *journal_max = -1;
    if (sqlite3_prepare_v2(conn, "SELECT MAX(seq) FROM sync_journal", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL)
            *journal_max = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    pthread_mutex_lock(&g_st_mtx);
    g_files_total = total;
    g_files_missing = missing;
    g_missing_sample_n = n;
    memcpy(g_missing_sample, sample, (size_t)n * sizeof(int));
    pthread_mutex_unlock(&g_st_mtx);
}

static long long g_journal_max = -1;

void flywire_status_tick(void) {
    long long mono = mono_s();
    if (g_report_at && mono - g_report_at < STATUS_REPORT_SECONDS) return;

    if (!g_scan_at || mono - g_scan_at >= STATUS_SCAN_SECONDS) {
        fly_forkgate_enter();
        sqlite3 *conn = NULL;
        bool open_ok = fly_db_open_main(&conn) == SQLITE_OK && db_configure_connection(conn);
        if (open_ok) scan_missing(conn, &g_journal_max);
        if (conn) sqlite3_close(conn);
        fly_forkgate_leave();
        g_scan_at = mono;
    }

    char name[256];
    node_name(name, sizeof(name));
    const char *role = node_role();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "node", name);
    cJSON_AddStringToObject(o, "role", role);
    cJSON_AddStringToObject(o, "version", flywire_site_version());
    cJSON_AddNumberToObject(o, "at", (double)now_s());
    cJSON_AddNumberToObject(o, "checkpoint", (double)flywire_checkpoint_read());
    cJSON_AddNumberToObject(o, "journal_max", (double)g_journal_max);

    pthread_mutex_lock(&g_st_mtx);
    if (!strcmp(role, "replica")) {
        cJSON_AddNumberToObject(o, "latest_seq", (double)g_latest_seq);
        cJSON_AddNumberToObject(o, "feed_ok_at", (double)g_feed_ok_at);
        if (g_feed_err[0] && g_feed_err_at >= g_feed_ok_at) {
            cJSON_AddStringToObject(o, "feed_error", g_feed_err);
            cJSON_AddNumberToObject(o, "feed_error_at", (double)g_feed_err_at);
        }
    }
    cJSON_AddNumberToObject(o, "files_total", g_files_total);
    cJSON_AddNumberToObject(o, "files_missing", g_files_missing);
    cJSON *sample = cJSON_AddArrayToObject(o, "missing_sample");
    for (int i = 0; i < g_missing_sample_n; i++) cJSON_AddItemToArray(sample, cJSON_CreateNumber(g_missing_sample[i]));
    cJSON_AddNumberToObject(o, "fetched_ok", (double)g_fetch_ok_count);
    if (g_fetch_err[0]) {
        cJSON_AddNumberToObject(o, "fetch_error_id", g_fetch_err_id);
        cJSON_AddStringToObject(o, "fetch_error", g_fetch_err);
        cJSON_AddNumberToObject(o, "fetch_error_at", (double)g_fetch_err_at);
    }
    pthread_mutex_unlock(&g_st_mtx);

    cJSON *au = autoupdate_json();
    if (au) cJSON_AddItemToObject(o, "autoupdate", au);

    char *compact = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!compact) return;
    ensure_dirs();
    if (!write_atomic(STATUS_SELF_PATH, compact))
        CWIST_LOG_WARN("flywire: cannot write %s: %s", STATUS_SELF_PATH, strerror(errno));
    pthread_mutex_lock(&g_st_mtx);
    free(g_report);
    g_report = compact;
    pthread_mutex_unlock(&g_st_mtx);
    g_report_at = mono;
}

char *flywire_status_header_value(void) {
    char *out = NULL;
    pthread_mutex_lock(&g_st_mtx);
    size_t len = g_report ? strlen(g_report) : 0;
    if (len > 0 && len < STATUS_HEADER_MAX && (out = malloc(len + 1)) != NULL) memcpy(out, g_report, len + 1);
    pthread_mutex_unlock(&g_st_mtx);
    return out;
}

void flywire_status_store_view(cJSON *nodes) {
    static char *last = NULL;
    if (!cJSON_IsArray(nodes)) return;
    char *s = cJSON_PrintUnformatted(nodes);
    if (!s) return;
    if (last && !strcmp(last, s)) {
        free(s);
        return;
    }
    ensure_dirs();
    if (write_atomic(STATUS_VIEW_PATH, s)) {
        free(last);
        last = s;
    } else {
        free(s);
    }
}

static void *primary_status_loop(void *arg) {
    (void)arg;
    for (;;) {
        flywire_status_tick();
        cwist_gc_scope_flush();
        sleep(5);
    }
    return NULL;
}

bool flywire_status_start_primary_thread(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, primary_status_loop, NULL) != 0) {
        CWIST_LOG_ERROR("flywire: cannot start the node status thread");
        return false;
    }
    pthread_detach(t);
    return true;
}

/* ---- Primary: reports from replicas ---- */

void flywire_status_record_peer(cwist_http_request *req) {
    const char *v = cwist_http_header_get(req->headers, "X-FlyWire-Node-Status");
    if (!v || !v[0] || strlen(v) >= STATUS_HEADER_MAX) return;
    cJSON *o = cJSON_Parse(v);
    if (!cJSON_IsObject(o)) {
        cJSON_Delete(o);
        return;
    }
    cJSON *node = cJSON_GetObjectItem(o, "node");
    cJSON *at = cJSON_GetObjectItem(o, "at");
    if (!cJSON_IsString(node) || !cJSON_IsNumber(at)) {
        cJSON_Delete(o);
        return;
    }
    char safe[128], path[PATH_MAX];
    sanitize_name(node->valuestring, safe, sizeof(safe));
    snprintf(path, sizeof(path), "%s/%s.json", STATUS_PEERS_DIR, safe);
    /* A replica polls every couple of seconds but refreshes its report every
     * 15 s: write only when the report itself changed. */
    cJSON *old = read_json(path);
    cJSON *old_at = old ? cJSON_GetObjectItem(old, "at") : NULL;
    bool same = cJSON_IsNumber(old_at) && old_at->valuedouble == at->valuedouble;
    cJSON_Delete(old);
    if (!same) {
        cJSON_DeleteItemFromObject(o, "seen_at");
        cJSON_AddNumberToObject(o, "seen_at", (double)now_s());
        char *s = cJSON_PrintUnformatted(o);
        if (s) {
            ensure_dirs();
            write_atomic(path, s);
            free(s);
        }
    }
    cJSON_Delete(o);
}

static void add_peer_files(cJSON *arr, const char *skip_node) {
    DIR *d = opendir(STATUS_PEERS_DIR);
    if (!d) return;
    struct dirent *e;
    long long now = now_s();
    while ((e = readdir(d)) != NULL) {
        size_t len = strlen(e->d_name);
        if (e->d_name[0] == '.' || len < 6 || strcmp(e->d_name + len - 5, ".json") != 0) continue;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", STATUS_PEERS_DIR, e->d_name);
        cJSON *o = read_json(path);
        if (!cJSON_IsObject(o)) {
            cJSON_Delete(o);
            continue;
        }
        cJSON *seen = cJSON_GetObjectItem(o, "seen_at");
        cJSON *node = cJSON_GetObjectItem(o, "node");
        bool keep = cJSON_IsNumber(seen) && now - (long long)seen->valuedouble < STATUS_PEER_KEEP_SECONDS &&
                    cJSON_IsString(node) && !(skip_node && !strcmp(node->valuestring, skip_node));
        if (keep) cJSON_AddItemToArray(arr, o);
        else cJSON_Delete(o);
    }
    closedir(d);
}

cJSON *flywire_status_nodes_for_feed(void) {
    cJSON *arr = cJSON_CreateArray();
    cJSON *self = read_json(STATUS_SELF_PATH);
    const char *self_node = NULL;
    if (cJSON_IsObject(self)) {
        cJSON *n = cJSON_GetObjectItem(self, "node");
        if (cJSON_IsString(n)) self_node = n->valuestring;
        cJSON_AddItemToArray(arr, self);
    } else {
        cJSON_Delete(self);
    }
    add_peer_files(arr, self_node);
    return arr;
}

/* ---- Admin view ---- */

static void annotate(cJSON *o, bool is_self) {
    long long now = now_s();
    cJSON *seen = cJSON_GetObjectItem(o, "seen_at");
    cJSON *at = cJSON_GetObjectItem(o, "at");
    long long ref = cJSON_IsNumber(seen) ? (long long)seen->valuedouble
                  : cJSON_IsNumber(at) ? (long long)at->valuedouble : 0;
    cJSON_DeleteItemFromObject(o, "self");
    cJSON_DeleteItemFromObject(o, "age");
    cJSON_AddBoolToObject(o, "self", is_self);
    cJSON_AddNumberToObject(o, "age", ref > 0 ? (double)(now - ref) : -1);
}

cJSON *flywire_status_nodes_view(void) {
    cJSON *arr = cJSON_CreateArray();
    cJSON *self = read_json(STATUS_SELF_PATH);
    char self_node[256] = "";
    if (cJSON_IsObject(self)) {
        cJSON *n = cJSON_GetObjectItem(self, "node");
        if (cJSON_IsString(n)) snprintf(self_node, sizeof(self_node), "%s", n->valuestring);
        annotate(self, true);
        cJSON_AddItemToArray(arr, self);
    } else {
        cJSON_Delete(self);
    }
    cJSON *others = cJSON_CreateArray();
    if (!strcmp(node_role(), "primary")) {
        add_peer_files(others, self_node[0] ? self_node : NULL);
    } else {
        /* A replica sees the other nodes through the primary's last feed. */
        cJSON *view = read_json(STATUS_VIEW_PATH);
        cJSON *it = NULL;
        if (cJSON_IsArray(view)) {
            cJSON_ArrayForEach(it, view) {
                cJSON *n = cJSON_GetObjectItem(it, "node");
                if (!cJSON_IsObject(it) || !cJSON_IsString(n) || !strcmp(n->valuestring, self_node)) continue;
                cJSON_AddItemToArray(others, cJSON_Duplicate(it, 1));
            }
        }
        cJSON_Delete(view);
    }
    cJSON *it = NULL;
    while ((it = cJSON_DetachItemFromArray(others, 0)) != NULL) {
        annotate(it, false);
        cJSON_AddItemToArray(arr, it);
    }
    cJSON_Delete(others);
    return arr;
}
