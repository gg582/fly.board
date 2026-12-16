/* Encrypted cluster sync request: sealing, and what POST /flywire/sync
 * accepts and refuses. Writes data/: run in a scratch directory. */
#include "config/config.h"
#include "engine/flywire_sync.h"
#include "utils/utils.h"
#include <cwist/net/http/http.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(c, name) do { \
    if (c) printf("PASS: %s\n", name); \
    else { printf("FAIL: %s (line %d)\n", name, __LINE__); failures++; } \
} while (0)

static int post(const char *body, char *reply, size_t size) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_POST;
    cwist_sstring_assign(req->body, (char *)body);
    handler_flywire_sync(req, res);
    int status = (int)res->status_code;
    if (reply) snprintf(reply, size, "%s", res->body && res->body->data ? res->body->data : "");
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    return status;
}

static bool marked(void) {
    bool both = access(FLYWIRE_SYNC_REQUEST_PATH, F_OK) == 0 && access(FLYWIRE_RESCAN_PATH, F_OK) == 0;
    unlink(FLYWIRE_SYNC_REQUEST_PATH);
    unlink(FLYWIRE_RESCAN_PATH);
    return both;
}

int main(void) {
    dir_ensure("data");
    snprintf(g_flywire.token, sizeof(g_flywire.token), "cluster-token");
    g_flywire.n_nodes = 3;
    g_flywire.self_idx = 0;
    for (int i = 0; i < 3; i++) snprintf(g_flywire.nodes[i], sizeof(g_flywire.nodes[i]), "node-%d", i);
    long long now = (long long)time(NULL) * 1000;

    char sealed[512], other[512], reply[256];
    flywire_sync_msg_t msg = {.from = 1, .to = 0, .ts_ms = now}, back = {0};
    CHECK(flywire_sync_seal(&msg, sealed, sizeof(sealed)), "seal");
    CHECK(flywire_sync_open(sealed, &back) && back.from == 1 && back.to == 0 && back.ts_ms == now, "round trip");
    CHECK(flywire_sync_seal(&msg, other, sizeof(other)) && strcmp(sealed, other) != 0, "fresh nonce per request");

    CHECK(post("", NULL, 0) == 401 && post("zz", NULL, 0) == 401 && post("cluster-token", NULL, 0) == 401,
          "garbage is refused");
    snprintf(other, sizeof(other), "%s", sealed);
    other[30] = other[30] == '0' ? '1' : '0';
    CHECK(post(other, NULL, 0) == 401 && !marked(), "a modified request is refused");

    CHECK(post(sealed, reply, sizeof(reply)) == 200 && marked(), "a peer's request is recorded");
    CHECK(strstr(reply, "\"updater\":false") != NULL, "the reply says when no updater is running");
    CHECK(post(sealed, NULL, 0) == 401 && !marked(), "a replayed request is refused");

    msg.ts_ms = now + 1;
    msg.to = 2;
    flywire_sync_seal(&msg, sealed, sizeof(sealed));
    CHECK(post(sealed, NULL, 0) == 401 && !marked(), "a request for another node is refused");
    msg.to = 0;
    msg.from = 2;
    msg.ts_ms = now - 3600 * 1000LL;
    flywire_sync_seal(&msg, sealed, sizeof(sealed));
    CHECK(post(sealed, NULL, 0) == 401 && !marked(), "an old request is refused");

    msg.ts_ms = now;
    snprintf(g_flywire.token, sizeof(g_flywire.token), "wrong-token");
    flywire_sync_seal(&msg, sealed, sizeof(sealed));
    snprintf(g_flywire.token, sizeof(g_flywire.token), "cluster-token");
    CHECK(post(sealed, NULL, 0) == 401 && !marked(), "another token's request is refused");

    FILE *f = fopen("data/.autoupdate.status", "w");
    if (f) fclose(f);
    flywire_sync_seal(&msg, sealed, sizeof(sealed));
    CHECK(post(sealed, reply, sizeof(reply)) == 200 && marked() && strstr(reply, "\"updater\":true"),
          "each sender has its own replay counter");

    printf(failures ? "%d failures\n" : "flywire sync tests passed\n", failures);
    return failures ? 1 : 0;
}
