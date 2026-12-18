#include "handlers/tasfa/tasfa_internal.h"
#include "config/config.h"
#include "db/db.h"
#include "db/db_internal.h"
#include "engine/flywire.h"
#include "render/render.h"
#include "utils/media_preview.h"
#include "utils/utils.h"
#include <cwist/core/mem/alloc.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, name) do { \
    if (cond) { \
        printf("PASS: %s\n", name); \
    } else { \
        printf("FAIL: %s (line %d)\n", name, __LINE__); \
        failures++; \
    } \
} while (0)

static bool file_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static int count_regular_files(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir_path, e->d_name);
        struct stat st;
        if (lstat(full, &st) == 0 && S_ISREG(st.st_mode)) count++;
    }
    closedir(d);
    return count;
}

static form_field_t *parse_single_upload(const char *field_name, const char *filename,
                                         const char *ctype, const char *content) {
    char body[4096];
    int n = snprintf(body, sizeof(body),
        "------FlySecBoundary\r\n"
        "Content-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
        "Content-Type: %s\r\n"
        "\r\n"
        "%s\r\n"
        "------FlySecBoundary--\r\n",
        field_name, filename, ctype, content);
    if (n <= 0 || (size_t)n >= sizeof(body)) return NULL;
    return multipart_parse(body, (size_t)n, "----FlySecBoundary");
}

