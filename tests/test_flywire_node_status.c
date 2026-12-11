#include "engine/flywire_status.h"
#include "config/config.h"
#include "utils/utils.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static int fails = 0;
#define EXPECT(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); fails++; } } while (0)
static cJSON *find(cJSON *arr, const char *node) {
    cJSON *it; cJSON_ArrayForEach(it, arr) {
        cJSON *n = cJSON_GetObjectItem(it, "node");
        if (cJSON_IsString(n) && !strcmp(n->valuestring, node)) return it;
    }
    return NULL;
}
int main(void) {
    char host[256] = {0}; gethostname(host, sizeof(host) - 1);
    dir_ensure("data");
    FILE *f = fopen("data/.autoupdate.status", "w");
    fprintf(f, "at=%lld\nok=0\nmessage=release v1.2.4 is not a fast-forward\n", (long long)time(NULL)); fclose(f);
    f = fopen("data/.autoupdate.state", "w"); fprintf(f, "last=v1.2.3\nfailed=\n"); fclose(f);

    /* replica self report */
    snprintf(g_flywire.mode, sizeof(g_flywire.mode), "replica");
    flywire_status_note_feed(true, NULL, 120);
    flywire_status_note_fetch(245, false, 0, 404);
    flywire_status_tick();
    cJSON *view = flywire_status_nodes_view();
    cJSON *self = find(view, host);
    EXPECT(self, "self report present");
    EXPECT(self && cJSON_IsTrue(cJSON_GetObjectItem(self, "self")), "self flagged");
    EXPECT(self && !strcmp(cJSON_GetObjectItem(self, "role")->valuestring, "replica"), "role replica");
    EXPECT(self && cJSON_GetObjectItem(self, "latest_seq")->valuedouble == 120, "latest_seq");
    EXPECT(self && cJSON_GetObjectItem(self, "fetch_error_id")->valuedouble == 245, "fetch error id");
    cJSON *au = self ? cJSON_GetObjectItem(self, "autoupdate") : NULL;
    EXPECT(au && cJSON_GetObjectItem(au, "ok")->valuedouble == 0, "autoupdate ok=0");
    EXPECT(au && strstr(cJSON_GetObjectItem(au, "message")->valuestring, "fast-forward"), "autoupdate message");
    EXPECT(au && !strcmp(cJSON_GetObjectItem(au, "last")->valuestring, "v1.2.3"), "autoupdate last");
    char *hdr = flywire_status_header_value();
    EXPECT(hdr && !strchr(hdr, '\n') && strstr(hdr, host), "header value one line");
    free(hdr);
    cJSON_Delete(view);

    /* replica stores the primary's view; its own entry is replaced by the fresh one */
    cJSON *pv = cJSON_Parse("[{\"node\":\"primary-a\",\"role\":\"primary\",\"at\":1,\"files_missing\":3},"
                            "{\"node\":\"PLACEHOLDER\",\"role\":\"replica\",\"at\":1,\"files_missing\":99}]");
    cJSON_ReplaceItemInObject(cJSON_GetArrayItem(pv, 1), "node", cJSON_CreateString(host));
    flywire_status_store_view(pv);
    cJSON_Delete(pv);
    view = flywire_status_nodes_view();
    EXPECT(cJSON_GetArraySize(view) == 2, "replica view has 2 nodes");
    EXPECT(find(view, "primary-a"), "primary from feed view");
    self = find(view, host);
    EXPECT(self && cJSON_IsTrue(cJSON_GetObjectItem(self, "self")) &&
           cJSON_GetObjectItem(self, "files_missing")->valuedouble != 99, "own entry is the fresh one");
    cJSON_Delete(view);

    /* primary: peers dir (fresh + stale) */
    snprintf(g_flywire.mode, sizeof(g_flywire.mode), "primary");
    dir_ensure("data/flywire/peers");
    f = fopen("data/flywire/peers/r1.json", "w");
    fprintf(f, "{\"node\":\"r1\",\"role\":\"replica\",\"at\":5,\"seen_at\":%lld}", (long long)time(NULL) - 30); fclose(f);
    f = fopen("data/flywire/peers/old.json", "w");
    fprintf(f, "{\"node\":\"old\",\"role\":\"replica\",\"at\":5,\"seen_at\":%lld}", (long long)time(NULL) - 8 * 86400); fclose(f);
    cJSON *feed = flywire_status_nodes_for_feed();
    EXPECT(find(feed, "r1") && !find(feed, "old"), "feed has fresh peer only");
    EXPECT(cJSON_GetArraySize(feed) == 2, "feed: self + r1");
    cJSON_Delete(feed);
    view = flywire_status_nodes_view();
    cJSON *r1 = find(view, "r1");
    EXPECT(r1 && cJSON_GetObjectItem(r1, "age")->valuedouble >= 29, "peer age from seen_at");
    cJSON_Delete(view);
    printf(fails ? "node status tests FAILED (%d)\n" : "node status tests passed\n", fails);
    return fails ? 1 : 0;
}
