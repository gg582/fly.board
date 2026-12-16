#define _POSIX_C_SOURCE 200809L
#include "engine/flywire_sync.h"
#include "engine/flywire_cluster.h"
#include "config/config.h"
#include "utils/utils.h"
#include <cwist/core/log.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Cluster-wide sync request.
 *
 * After a release is deployed on one node (or on `fly_board --flywire-sync`),
 * that node sends every peer an encrypted request. The receiver leaves two
 * marker files: fly-autoupdate then forces the checkout to the latest
 * published release, and the FlyWire thread refetches missing files.
 *
 * A request only says "align now". What to align to is always the release the
 * receiver itself reads from GitHub, so a request can never name code. It is
 * bound to one receiver and must be newer than the sender's previous one, so
 * a captured request cannot be replayed. */

#define SYNC_LABEL "flywire-sync-v1"
#define SYNC_IV 12
#define SYNC_TAG 16
#define SYNC_PLAIN_MAX 96
#define SYNC_WINDOW_MS (300 * 1000LL)
#define SYNC_UPDATER_STALE_SECONDS 3600

static bool sync_key(unsigned char key[32]) {
    const char *token = flywire_token();
    if (!token || !token[0]) return false;
    unsigned int len = 0;
    return HMAC(EVP_sha256(), token, (int)strlen(token), (const unsigned char *)SYNC_LABEL,
                sizeof(SYNC_LABEL) - 1, key, &len) != NULL && len == 32;
}

bool flywire_sync_seal(const flywire_sync_msg_t *msg, char *out, size_t out_size) {
    unsigned char key[32], buf[SYNC_IV + SYNC_PLAIN_MAX + SYNC_TAG];
    char plain[SYNC_PLAIN_MAX];
    int plen = snprintf(plain, sizeof(plain), "%d %d %lld", msg->from, msg->to, msg->ts_ms);
    if (plen <= 0 || plen >= (int)sizeof(plain) || !sync_key(key) || RAND_bytes(buf, SYNC_IV) != 1) return false;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    int n = 0, tail = 0;
    bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, key, buf) == 1 &&
              EVP_EncryptUpdate(ctx, NULL, &n, (const unsigned char *)SYNC_LABEL, sizeof(SYNC_LABEL) - 1) == 1 &&
              EVP_EncryptUpdate(ctx, buf + SYNC_IV, &n, (const unsigned char *)plain, plen) == 1 &&
              EVP_EncryptFinal_ex(ctx, buf + SYNC_IV + n, &tail) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, SYNC_TAG, buf + SYNC_IV + plen) == 1;
    EVP_CIPHER_CTX_free(ctx);
    size_t total = (size_t)(SYNC_IV + plen + SYNC_TAG);
    if (!ok || out_size < total * 2 + 1) return false;
    for (size_t i = 0; i < total; i++) snprintf(out + i * 2, 3, "%02x", buf[i]);
    return true;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool flywire_sync_open(const char *sealed, flywire_sync_msg_t *msg) {
    unsigned char key[32], buf[SYNC_IV + SYNC_PLAIN_MAX + SYNC_TAG];
    size_t hl = sealed ? strlen(sealed) : 0;
    if (hl % 2 || hl / 2 <= SYNC_IV + SYNC_TAG || hl / 2 > sizeof(buf) || !sync_key(key)) return false;
    for (size_t i = 0; i < hl / 2; i++) {
        int hi = hex_digit(sealed[i * 2]), lo = hex_digit(sealed[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        buf[i] = (unsigned char)(hi << 4 | lo);
    }
    int clen = (int)(hl / 2) - SYNC_IV - SYNC_TAG;
    unsigned char plain[SYNC_PLAIN_MAX + 1];
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    int n = 0, tail = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, key, buf) == 1 &&
              EVP_DecryptUpdate(ctx, NULL, &n, (const unsigned char *)SYNC_LABEL, sizeof(SYNC_LABEL) - 1) == 1 &&
              EVP_DecryptUpdate(ctx, plain, &n, buf + SYNC_IV, clen) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, SYNC_TAG, buf + SYNC_IV + clen) == 1 &&
              EVP_DecryptFinal_ex(ctx, plain + n, &tail) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return false;
    plain[clen] = '\0';
    return sscanf((const char *)plain, "%d %d %lld", &msg->from, &msg->to, &msg->ts_ms) == 3;
}

static long long wall_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Accept each sender's requests in increasing time order only. The last one
 * is kept on disk: workers are separate processes and restarts happen. */
static bool sync_is_new(const flywire_sync_msg_t *msg) {
    long long now = wall_ms();
    if (msg->ts_ms < now - SYNC_WINDOW_MS || msg->ts_ms > now + SYNC_WINDOW_MS) return false;
    char path[64];
    snprintf(path, sizeof(path), "data/.flywire_sync_seen.%d", msg->from);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = false;
    if (flock(fd, LOCK_EX) == 0) {
        char buf[32] = {0};
        ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
        long long last = n > 0 ? strtoll(buf, NULL, 10) : 0;
        if (msg->ts_ms > last) {
            /* Fixed width: a newer value always overwrites the whole record. */
            int len = snprintf(buf, sizeof(buf), "%020lld\n", msg->ts_ms);
            ok = pwrite(fd, buf, (size_t)len, 0) == len;
        }
    }
    close(fd);
    return ok;
}

