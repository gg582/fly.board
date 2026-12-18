#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "utils.h"
#include "utils/s3_client.h"
#include "db/db.h"
#include "config/config.h"
#include <cwist/core/mem/alloc.h>

#define FB_STRUTIL_ALLOC cwist_alloc
#define FB_STRUTIL_FREE cwist_free
#include "utils/strutil_pure.h"
#include <cwist/core/log.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <stb_image.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <magic.h>

/* Minimal HTML attribute/text escape for values inserted into rendered markup.
 * Caller must cwist_free() the returned string. */
static char *html_escape(const char *src) {
    if (!src) return NULL;
    size_t len = strlen(src);
    size_t extra = 0;
    for (size_t i = 0; i < len; i++) {
        switch (src[i]) {
            case '&': extra += 4; break;
            case '<': extra += 3; break;
            case '>': extra += 3; break;
            case '"': extra += 5; break;
            case '\'': extra += 5; break;
        }
    }
    char *out = (char *)cwist_alloc(len + extra + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        switch (src[i]) {
            case '&': memcpy(out + j, "&amp;", 5); j += 5; break;
            case '<': memcpy(out + j, "&lt;", 4); j += 4; break;
            case '>': memcpy(out + j, "&gt;", 4); j += 4; break;
            case '"': memcpy(out + j, "&quot;", 6); j += 6; break;
            case '\'': memcpy(out + j, "&#x27;", 6); j += 6; break;
            default: out[j++] = src[i]; break;
        }
    }
    out[j] = '\0';
    return out;
}

char *file_read(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long len = ftell(f);
    if (len < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)cwist_alloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t r = fread(buf, 1, (size_t)len, f);
    fclose(f);
    buf[r] = '\0';
    if (out_len) *out_len = r;
    return buf;
}

bool file_write(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t w = fwrite(data, 1, len, f);
    fclose(f);
    return w == len;
}

