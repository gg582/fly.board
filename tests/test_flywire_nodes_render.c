#include "render/render.h"
#include <stdbool.h>
#include <cwist/core/sstring/sstring.h>
#include <stdio.h>
#include <string.h>
static int fails = 0;
static void expect(const char *page, const char *needle, bool want) {
    bool has = strstr(page, needle) != NULL;
    if (has != want) { printf("FAIL: %s '%s'\n", want ? "missing" : "unexpected", needle); fails++; }
}
int main(void) {
    const char *nodes_json =
      "[{\"node\":\"mininode-1\",\"role\":\"replica\",\"version\":\"6293557\",\"at\":1000,\"checkpoint\":90,"
      "\"latest_seq\":100,\"files_total\":250,\"files_missing\":0,\"missing_sample\":[],\"self\":true,\"age\":5,"
      "\"autoupdate\":{\"at\":990,\"ok\":1,\"last\":\"v1.2.5\",\"failed\":\"\",\"message\":\"\"}},"
      "{\"node\":\"80.47<b>x\",\"role\":\"primary\",\"version\":\"abc\",\"at\":1000,\"journal_max\":100,"
      "\"files_total\":250,\"files_missing\":12,\"missing_sample\":[245,246,247],\"fetch_error\":\"curl=0 http=404\","
      "\"fetch_error_id\":245,\"self\":false,\"age\":900,"
      "\"autoupdate\":{\"at\":900,\"ok\":0,\"last\":\"v1.2.3\",\"failed\":\"\",\"message\":\"release v1.2.4 is not a fast-forward; local history is preserved\"}},"
      "{\"node\":\"\",\"role\":\"replica\",\"self\":false,\"age\":-1,\"feed_error\":\"feed fetch failed: curl=7\"}]";
    cJSON *fw = cJSON_CreateObject();
    cJSON_AddStringToObject(fw, "mode", "replica");
    cJSON_AddStringToObject(fw, "primary_url", "https://oborona.zip");
    cJSON_AddStringToObject(fw, "local_seq", "90");
    cJSON_AddItemToObject(fw, "nodes", cJSON_Parse(nodes_json));
    cJSON *backup = cJSON_CreateObject();
    cwist_sstring *page = render_admin_dashboard(false, "", false, NULL, 0, backup, fw, cJSON_CreateArray(), 0);
    const char *p = page && page->data ? page->data : "";
    expect(p, "<h3 style='margin:1rem 0 .5rem'>Nodes</h3>", true);
    expect(p, "mininode-1", true);
    expect(p, "this node", true);
    expect(p, "seq 90, 10 rows behind", true);
    expect(p, "all 250 present", true);
    expect(p, "12 of 250 missing", true);
    expect(p, "ids 245 246 247 &hellip;", true);
    expect(p, "last fetch failed: file 245, curl=0 http=404", true);
    expect(p, "not a fast-forward", true);
    expect(p, "80.47&lt;b&gt;x", true);
    expect(p, "80.47<b>x", false);
    expect(p, "stale, 15m ago", true);
    expect(p, "feed fetch failed: curl=7", true);
    expect(p, "not scanned yet", true);
    /* mode off: no node table */
    cJSON *off = cJSON_CreateObject();
    cJSON_AddStringToObject(off, "mode", "");
    cwist_sstring *page2 = render_admin_dashboard(false, "", false, NULL, 0, cJSON_CreateObject(), off, cJSON_CreateArray(), 0);
    expect(page2->data, ">Nodes</h3>", false);
    printf(fails ? "node render tests FAILED (%d)\n" : "node render tests passed\n", fails);
    return fails ? 1 : 0;
}