int main(void) {
    char workdir[] = "/tmp/flyboard_sec_test_XXXXXX";
    if (!mkdtemp(workdir)) {
        perror("mkdtemp");
        return 1;
    }
    if (chdir(workdir) != 0) {
        perror("chdir");
        return 1;
    }
    CHECK(dir_ensure("public/uploads"), "create temp public/uploads");
    CHECK(dir_ensure("public/profile"), "create temp public/profile");
    CHECK(dir_ensure("data/tasfa/uploads"), "create temp tasfa dir");

    /* Load default upload policy in this isolated workspace */
    upload_policy_load("upload.settings");

    /* 1. Single-segment filename & path traversal validation */
    CHECK(is_safe_filename_segment("photo.png"), "safe simple filename accepted");
    CHECK(is_safe_filename_segment("한글_파일-1.png"), "safe UTF-8 filename accepted");
    CHECK(!is_safe_filename_segment("../../tmp/probe.md"), "reject ../../tmp/probe.md");
    CHECK(!is_safe_filename_segment("../probe.md"), "reject ../probe.md");
    CHECK(!is_safe_filename_segment(".."), "reject bare ..");
    CHECK(!is_safe_filename_segment("."), "reject bare .");
    CHECK(!is_safe_filename_segment(".htaccess"), "reject leading dotfile");
    CHECK(!is_safe_filename_segment("sub/file.png"), "reject forward slash");
    CHECK(!is_safe_filename_segment("sub\\file.png"), "reject backslash");
    CHECK(!is_safe_filename_segment("foo..bar.png"), "reject embedded ..");
    CHECK(!is_safe_filename_segment("probe59\r\nX-Inj: 1.png"), "reject CRLF control chars");
    CHECK(!is_safe_filename_segment("probe59\x01.png"), "reject low control char");
    CHECK(!is_safe_filename_segment("probe59\x7f.png"), "reject DEL control char");

    /* TASFA segment & decode helpers */
    CHECK(is_safe_segment("27ed7af5684aab906d025f4dd33abc11"), "safe TASFA upload_id accepted");
    CHECK(!is_safe_segment(".."), "TASFA is_safe_segment rejects ..");
    CHECK(!is_safe_segment("."), "TASFA is_safe_segment rejects .");
    CHECK(!is_safe_segment("a..b"), "TASFA is_safe_segment rejects embedded ..");
    CHECK(!is_safe_segment("../tmp"), "TASFA is_safe_segment rejects slash/traversal");
    CHECK(!is_safe_filename_simple("probe59\r\nX-Inj: 1"), "TASFA is_safe_filename_simple rejects CRLF");
    CHECK(!is_safe_filename_simple("../../tmp/probe.md"), "TASFA is_safe_filename_simple rejects traversal");
    CHECK(!is_safe_upload_asset_name(".thumbs/../../tmp/probe.md"), "TASFA asset rejects .thumbs traversal");
    CHECK(is_safe_upload_asset_name(".thumbs/123.webp"), "TASFA asset accepts .thumbs/123.webp");
    char *bad_nul = decode_segment("foo%00.png");
    CHECK(bad_nul == NULL, "decode_segment rejects %00 embedded NUL");
    char *bad_pct = decode_segment("foo%2");
    CHECK(bad_pct == NULL, "decode_segment rejects truncated percent escape");

    /* 2. realpath() base-directory containment including symlink & dangling symlink */
    CHECK(path_is_within_dir("public/uploads", "public/uploads/new_file.png"),
          "path_is_within_dir allows non-existent child inside base");
    CHECK(!path_is_within_dir("public/uploads", "public/uploads/../../tmp/probe.md"),
          "path_is_within_dir rejects ../../tmp/probe.md");
    CHECK(!path_is_within_dir("public/uploads", "/tmp/probe.md"),
          "path_is_within_dir rejects absolute /tmp/probe.md");
    CHECK(!path_is_within_dir("public/uploads", "public/uploads/.."),
          "path_is_within_dir rejects parent ..");
    CHECK(!path_is_within_dir("public/uploads", "public/uploads"),
          "path_is_within_dir rejects base dir itself");
    CHECK(!path_is_within_dir("public/uploads", "public/uploads\\evil.png"),
          "path_is_within_dir rejects backslash");
    CHECK(!path_is_within_dir("public/uploads", "public/uploads/a\nb.png"),
          "path_is_within_dir rejects control char newline");

    const char *outside_target = "/tmp/flyboard_sec_dangling_probe.md";
    unlink(outside_target);
    CHECK(symlink("/tmp", "public/uploads/sym_tmp") == 0, "create symlink to /tmp");
    CHECK(!path_is_within_dir("public/uploads", "public/uploads/sym_tmp/probe.md"),
          "path_is_within_dir rejects symlink escaping base");
    CHECK(symlink(outside_target, "public/uploads/sym_dangling.png") == 0, "create dangling symlink to /tmp");
    CHECK(!path_is_within_dir("public/uploads", "public/uploads/sym_dangling.png"),
          "path_is_within_dir rejects dangling symlink escaping base");
    unlink("public/uploads/sym_tmp");
    unlink("public/uploads/sym_dangling.png");

    /* 3. Upload extension & MIME policy */
    CHECK(upload_filename_allowed("photo.jpg"), "allow .jpg");
    CHECK(upload_filename_allowed("doc.pdf"), "allow .pdf");
    CHECK(upload_filename_allowed("archive.tar.gz"), "allow .tar.gz");
    CHECK(upload_filename_allowed("notes.txt"), "allow .txt");
    CHECK(!upload_filename_allowed("probe59-upload.html"), "block .html");
    CHECK(!upload_filename_allowed("probe59-upload.HTM"), "block .HTM");
    CHECK(!upload_filename_allowed("vector.svg"), "block .svg");
    CHECK(!upload_filename_allowed("vector.svgz"), "block .svgz");
    CHECK(!upload_filename_allowed("feed.xml"), "block .xml");
    CHECK(!upload_filename_allowed("payload.xhtml"), "block .xhtml");
    CHECK(!upload_filename_allowed("script.js"), "block .js");
    CHECK(!upload_filename_allowed("shell.php"), "block .php");
    CHECK(!upload_filename_allowed("probe59"), "block extensionless filename");
    CHECK(!upload_filename_allowed("probe59."), "block trailing dot filename");
    CHECK(!upload_filename_allowed("../../tmp/probe.md"), "block traversal in upload_filename_allowed");
    CHECK(!upload_filename_allowed("probe59\r\nX-Inj-Test: yes.txt"), "block CRLF in upload_filename_allowed");

    CHECK(upload_mime_is_dangerous("text/html"), "dangerous MIME: text/html");
    CHECK(upload_mime_is_dangerous("text/html; charset=utf-8"), "dangerous MIME: text/html with params");
    CHECK(upload_mime_is_dangerous("image/svg+xml"), "dangerous MIME: image/svg+xml");
    CHECK(upload_mime_is_dangerous("application/xhtml+xml"), "dangerous MIME: application/xhtml+xml");
    CHECK(upload_mime_is_dangerous("application/javascript"), "dangerous MIME: application/javascript");
    CHECK(!upload_mime_is_dangerous("image/png"), "safe MIME: image/png");

    /* Content-Disposition header injection sanitization */
    char cd_buf[128];
    sanitize_content_disposition_filename("probe59\r\nX-Inj-Test: yes\r\nX-End: 1", cd_buf, sizeof(cd_buf));
    CHECK(strchr(cd_buf, '\r') == NULL && strchr(cd_buf, '\n') == NULL && strchr(cd_buf, ';') == NULL,
          "Content-Disposition filename strips CR/LF/semicolon");

    /* 4. End-to-end multipart_parse + process_file_upload regression checks */
    const char *tmp_probe_md = "/tmp/flyboard_probe59_regression.md";
    unlink(tmp_probe_md);

    cwist_db db = {0};
    CHECK(sqlite3_open("test.db", &db.conn) == SQLITE_OK, "open temp sqlite DB");
    CHECK(db_init(&db), "init schema");
    CHECK(db_user_create(&db, "tester", "tester@example.com", "hash"), "create tester user");
    cJSON *u = db_user_get_by_username(&db, "tester");
    int uid = u ? cJSON_GetObjectItem(u, "id")->valueint : 0;
    if (u) cJSON_Delete(u);
    CHECK(uid > 0, "tester uid > 0");

    /* 4a. Traversal filename ../../tmp/... must be rejected and NEVER touch /tmp */
    form_field_t *f_trav = parse_single_upload("file", "../../tmp/flyboard_probe59_regression.md",
                                               "text/plain", "---\nauthor: probe59\n---\n\n# permcheck\n");
    CHECK(form_find(f_trav, "file") == NULL, "multipart_parse drops ../../tmp/probe.md file part");
    CHECK(!file_exists(tmp_probe_md), "no /tmp/*.md created by traversal filename");
    CHECK(count_regular_files("public/uploads") == 0, "no file left in public/uploads after traversal");
    multipart_free(f_trav);

    /* 4b. CRLF / control-char filenames must never create a file on disk */
    form_field_t *f_crlf = parse_single_upload("file", "probe59\r\nX-Inj-Test: yes\r\nX-End: 1",
                                               "application/octet-stream", "A");
    form_field_t *crlf_field = form_find(f_crlf, "file");
    CHECK(!crlf_field || !crlf_field->filename, "multipart_parse never accepts CRLF filename as file");
    CHECK(count_regular_files("public/uploads") == 0, "no file left in public/uploads after CRLF");
    multipart_free(f_crlf);

    form_field_t *f_ctrl = parse_single_upload("file", "probe59\x07.txt", "text/plain", "A");
    CHECK(form_find(f_ctrl, "file") == NULL, "multipart_parse drops control-char filename");
    CHECK(count_regular_files("public/uploads") == 0, "no file left in public/uploads after control-char filename");
    multipart_free(f_ctrl);

    /* 4c. HTML upload rejected and cleaned up */
    form_field_t *f_html = parse_single_upload("file", "probe59-upload.html", "text/html",
                                               "<!doctype html><html><body><script>document.title=\"P59XSS\"</script></body></html>");
    upload_result_t res_html = {0};
    CHECK(!process_file_upload(&db, form_find(f_html, "file"), uid, 0, 50, &res_html),
          "process_file_upload rejects .html upload");
    multipart_free(f_html);
    CHECK(count_regular_files("public/uploads") == 0, "rejected .html upload removed from disk");

    /* 4d. SVG upload rejected and cleaned up */
    form_field_t *f_svg = parse_single_upload("file", "xss.svg", "image/svg+xml",
                                              "<svg xmlns=\"http://www.w3.org/2000/svg\" onload=\"alert(1)\"/>");
    upload_result_t res_svg = {0};
    CHECK(!process_file_upload(&db, form_find(f_svg, "file"), uid, 0, 50, &res_svg),
          "process_file_upload rejects .svg upload");
    multipart_free(f_svg);
    CHECK(count_regular_files("public/uploads") == 0, "rejected .svg upload removed from disk");

    /* 4e. Extensionless upload rejected and cleaned up */
    form_field_t *f_noext = parse_single_upload("file", "probe59", "application/octet-stream", "A");
    upload_result_t res_noext = {0};
    CHECK(!process_file_upload(&db, form_find(f_noext, "file"), uid, 0, 50, &res_noext),
          "process_file_upload rejects extensionless upload");
    multipart_free(f_noext);
    CHECK(count_regular_files("public/uploads") == 0, "rejected extensionless upload removed from disk");

    /* 4f. Unconsumed multipart file part cleaned up by multipart_free (e.g. /post/new stray file) */
    form_field_t *f_stray = parse_single_upload("unused", "stray.txt", "text/plain", "hello");
    CHECK(form_find(f_stray, "unused") != NULL, "stray valid file parsed");
    multipart_free(f_stray);
    CHECK(count_regular_files("public/uploads") == 0, "multipart_free unlinks unpersisted temp upload");

    /* 4g. Valid safe text file upload succeeds and persists */
    form_field_t *f_ok = parse_single_upload("file", "readme.txt", "text/plain", "hello safe upload\n");
    upload_result_t res_ok = {0};
    CHECK(process_file_upload(&db, form_find(f_ok, "file"), uid, 0, 50, &res_ok) && res_ok.ok && res_ok.file_id > 0,
          "process_file_upload allows safe .txt upload");
    multipart_free(f_ok);
    CHECK(count_regular_files("public/uploads") == 1, "persisted .txt upload remains on disk");

    /* 5. FlyWire profile path validation */
    char prof_path[PATH_MAX];
    CHECK(!flywire_profile_local_path("/assets/profile/../../tmp/probe.md", prof_path, sizeof(prof_path)),
          "flywire_profile_local_path rejects traversal");
    CHECK(!flywire_profile_local_path("/assets/profile/a\r\nb.png", prof_path, sizeof(prof_path)),
          "flywire_profile_local_path rejects CRLF");
    CHECK(!flywire_profile_local_path("/assets/profile/foo..bar.png", prof_path, sizeof(prof_path)),
          "flywire_profile_local_path rejects embedded ..");

    /* 6. Markdown/comment Stored XSS regression (probe59 exact payload) */
    const char *xss_payload =
        "<span autofocus tabindex=\"0\" onfocus=\"eval(atob('YWxlcnQoMSk='))\" "
        "style=\"animation:fadeIn 1s\" onanimationstart=\"eval(atob('YWxlcnQoMSk='))\">x</span>";
    cwist_sstring *rendered_xss = render_markdown_to_html(xss_payload);
    CHECK(rendered_xss && rendered_xss->data &&
          strstr(rendered_xss->data, "<span ") == NULL &&
          strstr(rendered_xss->data, "&lt;span ") != NULL,
          "probe59 span onfocus/onanimationstart XSS stays HTML-escaped");
    if (rendered_xss) cwist_sstring_destroy(rendered_xss);

    cwist_sstring *rendered_mixed = render_markdown_to_html("<span style=\"color:red\" onclick=\"alert(1)\">hi</span>");
    CHECK(rendered_mixed && rendered_mixed->data && strstr(rendered_mixed->data, "<span ") == NULL,
          "span mixing safe style with onclick stays HTML-escaped");
    if (rendered_mixed) cwist_sstring_destroy(rendered_mixed);

    cwist_sstring *rendered_urlcss = render_markdown_to_html("<span style=\"background:url(javascript:alert(1))\">hi</span>");
    CHECK(rendered_urlcss && rendered_urlcss->data && strstr(rendered_urlcss->data, "<span ") == NULL,
          "span with css url(javascript:) stays HTML-escaped");
    if (rendered_urlcss) cwist_sstring_destroy(rendered_urlcss);

    cwist_sstring *rendered_safe_span = render_markdown_to_html("<span style=\"color: #e11d48; font-weight: bold\">ok</span>");
    CHECK(rendered_safe_span && rendered_safe_span->data &&
          strstr(rendered_safe_span->data, "<span style=\"color: #e11d48; font-weight: bold\">ok</span>") != NULL,
          "legitimate styled span still renders");
    if (rendered_safe_span) cwist_sstring_destroy(rendered_safe_span);

    cwist_sstring *rendered_safe_font = render_markdown_to_html("<font color=\"#2563eb\">blue</font>");
    CHECK(rendered_safe_font && rendered_safe_font->data &&
          strstr(rendered_safe_font->data, "<font color=\"#2563eb\">blue</font>") != NULL,
          "legitimate font color still renders");
    if (rendered_safe_font) cwist_sstring_destroy(rendered_safe_font);

    /* 7. Media helper traversal & no-shell command injection defense */
    int mw = 0, mh = 0;
    const char *cmd_marker = "/tmp/flyboard_sec_cmd_inj";
    unlink(cmd_marker);
    CHECK(!get_media_dimensions("../../tmp/probe.mp4", true, &mw, &mh),
          "get_media_dimensions rejects traversal path");
    CHECK(!get_media_dimensions("public/uploads/x';touch /tmp/flyboard_sec_cmd_inj;'.mp4", true, &mw, &mh),
          "get_media_dimensions rejects shell metacharacters");
    CHECK(!file_exists(cmd_marker), "no shell command executed by get_media_dimensions");
    CHECK(!generate_image_thumb("public/uploads/nonexistent.png", "../../tmp/flyboard_probe_thumb.webp", 128, 128),
          "generate_image_thumb rejects traversal dst");
    CHECK(!file_exists("/tmp/flyboard_probe_thumb.webp"), "no /tmp file created by generate_image_thumb");

    sqlite3_close(db.conn);
    printf("%s (%d failures)\n", failures == 0 ? "ALL PASS" : "SOME FAILED", failures);
    return failures == 0 ? 0 : 1;
}