bool dir_ensure(const char *path) {
    if (!path || !path[0]) return false;
    /* Create intermediate directories too: on a fresh checkout
     * public/uploads itself may not exist, and a single-level mkdir of
     * public/uploads/.thumbs then fails, silently disabling thumbnail
     * generation and serving full-size originals instead. */
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return false;
    snprintf(tmp, sizeof(tmp), "%s", path);
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

const char *mime_type(const char *filename) {
    const char *dot = strrchr(filename, '.');
    if (!dot) return "application/octet-stream";
    if (strcasecmp(dot, ".html") == 0 || strcasecmp(dot, ".htm") == 0) return "text/html";
    if (strcasecmp(dot, ".css") == 0) return "text/css";
    if (strcasecmp(dot, ".js") == 0) return "application/javascript";
    if (strcasecmp(dot, ".json") == 0) return "application/json";
    if (strcasecmp(dot, ".png") == 0) return "image/png";
    if (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0) return "image/jpeg";
    if (strcasecmp(dot, ".gif") == 0) return "image/gif";
    if (strcasecmp(dot, ".svg") == 0) return "image/svg+xml";
    if (strcasecmp(dot, ".webp") == 0) return "image/webp";
    if (strcasecmp(dot, ".ico") == 0) return "image/x-icon";
    if (strcasecmp(dot, ".mp4") == 0) return "video/mp4";
    if (strcasecmp(dot, ".webm") == 0) return "video/webm";
    if (strcasecmp(dot, ".mp3") == 0) return "audio/mpeg";
    if (strcasecmp(dot, ".ogg") == 0) return "audio/ogg";
    if (strcasecmp(dot, ".wav") == 0) return "audio/wav";
    if (strcasecmp(dot, ".pdf") == 0) return "application/pdf";
    if (strcasecmp(dot, ".zip") == 0) return "application/zip";
    if (strcasecmp(dot, ".txt") == 0 || strcasecmp(dot, ".md") == 0) return "text/plain";
    return "application/octet-stream";
}

char *generate_slug(const char *title) {
    return fb_generate_slug(title);
}

/* ---- Multipart parser (via multipart-parser-c) ---- */
#include "multipart_parser.h"

typedef struct {
    form_field_t *head;
    form_field_t *tail;
    char hdr[256];
    char name[128];
    char filename[256];
    char ctype[128];
    char *text;
    size_t text_len;
    size_t text_cap;
    FILE *fp;
    char path[512];
    bool is_file;
    size_t file_size;
    bool write_error;
} mp_ctx_t;

static void mp_flush(mp_ctx_t *ctx) {
    if (!ctx->name[0]) goto reset;
    if (ctx->is_file && ctx->write_error) {
        if (ctx->path[0]) unlink(ctx->path);
        goto reset;
    }
    form_field_t *f = (form_field_t *)cwist_alloc(sizeof(form_field_t));
    memset(f, 0, sizeof(*f));
    f->name = (char *)cwist_alloc(strlen(ctx->name)+1); strcpy(f->name, ctx->name);
    if (ctx->is_file) {
        if (ctx->fp) { fclose(ctx->fp); ctx->fp = NULL; }
        f->filename = (char *)cwist_alloc(strlen(ctx->filename)+1); strcpy(f->filename, ctx->filename);
        if (ctx->ctype[0]) { f->content_type = (char *)cwist_alloc(strlen(ctx->ctype)+1); strcpy(f->content_type, ctx->ctype); }
        if (ctx->path[0]) {
            f->data = (char *)cwist_alloc(strlen(ctx->path)+1); strcpy(f->data, ctx->path);
            f->len = strlen(ctx->path);
            f->is_temp_file = true;
            f->persisted = false;
        }
        f->file_size = ctx->file_size;
    } else {
        f->data = ctx->text ? ctx->text : (char *)cwist_alloc(1);
        f->data[ctx->text_len] = '\0';
        f->len = ctx->text_len;
    }
    if (!ctx->head) ctx->head = ctx->tail = f; else { ctx->tail->next = f; ctx->tail = f; }
reset:
    ctx->name[0] = '\0';
    ctx->filename[0] = '\0';
    ctx->ctype[0] = '\0';
    ctx->text = NULL; ctx->text_len = 0; ctx->text_cap = 0;
    ctx->is_file = false; ctx->file_size = 0;
    ctx->write_error = false;
    if (ctx->fp) { fclose(ctx->fp); ctx->fp = NULL; }
    ctx->path[0] = '\0';
}

static int mp_hf(multipart_parser *p, const char *at, size_t len) {
    mp_ctx_t *ctx = (mp_ctx_t *)multipart_parser_get_data(p);
    if (len > sizeof(ctx->hdr)-1) len = sizeof(ctx->hdr)-1;
    memcpy(ctx->hdr, at, len); ctx->hdr[len] = '\0';
    return 0;
}

static int mp_hv(multipart_parser *p, const char *at, size_t len) {
    mp_ctx_t *ctx = (mp_ctx_t *)multipart_parser_get_data(p);
    if (strncasecmp(ctx->hdr, "Content-Disposition", 19) == 0) {
        const char *n = (const char *)memmem(at, len, "name=\"", 6);
        if (n) {
            n += 6;
            const char *ne = (const char *)memchr(n, '\"', len - (size_t)(n - at));
            if (ne && (size_t)(ne - n) < sizeof(ctx->name)) {
                memcpy(ctx->name, n, (size_t)(ne - n)); ctx->name[ne - n] = '\0';
            }
        }
        const char *fn = (const char *)memmem(at, len, "filename=\"", 10);
        if (fn) {
            fn += 10;
            const char *fne = (const char *)memchr(fn, '\"', len - (size_t)(fn - at));
            if (fne && (size_t)(fne - fn) > 0) {
                size_t raw_len = (size_t)(fne - fn);
                ctx->is_file = true;
                if (raw_len >= sizeof(ctx->filename) || memchr(fn, '\0', raw_len) != NULL) {
                    ctx->filename[0] = '\0';
                    ctx->write_error = true;
                } else {
                    memcpy(ctx->filename, fn, raw_len);
                    ctx->filename[raw_len] = '\0';
                    if (!is_safe_filename_segment(ctx->filename)) {
                        CWIST_LOG_WARN("Multipart upload rejected unsafe filename");
                        ctx->filename[0] = '\0';
                        ctx->write_error = true;
                    } else if (!dir_ensure("public/uploads")) {
                        ctx->filename[0] = '\0';
                        ctx->write_error = true;
                    } else {
                        int n = snprintf(ctx->path, sizeof(ctx->path), "public/uploads/%ld_%s",
                                         (long)time(NULL), ctx->filename);
                        if (n < 0 || (size_t)n >= sizeof(ctx->path) ||
                            !path_is_within_dir("public/uploads", ctx->path)) {
                            ctx->path[0] = '\0';
                            ctx->filename[0] = '\0';
                            ctx->write_error = true;
                        } else {
                            ctx->fp = fopen(ctx->path, "wb");
                            if (!ctx->fp) ctx->write_error = true;
                        }
                    }
                }
            }
        }
    } else if (strncasecmp(ctx->hdr, "Content-Type", 12) == 0) {
        if (len < sizeof(ctx->ctype)) { memcpy(ctx->ctype, at, len); ctx->ctype[len] = '\0'; }
    }
    return 0;
}

static int mp_begin(multipart_parser *p) {
    (void)p;
    return 0;
}

static int mp_data(multipart_parser *p, const char *at, size_t len) {
    mp_ctx_t *ctx = (mp_ctx_t *)multipart_parser_get_data(p);
    if (len == 0) return 0;
    if (ctx->is_file && ctx->fp) {
        if (ctx->write_error) return 0;
        size_t written = fwrite(at, 1, len, ctx->fp);
        if (written != len) {
            ctx->write_error = true;
            fclose(ctx->fp);
            ctx->fp = NULL;
        } else {
            ctx->file_size += len;
        }
    } else {
        if (!ctx->text) {
            ctx->text_cap = len + 1;
            ctx->text = (char *)cwist_alloc(ctx->text_cap);
        } else if (ctx->text_len + len + 1 > ctx->text_cap) {
            ctx->text_cap = ctx->text_len + len + 1;
            char *nd = (char *)cwist_alloc(ctx->text_cap);
            memcpy(nd, ctx->text, ctx->text_len);
            cwist_free(ctx->text);
            ctx->text = nd;
        }
        memcpy(ctx->text + ctx->text_len, at, len);
        ctx->text_len += len;
    }
    return 0;
}

static int mp_end(multipart_parser *p) {
    mp_ctx_t *ctx = (mp_ctx_t *)multipart_parser_get_data(p);
    mp_flush(ctx);
    return 0;
}

form_field_t *multipart_parse(const char *body, size_t body_len, const char *boundary) {
    if (!body || !boundary || body_len == 0) return NULL;
    char dashb[256];
    snprintf(dashb, sizeof(dashb), "--%s", boundary);
    multipart_parser_settings s = {0};
    s.on_header_field = mp_hf;
    s.on_header_value = mp_hv;
    s.on_part_data_begin = mp_begin;
    s.on_part_data = mp_data;
    s.on_part_data_end = mp_end;
    multipart_parser *parser = multipart_parser_init(dashb, &s);
    if (!parser) return NULL;
    mp_ctx_t ctx = {0};
    multipart_parser_set_data(parser, &ctx);
    multipart_parser_execute(parser, body, body_len);
    multipart_parser_free(parser);
    return ctx.head;
}

void multipart_free(form_field_t *fields) {
    while (fields) {
        form_field_t *n = fields->next;
        if (fields->is_temp_file && !fields->persisted && fields->data && fields->data[0] &&
            path_is_within_dir("public/uploads", fields->data)) {
            unlink(fields->data);
        }
        if (fields->name) cwist_free(fields->name);
        if (fields->filename) cwist_free(fields->filename);
        if (fields->content_type) cwist_free(fields->content_type);
        if (fields->data) cwist_free(fields->data);
        cwist_free(fields);
        fields = n;
    }
}

form_field_t *form_find(form_field_t *fields, const char *name) {
    for (form_field_t *f = fields; f; f = f->next)
        if (strcmp(f->name, name) == 0) return f;
    return NULL;
}

bool mime_type_from_data(const char *file_path, char *out, size_t out_len) {
    if (!file_path || !out || out_len == 0) return false;
    magic_t magic = magic_open(MAGIC_MIME_TYPE | MAGIC_SYMLINK);
    if (!magic) return false;

    static const char *magic_paths[] = {
        NULL,                           /* system default */
        "third_party/file/magic/magic.mgc",
        "/usr/share/misc/magic.mgc",
        "/usr/share/file/magic.mgc",
        "/usr/lib/file/magic.mgc",
        "/etc/magic",
    };

    bool loaded = false;
    for (size_t i = 0; i < sizeof(magic_paths) / sizeof(magic_paths[0]); ++i) {
        if (magic_load(magic, magic_paths[i]) == 0) {
            loaded = true;
            break;
        }
    }
    if (!loaded) {
        magic_close(magic);
        return false;
    }

    const char *mime = magic_file(magic, file_path);
    bool ok = false;
    if (mime && strcmp(mime, "application/octet-stream") != 0) {
        strncpy(out, mime, out_len - 1);
        out[out_len - 1] = '\0';
        ok = true;
    }
    magic_close(magic);
    return ok;
}
static bool safe_public_path_contained(const char *path) {
    if (!is_safe_public_path(path)) return false;
    static const char *const base_dirs[] = {
        "public/uploads",
        "public/profile",
        "public/img",
        "public/media",
        "data/tasfa",
    };
    for (size_t i = 0; i < sizeof(base_dirs) / sizeof(base_dirs[0]); i++) {
        size_t len = strlen(base_dirs[i]);
        if (strncmp(path, base_dirs[i], len) == 0 && path[len] == '/') {
            return path_is_within_dir(base_dirs[i], path);
        }
    }
    return false;
}

/* Retrieve width and height of image or video */
bool get_media_dimensions(const char *src, bool is_video, int *w, int *h) {
    if (!src || !w || !h) return false;
    if (!safe_public_path_contained(src)) return false;
    if (!is_video) {
        // Image: use stb_image info from file
        if (stbi_info(src, w, h, NULL)) return true;
    } else {
        // Video: invoke ffprobe directly via fork/execvp (never a shell)
        int pfd[2];
        if (pipe(pfd) != 0) return false;
        pid_t pid = fork();
        if (pid < 0) {
            close(pfd[0]);
            close(pfd[1]);
            return false;
        }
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
            char *argv[] = {
                "ffprobe",
                "-v", "error",
                "-select_streams", "v:0",
                "-show_entries", "stream=width,height",
                "-of", "csv=p=0",
                "--",
                (char *)src,
                NULL
            };
            execvp("ffprobe", argv);
            _exit(127);
        }
        close(pfd[1]);
        char buf[64] = {0};
        size_t total = 0;
        while (total + 1 < sizeof(buf)) {
            ssize_t r = read(pfd[0], buf + total, sizeof(buf) - 1 - total);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            total += (size_t)r;
        }
        close(pfd[0]);
        buf[total] = '\0';
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return false;
        int vw = 0, vh = 0;
        if (sscanf(buf, "%d,%d", &vw, &vh) == 2 && vw > 0 && vh > 0) {
            *w = vw;
            *h = vh;
            return true;
        }
    }
    return false;
}