static bool sync_mark(const char *path, int from) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    char line[300];
    int n = snprintf(line, sizeof(line), "from=%s\n", g_flywire.nodes[from]);
    bool ok = n > 0 && write(fd, line, (size_t)n) == n;
    return close(fd) == 0 && ok;
}

/* fly-autoupdate rewrites its status every cycle; without a recent one nobody
 * on this node will act on the request, and the sender should know. */
static bool sync_updater_alive(void) {
    struct stat st;
    return stat("data/.autoupdate.status", &st) == 0 && time(NULL) - st.st_mtime < SYNC_UPDATER_STALE_SECONDS;
}

void handler_flywire_sync(cwist_http_request *req, cwist_http_response *res) {
    cwist_http_header_add(&res->headers, "Cache-Control", "no-store");
    cwist_http_header_add(&res->headers, "Content-Type", "application/json; charset=utf-8");
    flywire_sync_msg_t msg = {0};
    if (!flywire_cluster_configured()) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"no cluster\"}");
        return;
    }
    if (!req->body || !flywire_sync_open(req->body->data, &msg) || msg.to != g_flywire.self_idx ||
        msg.from < 0 || msg.from >= g_flywire.n_nodes || msg.from == msg.to || !sync_is_new(&msg)) {
        res->status_code = CWIST_HTTP_UNAUTHORIZED;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"rejected\"}");
        return;
    }
    bool ok = sync_mark(FLYWIRE_SYNC_REQUEST_PATH, msg.from);
    ok = sync_mark(FLYWIRE_RESCAN_PATH, msg.from) && ok;
    if (!ok) {
        CWIST_LOG_ERROR("flywire: cannot record a sync request: %s", strerror(errno));
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"cannot record the request\"}");
        return;
    }
    CWIST_LOG_WARN("flywire: %s asked this node to align with the latest release", g_flywire.nodes[msg.from]);
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, sync_updater_alive() ? "{\"ok\":true,\"updater\":true}"
                                                         : "{\"ok\":true,\"updater\":false}");
}

/* ---- Sender ---- */

typedef struct {
    char data[256];
    size_t len;
} sync_reply;

static size_t sync_reply_write(void *ptr, size_t size, size_t nmemb, void *userdata) {
    sync_reply *r = userdata;
    size_t n = size * nmemb, room = sizeof(r->data) - 1 - r->len;
    size_t take = n < room ? n : room;
    memcpy(r->data + r->len, ptr, take);
    r->len += take;
    r->data[r->len] = '\0';
    return n;
}

static bool sync_send(int node_idx, long *status, CURLcode *rc, sync_reply *reply) {
    flywire_sync_msg_t msg = {.from = g_flywire.self_idx, .to = node_idx, .ts_ms = wall_ms()};
    char sealed[2 * (SYNC_IV + SYNC_PLAIN_MAX + SYNC_TAG) + 1];
    memset(reply, 0, sizeof(*reply));
    *status = 0;
    *rc = CURLE_FAILED_INIT;
    CURL *curl = curl_easy_init();
    if (!curl) return false;
    if (!flywire_sync_seal(&msg, sealed, sizeof(sealed))) {
        curl_easy_cleanup(curl);
        return false;
    }
    struct curl_slist *headers = curl_slist_append(NULL, "Content-Type: application/octet-stream");
    struct curl_slist *route = flywire_curl_target(curl, node_idx, "/flywire/sync");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, sealed);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sync_reply_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, reply);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    *rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, status);
    curl_slist_free_all(headers);
    curl_slist_free_all(route);
    curl_easy_cleanup(curl);
    return *rc == CURLE_OK && *status == 200;
}

int flywire_sync_cli(void) {
    if (!flywire_cluster_configured()) {
        fprintf(stderr, "flywire-sync: no cluster (nodes= and self=) in flywire.settings\n");
        return 2;
    }
    int failed = 0;
    for (int i = 0; i < g_flywire.n_nodes; i++) {
        if (i == g_flywire.self_idx) continue;
        long status = 0;
        CURLcode rc = CURLE_OK;
        sync_reply reply;
        bool ok = false;
        for (int attempt = 0; attempt < 3 && !ok; attempt++) {
            if (attempt) sleep(3);
            ok = sync_send(i, &status, &rc, &reply);
            if (status == 401 || status == 404) break;
        }
        if (!ok) {
            failed++;
            fprintf(stderr, "flywire-sync: %s: failed (%s, http=%ld)%s\n", g_flywire.nodes[i],
                    curl_easy_strerror(rc), status,
                    status == 404 ? "; it runs a fly.board without /flywire/sync" : "");
        } else if (!strstr(reply.data, "\"updater\":true")) {
            failed++;
            fprintf(stderr, "flywire-sync: %s: accepted, but fly-autoupdate is not running there\n", g_flywire.nodes[i]);
        } else {
            fprintf(stderr, "flywire-sync: %s: accepted\n", g_flywire.nodes[i]);
        }
    }
    return failed ? 1 : 0;
}
