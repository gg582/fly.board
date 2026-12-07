#define AUTOUPDATE_TEST
#include "../src/tools/autoupdate.c"

static int failures;
#define CHECK(condition, name) do { \
    if (condition) printf("PASS: %s\n", name); \
    else { printf("FAIL: %s (line %d)\n", name, __LINE__); failures++; } \
} while (0)

int main(void) {
    char tag[TAG_SIZE];
    CHECK(autoupdate_parse_tag("{\"tag_name\":\"v1.2.3\",\"draft\":false}", tag, sizeof(tag)) &&
          !strcmp(tag, "v1.2.3"), "release JSON tag");
    CHECK(!autoupdate_parse_tag("{\"name\":\"v1.2.3\"}", tag, sizeof(tag)), "missing tag is rejected");
    CHECK(!autoupdate_parse_tag("{\"tag_name\":\"v1.2\\\"bad\"}", tag, sizeof(tag)), "escaped tag is rejected");
    CHECK(autoupdate_valid_tag("v4-patch-20261207-p1"), "LTS tag syntax");
    CHECK(!autoupdate_valid_tag("../main"), "path traversal tag is rejected");
    CHECK(!autoupdate_valid_tag("-bad"), "option-like tag is rejected");

    char dir[] = "/tmp/flyboard-autoupdate-test.XXXXXX";
    CHECK(mkdtemp(dir) != NULL, "temporary test directory");
    autoupdate_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    char state_path[PATH_MAX], src_path[PATH_MAX], dst_path[PATH_MAX];
    autoupdate_path(state_path, sizeof(state_path), dir, "state");
    autoupdate_path(src_path, sizeof(src_path), dir, "source");
    autoupdate_path(dst_path, sizeof(dst_path), dir, "backup");
    snprintf(cfg.state_path, sizeof(cfg.state_path), "%s", state_path);

    autoupdate_state saved = {.last = "v1.2", .failed = "v1.1"};
    autoupdate_state loaded;
    CHECK(autoupdate_state_save(&cfg, &saved) == 0, "durable state save");
    autoupdate_state_load(&cfg, &loaded);
    CHECK(!strcmp(saved.last, loaded.last) && !strcmp(saved.failed, loaded.failed), "state round trip");

    int fd = open(src_path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    CHECK(fd >= 0 && write(fd, "old-binary", 10) == 10 && close(fd) == 0, "binary fixture");
    CHECK(autoupdate_copy(src_path, dst_path) == 0, "atomic binary backup");
    char buf[16] = {0};
    fd = open(dst_path, O_RDONLY);
    CHECK(fd >= 0 && read(fd, buf, 10) == 10 && !memcmp(buf, "old-binary", 10), "backup contents");
    if (fd >= 0) close(fd);

    unlink(src_path);
    unlink(dst_path);
    unlink(state_path);
    rmdir(dir);
    return failures ? 1 : 0;
}