bool upload_policy_match_entry(const char *mime, const char *entry) {
    size_t len = strlen(entry);
    while (len > 0 && (entry[len - 1] == '*' || entry[len - 1] == '/')) len--;
    if (len == 0) return false;
    if (strlen(mime) < len) return false;
    return strncasecmp(mime, entry, len) == 0;
}

bool upload_policy_check(const char *mime) {
    if (!mime || !mime[0]) return true;
    bool allowlist_mode = strcmp(upload_policy_mode(), UPLOAD_POLICY_MODE_ALLOW) == 0;
    const char *list = allowlist_mode ? g_upload_policy.allowlist : g_upload_policy.denylist;
    char buf[UPLOAD_POLICY_LIST_MAX];
    snprintf(buf, sizeof(buf), "%s", list);
    bool matched = false;
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ' || *tok == '\t') tok++;
        size_t n = strlen(tok);
        while (n > 0 && (tok[n - 1] == ' ' || tok[n - 1] == '\t')) tok[--n] = '\0';
        if (!n) continue;
        if (upload_policy_match_entry(mime, tok)) { matched = true; break; }
    }
    /* denylist: match blocks; allowlist: only a match passes. */
    return allowlist_mode ? matched : !matched;
}

bool process_file_upload(cwist_db *db, form_field_t *f, int uid, int post_id, int media_quality_score, upload_result_t *out) {
    memset(out, 0, sizeof(*out));

    if (!f || !f->filename || !f->data || f->data[0] == '\0') {
        snprintf(out->error, sizeof(out->error), "no file");
        return false;
    }
    if (!path_is_within_dir("public/uploads", f->data)) {
        snprintf(out->error, sizeof(out->error), "invalid upload path");
        return false;
    }
    if (uid <= 0) {
        unlink(f->data);
        f->is_temp_file = false;
        snprintf(out->error, sizeof(out->error), "login required");
        return false;
    }
    if (!upload_filename_allowed(f->filename)) {
        unlink(f->data);
        f->is_temp_file = false;
        CWIST_LOG_WARN("Upload rejected by filename policy: %s", f->filename);
        snprintf(out->error, sizeof(out->error), "file type or filename not allowed");
        return false;
    }

    char *original_filename = f->filename;
    char *unique_filename = db_file_unique_filename(db, post_id, original_filename);
    if (unique_filename) {
        f->filename = unique_filename;
    } else {
        original_filename = NULL;
    }

    strncpy(out->filename, f->filename, sizeof(out->filename) - 1);
    strncpy(out->file_path, f->data, sizeof(out->file_path) - 1);
    out->file_size = f->file_size;
    if (g_config.max_upload_size > 0 && (long long)out->file_size > g_config.max_upload_size) {
        if (out->file_path[0]) unlink(out->file_path);
        f->is_temp_file = false;
        if (original_filename && original_filename != f->filename) cwist_free(original_filename);
        snprintf(out->error, sizeof(out->error), "upload too large");
        return false;
    }

    char detected_mime[127] = {0};
    const char *ext_mime = mime_type(f->filename);
    if (!mime_type_from_data(f->data, detected_mime, sizeof(detected_mime))) {
        strncpy(detected_mime, ext_mime, sizeof(detected_mime) - 1);
    }
    strncpy(out->mime_type, detected_mime, sizeof(out->mime_type) - 1);

    if (upload_mime_is_dangerous(detected_mime) || upload_mime_is_dangerous(ext_mime) ||
        !upload_policy_check(detected_mime) || !upload_policy_check(ext_mime)) {
        if (out->file_path[0]) unlink(out->file_path);
        f->is_temp_file = false;
        if (original_filename && original_filename != f->filename) cwist_free(original_filename);
        CWIST_LOG_WARN("Upload rejected by policy: %s (%s)", detected_mime, f->filename);
        snprintf(out->error, sizeof(out->error), "file type not allowed: %s", detected_mime);
        return false;
    }

    int fid = 0;
    for (int attempt = 0; attempt < 10 && f->filename; attempt++) {
        fid = db_file_create_volume_get_id(db, post_id, uid, f->filename, out->mime_type, f->data, f->file_size);
        if (fid != -1) break;
        char *next = db_file_unique_filename(db, post_id, original_filename ? original_filename : f->filename);
        if (next) {
            cwist_free(f->filename);
            f->filename = next;
            strncpy(out->filename, f->filename, sizeof(out->filename) - 1);
        } else {
            break;
        }
    }
    if (original_filename && original_filename != f->filename) cwist_free(original_filename);
    if (fid > 0) {
        snprintf(out->url, sizeof(out->url), "/file/download/%d", fid);
        char thumb_path[512] = {0};
        char preview_path[512] = {0};
        int image_max_w = 0, image_max_h = 0, video_max_h = 0;
        int src_w = 0, src_h = 0;
        /* Determine source dimensions */
        if (strncmp(out->mime_type, "image/", 6) == 0) {
            get_media_dimensions(f->data, false, &src_w, &src_h);
        } else if (strncmp(out->mime_type, "video/", 6) == 0) {
            get_media_dimensions(f->data, true, &src_w, &src_h);
        }
        media_preview_dimensions_from_score(media_quality_score, src_w, src_h,
                                           &image_max_w, &image_max_h, &video_max_h);
        if (strncmp(out->mime_type, "image/", 6) == 0) {
            if (strcmp(out->mime_type, "image/gif") == 0) {
                snprintf(thumb_path, sizeof(thumb_path), "public/uploads/.thumbs/%d_gif_poster.webp", fid);
                if (!generate_image_thumb(f->data, thumb_path, image_max_w, image_max_h)) thumb_path[0] = '\0';
                snprintf(preview_path, sizeof(preview_path), "public/uploads/.previews/%d.webm", fid);
                if (!generate_webm_preview(f->data, preview_path, 720)) preview_path[0] = '\0';
            } else {
                snprintf(thumb_path, sizeof(thumb_path), "public/uploads/.thumbs/%d.webp", fid);
                if (!generate_image_thumb(f->data, thumb_path, image_max_w, image_max_h)) thumb_path[0] = '\0';
            }
        } else if (strncmp(out->mime_type, "video/", 6) == 0) {
            snprintf(thumb_path, sizeof(thumb_path), "public/uploads/.thumbs/%d.webp", fid);
            if (!generate_video_thumb(f->data, thumb_path, 1280, 720)) thumb_path[0] = '\0';
        } else if (strncmp(out->mime_type, "audio/", 6) == 0) {
            snprintf(preview_path, sizeof(preview_path), "public/uploads/.previews/%d.mp3", fid);
            if (!generate_audio_preview(f->data, preview_path, 192)) preview_path[0] = '\0';
        }
        if (thumb_path[0] || preview_path[0]) {
            db_file_set_preview_paths(db, fid, thumb_path, preview_path);
        }

        /* Optional S3 object storage.  Mirror mode keeps the local copy and
         * also stores the object; offload mode moves the bytes to the bucket,
         * marks the row "s3://<key>", and drops the local file.  A failed
         * PUT always falls back to plain local storage. */
        if (s3_config_enabled()) {
            char marker[800];
            if (s3_store_upload(f->data, out->mime_type, marker, sizeof(marker))) {
                if (s3_config_offload() && db_file_update_file_path(db, fid, marker)) {
                    snprintf(out->file_path, sizeof(out->file_path), "%.*s",
                             (int)sizeof(out->file_path) - 1, marker);
                    unlink(f->data);
                }
            } else {
                FLY_LOG_ERROR("S3 store failed for %s; keeping local copy", f->data);
            }
        }
    }

    char *esc_filename = html_escape(out->filename);
    const char *filename_for_html = esc_filename ? esc_filename : out->filename;
    if (strncmp(out->mime_type, "image/", 6) == 0) {
        char preview_url[64] = {0};
        bool is_gif = strcmp(out->mime_type, "image/gif") == 0;
        if (fid > 0) {
            snprintf(preview_url, sizeof(preview_url), "/file/preview/%d", fid);
        }
        if (is_gif) {
            snprintf(out->html, sizeof(out->html),
                "<div class=\"gif-video-container\"><video data-tasfa-src=\"%s\" data-tasfa-poster=\"%s?poster=1\" autoplay loop muted playsinline onclick=\"this.paused ? this.play() : this.pause();\" style=\"max-width:100%%;height:auto;display:block;cursor:pointer;\"></video><div style=\"margin-top:8px\"><a href=\"#\" data-tasfa-download-link=\"%s\">Download original GIF</a></div></div>",
                preview_url, preview_url, out->url);
        } else {
            snprintf(out->html, sizeof(out->html),
                "<img src=\"%s\" data-tasfa-src=\"%s\" data-tasfa-fixed-preview=\"1\" data-tasfa-original=\"%s\" alt=\"%s\" style=\"max-width:100%%;height:auto;display:block\">",
                preview_url, preview_url, out->url, filename_for_html);
        }
    } else if (strncmp(out->mime_type, "video/", 6) == 0) {
        snprintf(out->html, sizeof(out->html),
            "<div class=\"media-video-placeholder\"><div class=\"media-video-title\">%s</div><div class=\"media-video-frame\"><button type=\"button\" class=\"media-load-btn media-video-open\" data-tasfa-video-link=\"%s\">Click to Load</button></div></div>",
            filename_for_html, out->url);
    } else if (strncmp(out->mime_type, "audio/", 6) == 0) {
        snprintf(out->html, sizeof(out->html),
            "<audio controls src=\"%s\"></audio>",
            out->url);
    } else {
        snprintf(out->html, sizeof(out->html),
            "[%s](%s)",
            filename_for_html, out->url);
    }
    if (esc_filename) cwist_free(esc_filename);
    if (fid <= 0) {
        if (out->file_path[0] && path_is_within_dir("public/uploads", out->file_path)) {
            unlink(out->file_path);
            f->is_temp_file = false;
        }
        snprintf(out->error, sizeof(out->error), "db insert failed");
        return false;
    }
    f->persisted = true;
    out->file_id = fid;
    out->ok = true;
    return true;
}

size_t utf8_truncate_len(const char *str, size_t max_bytes) {
    return fb_utf8_truncate_len(str, max_bytes);
}

bool is_safe_public_path(const char *path) {
    return fb_is_safe_public_path(path);
}

bool is_safe_filename_segment(const char *name) {
    return fb_is_safe_filename_segment(name);
}

bool path_is_within_dir(const char *base_dir, const char *candidate_path) {
    if (!base_dir || !base_dir[0] || !candidate_path || !candidate_path[0]) return false;

    size_t clen = 0;
    for (const unsigned char *p = (const unsigned char *)candidate_path; *p; p++) {
        if (*p == '\\' || *p < 0x20 || *p == 0x7f) return false;
        if (*p == '.' && p[1] == '.') return false;
        if (++clen >= PATH_MAX) return false;
    }
    if (candidate_path[clen - 1] == '/') return false;

    char resolved_base[PATH_MAX];
    if (!realpath(base_dir, resolved_base)) return false;
    size_t base_len = strlen(resolved_base);
    while (base_len > 1 && resolved_base[base_len - 1] == '/') {
        resolved_base[--base_len] = '\0';
    }

    char resolved_target[PATH_MAX];
    if (realpath(candidate_path, resolved_target)) {
        if (base_len == 1 && resolved_base[0] == '/') {
            return resolved_target[0] == '/' && resolved_target[1] != '\0';
        }
        return strncmp(resolved_target, resolved_base, base_len) == 0 &&
               resolved_target[base_len] == '/' &&
               resolved_target[base_len + 1] != '\0';
    }

    if (errno != ENOENT) return false;

    /* Reject dangling symlinks (lstat succeeds even when realpath fails with ENOENT). */
    struct stat lst;
    if (lstat(candidate_path, &lst) == 0) return false;

    /* Walk up to the nearest existing ancestor directory, rejecting any
     * dangling symlink or invalid segment along the non-existent tail. */
    char probe[PATH_MAX];
    memcpy(probe, candidate_path, clen + 1);
    int tail_segments = 0;
    char resolved_parent[PATH_MAX];
    bool found_parent = false;

    for (;;) {
        char *slash = strrchr(probe, '/');
        const char *seg = slash ? slash + 1 : probe;
        if (!seg[0] || strcmp(seg, ".") == 0 || strcmp(seg, "..") == 0) return false;
        tail_segments++;

        if (!slash) {
            if (!realpath(".", resolved_parent)) return false;
            found_parent = true;
            break;
        }
        if (slash == probe) {
            /* Leading '/' with no deeper existing directory -> "/" */
            if (!realpath("/", resolved_parent)) return false;
            found_parent = true;
            break;
        }
        *slash = '\0';
        if (realpath(probe, resolved_parent)) {
            found_parent = true;
            break;
        }
        if (errno != ENOENT) return false;
        if (lstat(probe, &lst) == 0) return false; /* dangling symlink ancestor */
    }

    if (!found_parent || tail_segments <= 0) return false;
    size_t plen = strlen(resolved_parent);
    while (plen > 1 && resolved_parent[plen - 1] == '/') {
        resolved_parent[--plen] = '\0';
    }
    if (base_len == 1 && resolved_base[0] == '/') {
        return resolved_parent[0] == '/';
    }
    return strncmp(resolved_parent, resolved_base, base_len) == 0 &&
           (resolved_parent[base_len] == '\0' || resolved_parent[base_len] == '/');
}

bool upload_mime_is_dangerous(const char *mime) {
    if (!mime || !mime[0]) return false;
    static const char *const blocked_mimes[] = {
        "text/html",
        "application/html",
        "application/xhtml+xml",
        "image/svg+xml",
        "text/xml",
        "application/xml",
        "text/javascript",
        "application/javascript",
        "application/x-javascript",
        "text/ecmascript",
        "application/ecmascript",
        "application/x-httpd-php",
        "application/x-php",
        "text/x-php",
        "application/x-sh",
        "application/x-shellscript",
        "application/x-bash",
        "application/x-csh",
        "application/x-executable",
        "application/x-elf",
        "application/x-dosexec",
        "application/x-msdownload",
        "application/x-msdos-program",
        "application/x-bat",
        "application/x-msi",
        "application/java-archive",
        "application/x-shockwave-flash",
    };
    for (size_t i = 0; i < sizeof(blocked_mimes) / sizeof(blocked_mimes[0]); i++) {
        size_t blen = strlen(blocked_mimes[i]);
        if (strncasecmp(mime, blocked_mimes[i], blen) == 0 &&
            (mime[blen] == '\0' || mime[blen] == ';')) {
            return true;
        }
    }
    return false;
}

bool upload_filename_allowed(const char *filename) {
    if (!is_safe_filename_segment(filename)) return false;

    const char *dot = strrchr(filename, '.');
    /* Reject extensionless files, dotfiles, and trailing-dot names. */
    if (!dot || dot == filename || dot[1] == '\0') return false;

    /* Extension must be clean ASCII alphanumerics (reject trailing spaces, etc.). */
    for (const unsigned char *p = (const unsigned char *)(dot + 1); *p; p++) {
        if (!isalnum(*p)) return false;
    }

    static const char *const blocked_exts[] = {
        ".html", ".htm", ".xhtml", ".xht", ".shtml", ".shtm", ".mhtml", ".mht",
        ".svg", ".svgz",
        ".xml", ".xsl", ".xslt",
        ".js", ".mjs", ".cjs", ".jsx", ".ts", ".tsx",
        ".php", ".phtml", ".phar", ".php3", ".php4", ".php5", ".php7", ".php8",
        ".asp", ".aspx", ".jsp", ".jspx", ".cgi", ".pl", ".py", ".rb",
        ".sh", ".bash", ".zsh", ".csh", ".ksh",
        ".exe", ".dll", ".com", ".bat", ".cmd", ".msi", ".scr",
        ".vbs", ".vbe", ".wsf", ".wsh", ".hta", ".ps1",
        ".jar", ".war", ".swf", ".wasm",
        ".elf", ".so", ".dylib", ".bin", ".run",
        ".htaccess", ".htpasswd",
    };
    for (size_t i = 0; i < sizeof(blocked_exts) / sizeof(blocked_exts[0]); i++) {
        if (strcasecmp(dot, blocked_exts[i]) == 0) return false;
    }
    return true;
}

void sanitize_content_disposition_filename(const char *filename, char *out, size_t out_len) {
    if (!out || out_len == 0) return;
    if (!filename || !filename[0]) {
        snprintf(out, out_len, "download");
        return;
    }
    size_t j = 0;
    for (const unsigned char *p = (const unsigned char *)filename; *p && j + 1 < out_len; p++) {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7f || c == '\"' || c == '\\' || c == '/' || c == ';') continue;
        out[j++] = (char)c;
    }
    out[j] = '\0';
    if (j == 0) snprintf(out, out_len, "download");
}

char *sanitize_filename(const char *filename) {
    return fb_sanitize_filename(filename);
}

void get_file_timestamp_str(const char *file_path, char *out_ts, size_t max_len) {
    if (!file_path || strncmp(file_path, "public/uploads/", 15) != 0) {
        snprintf(out_ts, max_len, "%ld000", (long)time(NULL));
        return;
    }
    const char *p = file_path + 15;
    size_t i = 0;
    while (p[i] && p[i] != '_' && p[i] != '.' && i < max_len - 4) {
        if (!isdigit((unsigned char)p[i])) break;
        out_ts[i] = p[i];
        i++;
    }
    out_ts[i] = '\0';
    if (i >= 10) {
        strcat(out_ts, "000");
    } else {
        snprintf(out_ts, max_len, "%ld000", (long)time(NULL));
    }
}
