#define _POSIX_C_SOURCE 200809L
#include "handlers_internal.h"
#include "tasfa/tasfa_internal.h"
#include "../utils/media_preview.h"
#include "../utils/s3_client.h"
#include "../db/db_internal.h"
#include "../engine/flywire.h"
#include <ctype.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <time.h>
#include <zstd.h>
#include <brotli/encode.h>
#include <zlib.h>
#define CWIST_INTERCEPT_MALLOC
#include <cwist/core/mem/intercept.h>

/* Production-grade cache control:
   - Static user content (images/uploads/profile): public caches allowed, 1-day freshness,
     must revalidate after that. ETag is always provided for validation.
   - Generic downloads: same policy. */ 
#define IMAGE_CACHE_CONTROL "public, max-age=31536000, immutable"
#define FILE_CACHE_CONTROL  "public, max-age=31536000, immutable"

static void send_upload_not_found(cwist_http_response *res) {
    res->status_code = CWIST_HTTP_NOT_FOUND;
    cwist_sstring_assign(res->status_text, "Not Found");
    cwist_sstring_assign(res->body, "Not found");
}

static void http_date(time_t t, char *out, size_t out_len) {
    struct tm tm_buf;
    if (!gmtime_r(&t, &tm_buf)) {
        out[0] = '\0';
        return;
    }
    strftime(out, out_len, "%a, %d %b %Y %H:%M:%S GMT", &tm_buf);
}

static void file_etag(const struct stat *st, char *out, size_t out_len) {
    snprintf(out, out_len, "\"%llx-%llx\"",
             (unsigned long long)st->st_size,
             (unsigned long long)st->st_mtime);
}

static bool request_cache_fresh(cwist_http_request *req, const char *etag, const char *last_modified) {
    const char *if_none = cwist_http_header_get(req->headers, "If-None-Match");
    if (if_none && etag && strstr(if_none, etag)) return true;

    const char *if_mod = cwist_http_header_get(req->headers, "If-Modified-Since");
    if (if_mod && last_modified && strcmp(if_mod, last_modified) == 0) return true;

    return false;
}

/* Compression support for text-based static assets. */
#define COMPRESS_CACHE_DIR "data/.compress"

static bool is_compressible_mime(const char *mime) {
    if (!mime) return false;
    return strncmp(mime, "text/", 5) == 0 ||
           strncmp(mime, "application/javascript", 22) == 0 ||
           strncmp(mime, "application/json", 16) == 0 ||
           strncmp(mime, "image/svg+xml", 13) == 0 ||
           strncmp(mime, "application/xml", 15) == 0 ||
           strncmp(mime, "text/xml", 8) == 0;
}



static char *compress_buffer_zstd(const char *data, size_t len, size_t *out_len) {
    size_t bound = ZSTD_compressBound(len);
    char *out = (char *)malloc(bound);
    if (!out) return NULL;
    size_t rc = ZSTD_compress(out, bound, data, len, 3);
    if (ZSTD_isError(rc)) { free(out); return NULL; }
    *out_len = rc;
    return out;
}

static char *compress_buffer_brotli(const char *data, size_t len, size_t *out_len) {
    size_t encoded_size = len + (len >> 2) + 1024;
    if (encoded_size < len) encoded_size = len + 1024;
    uint8_t *out = (uint8_t *)malloc(encoded_size);
    if (!out) return NULL;
    if (!BrotliEncoderCompress(BROTLI_DEFAULT_QUALITY, BROTLI_DEFAULT_WINDOW, BROTLI_DEFAULT_MODE,
                               len, (const uint8_t *)data, &encoded_size, out)) {
        free(out);
        return NULL;
    }
    *out_len = encoded_size;
    return (char *)out;
}

static char *compress_buffer_gzip(const char *data, size_t len, size_t *out_len) {
    z_stream strm = {0};
    strm.zalloc = Z_NULL;
    strm.zfree = Z_NULL;
    strm.opaque = Z_NULL;
    if (deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return NULL;

    size_t bound = deflateBound(&strm, len);
    char *out = (char *)malloc(bound);
    if (!out) { deflateEnd(&strm); return NULL; }

    strm.next_in = (Bytef *)data;
    strm.avail_in = len;
    strm.next_out = (Bytef *)out;
    strm.avail_out = bound;

    int rc = deflate(&strm, Z_FINISH);
    if (rc != Z_STREAM_END) { free(out); deflateEnd(&strm); return NULL; }
    *out_len = strm.total_out;
    deflateEnd(&strm);
    return out;
}

static bool ensure_compress_cache_dir(void) {
    struct stat st;
    if (stat(COMPRESS_CACHE_DIR, &st) == 0 && S_ISDIR(st.st_mode)) return true;
    return mkdir(COMPRESS_CACHE_DIR, 0755) == 0;
}

static bool compress_cache_path(const char *src_path, const char *encoding, char *out, size_t out_len) {
    size_t prefix_len = strlen(COMPRESS_CACHE_DIR);
    size_t enc_len = strlen(encoding);
    if (out_len < prefix_len + enc_len + 3) return false;
    size_t safe_cap = out_len - prefix_len - enc_len - 3;
    char *safe = (char *)malloc(out_len);
    if (!safe) return false;
    size_t j = 0;
    for (size_t i = 0; src_path[i] && j < safe_cap; i++) {
        safe[j++] = (src_path[i] == '/') ? '_' : src_path[i];
    }
    safe[j] = '\0';
    int rc = snprintf(out, out_len, "%s/%s.%s", COMPRESS_CACHE_DIR, safe, encoding);
    free(safe);
    return (size_t)rc < out_len;
}

static bool write_compressed_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t n = fwrite(data, 1, len, f);
    fclose(f);
    return n == len;
}

static bool read_file_to_buf(const char *path, char **out_data, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) { fclose(f); return false; }
    char *buf = (char *)malloc((size_t)st.st_size);
    if (!buf) { fclose(f); return false; }
    size_t n = fread(buf, 1, (size_t)st.st_size, f);
    fclose(f);
    if (n != (size_t)st.st_size) { free(buf); return false; }
    *out_data = buf;
    *out_len = n;
    return true;
}

static bool ensure_compressed_cache(const char *src_path, const char *encoding, char *out_path, size_t out_path_len) {
    if (!ensure_compress_cache_dir()) return false;
    if (!compress_cache_path(src_path, encoding, out_path, out_path_len)) return false;

    struct stat st_src, st_cache;
    if (stat(src_path, &st_src) != 0 || !S_ISREG(st_src.st_mode)) return false;
    /* A cache entry carries the exact mtime of the source it was made from.
     * "Not older than the source" is not enough: git writes the entries that
     * are tracked in the repository at checkout time, so an old one looked
     * newer than its source and was served forever. */
    if (stat(out_path, &st_cache) == 0 && S_ISREG(st_cache.st_mode) &&
        st_cache.st_mtim.tv_sec == st_src.st_mtim.tv_sec &&
        st_cache.st_mtim.tv_nsec == st_src.st_mtim.tv_nsec) {
        return true;
    }

    char *data = NULL;
    size_t len = 0;
    if (!read_file_to_buf(src_path, &data, &len)) return false;

    char *compressed = NULL;
    size_t compressed_len = 0;
    if (strcmp(encoding, "zstd") == 0) {
        compressed = compress_buffer_zstd(data, len, &compressed_len);
    } else if (strcmp(encoding, "br") == 0) {
        compressed = compress_buffer_brotli(data, len, &compressed_len);
    } else if (strcmp(encoding, "gzip") == 0) {
        compressed = compress_buffer_gzip(data, len, &compressed_len);
    }
    free(data);
    if (!compressed) return false;

    bool ok = write_compressed_file(out_path, compressed, compressed_len);
    free(compressed);
    if (!ok) return false;

    struct timespec times[2];
    times[0] = st_src.st_atim;
    times[1] = st_src.st_mtim;
    utimensat(AT_FDCWD, out_path, times, 0);

    return true;
}

/* Set by file_lock_for*() when the file belongs to a locked post the viewer
 * was let into; the next file response on this thread then refuses shared
 * and browser caching. Consumed by send_cached_file_response. */
static __thread bool t_file_private = false;

static file_lock_t lock_for_post(cwist_http_request *req, int post_id) {
    t_file_private = false;
    if (!req || post_id <= 0) return FILE_LOCK_OPEN;
    /* A FlyWire peer replicating the file: it holds the cluster token and
     * the whole database already, and enforces the lock itself when it
     * serves visitors. Gating it here left every replica without the
     * attachments of locked posts, so unlocked readers routed there got
     * no video or subtitles. */
    if (flywire_request_authorized(req)) return FILE_LOCK_OPEN;
    /* Only the emptiness of the hash matters here. */
    char hash[8];
    int ver = 0;
    if (!db_post_access_get(req->db, post_id, hash, sizeof(hash), &ver) || !hash[0]) return FILE_LOCK_OPEN;
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    cJSON *post = db_post_get_by_id(req->db, post_id);
    bool ok = post && post_lock_viewer_ok(req, post, uid, role);
    if (post) cJSON_Delete(post);
    if (!ok) return FILE_LOCK_DENIED;
    t_file_private = true;
    return FILE_LOCK_GRANTED;
}

file_lock_t file_lock_for(cwist_http_request *req, cJSON *file) {
    return lock_for_post(req, json_int(file, "post_id", 0));
}

file_lock_t file_lock_for_path(cwist_http_request *req, const char *path) {
    t_file_private = false;
    if (!req || !path || !path[0]) return FILE_LOCK_OPEN;
    return lock_for_post(req, db_file_locked_post_for_path(req->db, path));
}

bool send_cached_file_response(cwist_http_request *req, cwist_http_response *res,
                               const char *path, const char *mime,
                               const char *cache_control, bool *not_modified) {
    if (t_file_private) {
        cache_control = "private, no-store";
        t_file_private = false;
    }
    /* Serve static text assets with compression in efficiency order: br -> zstd -> gzip */
    const char *accept_encoding = req ? cwist_http_header_get(req->headers, "Accept-Encoding") : NULL;
    const char *encoding = NULL;
    char compressed_path_buf[PATH_MAX];

    if (is_compressible_mime(mime) && accept_encoding && accept_encoding[0]) {
        const char *enc_candidates[3];
        int enc_count = 0;
        if (strstr(accept_encoding, "br")) enc_candidates[enc_count++] = "br";
        if (strstr(accept_encoding, "zstd")) enc_candidates[enc_count++] = "zstd";
        if (strstr(accept_encoding, "gzip")) enc_candidates[enc_count++] = "gzip";

        for (int i = 0; i < enc_count; i++) {
            if (ensure_compressed_cache(path, enc_candidates[i], compressed_path_buf, sizeof(compressed_path_buf))) {
                encoding = enc_candidates[i];
                path = compressed_path_buf;
                break;
            }
        }
    }

    struct stat st;
    if (not_modified) *not_modified = false;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return false;

    char etag[64];
    char last_modified[64];
    file_etag(&st, etag, sizeof(etag));
    http_date(st.st_mtime, last_modified, sizeof(last_modified));

    cwist_http_header_add(&res->headers, "Content-Type", mime ? mime : "application/octet-stream");
    cwist_http_header_add(&res->headers, "Vary", "Accept-Encoding");
    if (encoding) {
        cwist_http_header_add(&res->headers, "Content-Encoding", encoding);
    }
    cwist_http_header_add(&res->headers, "Cache-Control", cache_control ? cache_control : FILE_CACHE_CONTROL);
    cwist_http_header_add(&res->headers, "ETag", etag);
    cwist_http_header_add(&res->headers, "Accept-Ranges", "bytes");
    if (last_modified[0]) cwist_http_header_add(&res->headers, "Last-Modified", last_modified);



    if (request_cache_fresh(req, etag, last_modified)) {
        res->status_code = (cwist_http_status_t)304;
        cwist_sstring_assign(res->status_text, "Not Modified");
        cwist_sstring_assign(res->body, "");
        if (not_modified) *not_modified = true;
        return true;
    }

    off_t range_start = 0;
    off_t range_end = st.st_size - 1;
    bool is_range = false;

    const char *range_hdr = cwist_http_header_get(req->headers, "Range");
    if (range_hdr && strncmp(range_hdr, "bytes=", 6) == 0) {
        const char *p = range_hdr + 6;
        while (*p && isspace((unsigned char)*p)) p++;

        if (*p == '-') {
            p++;
            char *end_ptr;
            long long val = strtoll(p, &end_ptr, 10);
            if (end_ptr != p && val > 0) {
                if (val > (long long)st.st_size) {
                    val = (long long)st.st_size;
                }
                range_start = st.st_size - val;
                range_end = st.st_size - 1;
                is_range = true;
            }
        } else {
            char *end_ptr;
            long long start_val = strtoll(p, &end_ptr, 10);
            if (end_ptr != p && start_val >= 0) {
                p = end_ptr;
                while (*p && isspace((unsigned char)*p)) p++;
                if (*p == '-') {
                    p++;
                    while (*p && isspace((unsigned char)*p)) p++;
                    if (*p == '\0') {
                        if (start_val < (long long)st.st_size) {
                            range_start = start_val;
                            range_end = st.st_size - 1;
                            is_range = true;
                        }
                    } else {
                        char *end_ptr2;
                        long long end_val = strtoll(p, &end_ptr2, 10);
                        if (end_ptr2 != p && end_val >= start_val) {
                            range_start = start_val;
                            range_end = (end_val < (long long)st.st_size) ? end_val : (st.st_size - 1);
                            is_range = true;
                        }
                    }
                }
            }
        }

        if (!is_range) {
            res->status_code = (cwist_http_status_t)416;
            cwist_sstring_assign(res->status_text, "Range Not Satisfiable");
            char content_range[128];
            snprintf(content_range, sizeof(content_range), "bytes */%lld", (long long)st.st_size);
            cwist_http_header_add(&res->headers, "Content-Range", content_range);
            cwist_http_header_add(&res->headers, "Content-Length", "0");
            cwist_sstring_assign(res->body, "");
            if (not_modified) *not_modified = false;
            return true;
        }
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;

    size_t sz = (size_t)st.st_size;
    if (sz == 0) {
        close(fd);
        res->status_code = CWIST_HTTP_OK;
        cwist_sstring_assign(res->status_text, "OK");
        cwist_http_header_add(&res->headers, "Content-Length", "0");
        cwist_sstring_assign(res->body, "");
        return true;
    }

    size_t response_len = is_range ? (size_t)(range_end - range_start + 1) : sz;
    off_t response_offset = is_range ? range_start : 0;

    /* CWIST's HTTPS-over-HTTP/1.1 path stringifies the response and ignores
       res->use_file_stream content, so the body must be materialized here.
       HTTP/2 and HTTP/3 have their own send paths that honor file_stream. */
    bool is_http11_tls = g_config.use_tls && req->stream_id == 0 &&
        req->version && req->version->data &&
        strncmp(req->version->data, "HTTP/1.", 7) == 0;

    if (is_http11_tls) {
        /* +1: cwist_sstring_adopt_len terminates the buffer with a NUL at
         * buf[response_len], so it must be part of the allocation. */
        char *buf = (char *)cwist_alloc(response_len + 1);
        if (!buf) {
            close(fd);
            res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE;
            cwist_sstring_assign(res->status_text, "Service Unavailable");
            cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
            cwist_sstring_assign(res->body, "Asset too large for HTTP/1.1 TLS transport; use HTTP/2 or HTTP/3.");
            return true;
        }
        size_t total = 0;
        while (total < response_len) {
            ssize_t rc = pread(fd, buf + total, response_len - total,
                               response_offset + (off_t)total);
            if (rc <= 0) break;
            total += (size_t)rc;
        }
        close(fd);
        if (total != response_len) { cwist_free(buf); return false; }

        res->use_file_stream = false;
        /* Adopt the buffer instead of append+copy+free: peak memory stays at
         * one file-length buffer instead of two, which raises the practical
         * size ceiling of the HTTP/1.1 TLS path. */
        cwist_error_t adopt_err = cwist_sstring_adopt_len(res->body, buf, total);
        /* Check via the channel-agnostic helper: open-coding the wrong
         * channel here once misread success as failure and left
         * res->body->data dangling after the buffer was freed. */
        if (!cwist_error_is_ok(&adopt_err)) {
            cwist_free(buf);
            return false;
        }

        res->status_code = is_range ? (cwist_http_status_t)206 : CWIST_HTTP_OK;
        cwist_sstring_assign(res->status_text, is_range ? "Partial Content" : "OK");
        if (is_range) {
            char content_range[128];
            snprintf(content_range, sizeof(content_range), "bytes %lld-%lld/%lld",
                     (long long)range_start, (long long)range_end, (long long)st.st_size);
            cwist_http_header_add(&res->headers, "Content-Range", content_range);
        }
        char len_buf[32];
        snprintf(len_buf, sizeof(len_buf), "%zu", response_len);
        cwist_http_header_add(&res->headers, "Content-Length", len_buf);
        return true;
    }

    res->use_file_stream = true;
    res->file_stream_fd = fd;
    res->file_stream_auto_close = true;
    cwist_sstring_assign(res->body, "");

    if (is_range) {
        res->status_code = (cwist_http_status_t)206;
        cwist_sstring_assign(res->status_text, "Partial Content");
        char content_range[128];
        snprintf(content_range, sizeof(content_range), "bytes %lld-%lld/%lld",
                 (long long)range_start, (long long)range_end, (long long)st.st_size);
        cwist_http_header_add(&res->headers, "Content-Range", content_range);

        res->file_stream_len = response_len;
        res->file_stream_offset = range_start;
    } else {
        res->status_code = CWIST_HTTP_OK;
        cwist_sstring_assign(res->status_text, "OK");
        res->file_stream_len = sz;
        res->file_stream_offset = 0;
    }

    /* Firefox is strict about Content-Length matching the actual body length
       for range responses; ensure the header is explicit and correct. */
    char len_buf[32];
    snprintf(len_buf, sizeof(len_buf), "%zu", response_len);
    cwist_http_header_add(&res->headers, "Content-Length", len_buf);

    return true;
}

static bool client_accepts_webp(cwist_http_request *req) {
    const char *accept = cwist_http_header_get(req->headers, "Accept");
    return accept && strstr(accept, "image/webp") != NULL;
}

static void build_static_asset_thumb_path(const char *scope, const char *filename,
                                          int w, int h, char *out, size_t out_len) {
    char scope_fname[512] = {0};
    snprintf(scope_fname, sizeof(scope_fname), "%s_", scope);
    char *p = scope_fname + strlen(scope_fname);
    for (size_t i = 0; filename[i] && (size_t)(p - scope_fname) < sizeof(scope_fname) - 1; i++) {
        *p++ = (filename[i] == '/') ? '_' : filename[i];
    }
    *p = '\0';
    snprintf(out, out_len, "public/uploads/.thumbs/asset_%s_%dx%d.webp", scope_fname, w, h);
}

static bool build_image_preview_variant(cwist_http_request *req, cJSON *file,
                                        char *path, size_t path_len,
                                        char *mime_buf, size_t mime_len) {
    if (!req || !file || !path || !mime_buf || path_len == 0 || mime_len == 0) return false;

    cJSON *jpath = cJSON_GetObjectItem(file, "file_path");
    cJSON *jfilename = cJSON_GetObjectItem(file, "filename");
    cJSON *jmime = cJSON_GetObjectItem(file, "mime_type");
    cJSON *jthumb = cJSON_GetObjectItem(file, "thumb_path");
    cJSON *jpreview = cJSON_GetObjectItem(file, "preview_path");
    const char *orig_path = (jpath && jpath->type == cJSON_String && jpath->valuestring) ? jpath->valuestring : "";
    const char *filename = (jfilename && jfilename->type == cJSON_String && jfilename->valuestring) ? jfilename->valuestring : "";
    const char *mime = (jmime && jmime->type == cJSON_String && jmime->valuestring) ? jmime->valuestring : "";
    const char *thumb_path = (jthumb && jthumb->type == cJSON_String && jthumb->valuestring) ? jthumb->valuestring : "";
    const char *preview_path = (jpreview && jpreview->type == cJSON_String && jpreview->valuestring) ? jpreview->valuestring : "";
    int id = json_int(file, "id", 0);

    if (!orig_path[0] || id <= 0 || !is_safe_public_path(orig_path)) return false;
    if (!mime[0] || strcmp(mime, "application/octet-stream") == 0) {
        char detected_mime[128] = {0};
        if (mime_type_from_data(orig_path, detected_mime, sizeof(detected_mime))) {
            mime = detected_mime;
        } else {
            mime = mime_type(filename);
        }
    }

    if (strncmp(mime, "video/", 6) == 0) {
        /* Video poster requests: serve the webp thumbnail so the <video>
           poster attribute resolves. Generate one from the transcoded
           preview (or the original) when no thumbnail exists yet. */
        const char *thumb_ext = thumb_path[0] ? strrchr(thumb_path, '.') : NULL;
        if (thumb_path[0] && strncmp(thumb_path, "public/uploads/.thumbs/", 23) == 0 &&
            thumb_ext && strcasecmp(thumb_ext, ".webp") == 0 &&
            stat(thumb_path, &(struct stat){0}) == 0) {
            snprintf(path, path_len, "%s", thumb_path);
            snprintf(mime_buf, mime_len, "image/webp");
            return true;
        }
        char poster_path[PATH_MAX];
        snprintf(poster_path, sizeof(poster_path), "public/uploads/.thumbs/%d.webp", id);
        if (stat(poster_path, &(struct stat){0}) != 0) {
            const char *src = (preview_path[0] && stat(preview_path, &(struct stat){0}) == 0)
                                  ? preview_path
                                  : orig_path;
            if (!generate_video_thumb(src, poster_path, 1024, 1024)) return false;
            if (req->db) db_file_set_preview_paths(req->db, id, poster_path, preview_path);
        }
        snprintf(path, path_len, "%s", poster_path);
        snprintf(mime_buf, mime_len, "image/webp");
        return true;
    }
    if (strncmp(mime, "image/", 6) != 0) return false;

    char resolved[PATH_MAX];
    snprintf(resolved, sizeof(resolved), "%s", orig_path);
    const char *thumb_ext = thumb_path[0] ? strrchr(thumb_path, '.') : NULL;
    bool thumb_is_webp = thumb_ext && strcasecmp(thumb_ext, ".webp") == 0;

    const char *w_str = cwist_query_map_get(req->query_params, "w");
    const char *h_str = cwist_query_map_get(req->query_params, "h");
    bool has_size = w_str && h_str;
    bool is_gif = strcmp(mime, "image/gif") == 0;
    const char *poster_q = cwist_query_map_get(req->query_params, "poster");
    bool wants_poster = poster_q && (strcmp(poster_q, "1") == 0 || strcmp(poster_q, "true") == 0);

    if (is_gif) {
        if (wants_poster) {
            char poster_path[PATH_MAX];
            snprintf(poster_path, sizeof(poster_path), "public/uploads/.thumbs/%d_gif_poster.webp", id);
            if (stat(poster_path, &(struct stat){0}) != 0 &&
                !generate_image_thumb(orig_path, poster_path, 1024, 1024)) {
                return false;
            }
            snprintf(path, path_len, "%s", poster_path);
            snprintf(mime_buf, mime_len, "image/webp");
            return true;
        }
        char gif_webm_path[PATH_MAX];
        snprintf(gif_webm_path, sizeof(gif_webm_path), "public/uploads/.previews/%d.webm", id);
        if (stat(gif_webm_path, &(struct stat){0}) != 0) {
            if (!generate_webm_preview(orig_path, gif_webm_path, 720)) {
                snprintf(path, path_len, "%s", orig_path);
                snprintf(mime_buf, mime_len, "image/gif");
                return true;
            } else if (req->db) {
                db_file_set_preview_paths(req->db, id, thumb_path, gif_webm_path);
            }
        }
        snprintf(path, path_len, "%s", gif_webm_path);
        snprintf(mime_buf, mime_len, "video/webm");
        return true;
    }

    if (has_size) {
        int w = atoi(w_str);
        int h = atoi(h_str);
        if (w <= 0 || h <= 0) {
            w = 1024;
            h = 1024;
        }
        /* Floor at 320px so mobile srcset candidates (e.g. 480w) are
         * honored; the old 960/640 minimum made every phone download the
         * desktop-sized variant.  Generation cost is bounded by the 1920
         * ceiling, and variant files are cached on disk. */
        if (w < 320) w = 320;
        if (h < 320) h = 320;
        if (w > 1920) w = 1920;
        if (h > 1920) h = 1920;
        char webp_path[PATH_MAX];
        snprintf(webp_path, sizeof(webp_path), "public/uploads/.thumbs/%d_%dx%d.webp", id, w, h);
        if (stat(webp_path, &(struct stat){0}) != 0) {
            if (!generate_image_thumb(orig_path, webp_path, w, h)) {
                snprintf(webp_path, sizeof(webp_path), "%s", orig_path);
            }
        }
        snprintf(path, path_len, "%s", webp_path);
    } else {
        /* A FlyWire replica receives the row (with the primary's thumb_path)
         * but only the original's bytes, so the recorded thumbnail may be
         * missing locally; regenerate it below instead of serving a 404. */
        if (thumb_path[0] && strncmp(thumb_path, "public/uploads/.thumbs/", 23) == 0 && thumb_is_webp &&
            stat(thumb_path, &(struct stat){0}) == 0) {
            snprintf(path, path_len, "%s", thumb_path);
        } else {
            char webp_path[PATH_MAX];
            snprintf(webp_path, sizeof(webp_path), "public/uploads/.thumbs/%d.webp", id);
            if (stat(webp_path, &(struct stat){0}) != 0) {
                if (!generate_image_thumb(orig_path, webp_path, 1024, 1024)) {
                    snprintf(webp_path, sizeof(webp_path), "%s", orig_path);
                } else if (req->db) {
                    db_file_set_preview_paths(req->db, id, webp_path, preview_path);
                }
            }
            snprintf(path, path_len, "%s", webp_path);
        }
    }
    snprintf(mime_buf, mime_len, "image/webp");
    return true;
}

/* Serve a static image asset (img or profile scope) as a webp file with
   aggressive compression. PNG sources always take the webp path: every
   browser since ~2020 decodes webp and png almost always shrinks. Other
   image formats keep the Accept gate as a last-resort fallback for clients
   without webp support. Falls back to the original file when conversion
   fails. */
static bool send_static_asset_webp_response(cwist_http_request *req, cwist_http_response *res,
                                            const char *scope, const char *path, const char *filename,
                                            int default_w, int default_h) {
    const char *orig_mime = mime_type(filename);
    bool is_image = orig_mime && strncmp(orig_mime, "image/", 6) == 0;
    if (!is_image) {
        return send_cached_file_response(req, res, path, orig_mime, IMAGE_CACHE_CONTROL, NULL);
    }
    bool is_png = false;
    size_t fn_len = strlen(filename);
    if (fn_len >= 4 && strcasecmp(filename + fn_len - 4, ".png") == 0) is_png = true;
    /* Vector images cannot be raster-thumbnailed: running them through the
     * ffmpeg/webp pipeline spawns a decoder process per request, always
     * fails, and never caches the failure - serve the original file. */
    if (fn_len >= 4 && strcasecmp(filename + fn_len - 4, ".svg") == 0) {
        return send_cached_file_response(req, res, path, orig_mime, IMAGE_CACHE_CONTROL, NULL);
    }
    if (!is_png && !client_accepts_webp(req)) {
        return send_cached_file_response(req, res, path, orig_mime, IMAGE_CACHE_CONTROL, NULL);
    }

    int w = default_w;
    int h = default_h;
    const char *w_str = cwist_query_map_get(req->query_params, "w");
    const char *h_str = cwist_query_map_get(req->query_params, "h");
    if (w_str && h_str) {
        int qw = atoi(w_str);
        int qh = atoi(h_str);
        if (qw > 0 && qh > 0) {
            if (qw > 3072) qw = 3072;
            if (qh > 3072) qh = 3072;
            w = qw;
            h = qh;
        }
    }

    char thumb_path[PATH_MAX];
    build_static_asset_thumb_path(scope, filename, w, h, thumb_path, sizeof(thumb_path));
    struct stat st;
    if (stat(thumb_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        if (!generate_static_asset_webp(path, thumb_path, w, h)) {
            return send_cached_file_response(req, res, path, orig_mime, IMAGE_CACHE_CONTROL, NULL);
        }
    }
    return send_cached_file_response(req, res, thumb_path, "image/webp", IMAGE_CACHE_CONTROL, NULL);
}

static char *decode_upload_path_segment(const char *src) {
    if (!src) return NULL;
    size_t len = strlen(src);
    char *out = (char *)cwist_alloc(len + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '%') {
            if (i + 2 >= len || !isxdigit((unsigned char)src[i + 1]) || !isxdigit((unsigned char)src[i + 2])) {
                cwist_free(out);
                return NULL;
            }
            unsigned int val = 0;
            sscanf(src + i + 1, "%2x", &val);
            if (val == 0) {
                cwist_free(out);
                return NULL;
            }
            out[j++] = (char)val;
            i += 2;
        } else {
            out[j++] = src[i];
        }
    }
    out[j] = '\0';
    return out;
}

static bool is_safe_upload_name(const char *name) {
    return is_safe_filename_segment(name);
}

static bool is_safe_upload_preview_name(const char *name) {
    if (!name) return false;
    if (strncmp(name, ".thumbs/", 8) == 0) return is_safe_upload_name(name + 8);
    if (strncmp(name, ".previews/", 10) == 0) return is_safe_upload_name(name + 10);
    return false;
}

bool is_profile_pic_asset(cwist_db *db, const char *name) {
    if (!db || !name || !name[0]) return false;
    char profile_url[512];
    int written_profile = snprintf(profile_url, sizeof(profile_url), "/assets/profile/%s", name);
    if (written_profile < 0 || written_profile >= (int)sizeof(profile_url)) return false;

    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT 1 FROM users WHERE profile_pic=? LIMIT 1";
    if (sqlite3_prepare_v2(fly_db_conn(db), sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, profile_url, -1, SQLITE_STATIC);
    bool found = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return found;
}

void handler_asset_img(cwist_http_request *req, cwist_http_response *res) {
    const char *encoded = cwist_query_map_get(req->path_params, "filename");
    if (!encoded || !encoded[0]) { send_upload_not_found(res); return; }

    char *decoded = decode_upload_path_segment(encoded);
    if (!decoded || !is_safe_upload_name(decoded)) {
        cwist_free(decoded);
        send_upload_not_found(res);
        return;
    }

    char path[PATH_MAX];
    int written = snprintf(path, sizeof(path), "public/img/%s", decoded);
    if (written < 0 || written >= (int)sizeof(path) || !path_is_within_dir("public/img", path)) {
        cwist_free(decoded);
        send_upload_not_found(res);
        return;
    }

    if (!send_static_asset_webp_response(req, res, "img", path, decoded, 1920, 1920)) {
        cwist_free(decoded);
        send_upload_not_found(res);
        return;
    }

    cwist_free(decoded);
}

void handler_asset_upload(cwist_http_request *req, cwist_http_response *res) {
    const char *encoded = cwist_query_map_get(req->path_params, "filename");
    if (!encoded || !encoded[0]) { send_upload_not_found(res); return; }

    char *decoded = decode_upload_path_segment(encoded);
    if (!decoded) {
        send_upload_not_found(res);
        return;
    }
    bool top_level_upload = is_safe_upload_name(decoded);
    bool derived_upload = is_safe_upload_preview_name(decoded);
    if (!top_level_upload && !derived_upload) {
        cwist_free(decoded);
        send_upload_not_found(res);
        return;
    }

    char path[PATH_MAX];
    int written = snprintf(path, sizeof(path), "public/uploads/%s", decoded);
    if (written < 0 || written >= (int)sizeof(path) || !path_is_within_dir("public/uploads", path)) {
        cwist_free(decoded);
        send_upload_not_found(res);
        return;
    }

    char detected_mime[128] = {0};
    const char *response_mime = mime_type(decoded);
    if (mime_type_from_data(path, detected_mime, sizeof(detected_mime))) {
        response_mime = detected_mime;
    }

    const char *fallback = cwist_query_map_get(req->query_params, "tasfa_fallback");
    bool is_fallback = fallback && strcmp(fallback, "1") == 0;

    if (!is_fallback && top_level_upload && (!is_profile_pic_asset(req->db, decoded) || strncmp(response_mime, "image/", 6) != 0)) {
        cwist_free(decoded);
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cwist_sstring_assign(res->body, "Direct asset fetch disabled; use the reliable transfer path.");
        return;
    }

    /* Never render active browser markup/scripts (HTML, SVG, XML, JS) inline
     * from user uploads, even for pre-existing files fetched via fallback. */
    if (upload_mime_is_dangerous(response_mime) || upload_mime_is_dangerous(mime_type(decoded))) {
        char safe_disp_name[256];
        sanitize_content_disposition_filename(decoded, safe_disp_name, sizeof(safe_disp_name));
        char disp[320];
        snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", safe_disp_name);
        cwist_http_header_add(&res->headers, "Content-Disposition", disp);
        response_mime = "application/octet-stream";
    }

    if (file_lock_for_path(req, path) == FILE_LOCK_DENIED ||
        !send_cached_file_response(req, res, path, response_mime, IMAGE_CACHE_CONTROL, NULL)) {
        cwist_free(decoded);
        send_upload_not_found(res);
        return;
    }
    cwist_free(decoded);
}


void handler_asset_profile_upload(cwist_http_request *req, cwist_http_response *res) {
    const char *encoded = cwist_query_map_get(req->path_params, "filename");
    if (!encoded || !encoded[0]) { send_upload_not_found(res); return; }

    char *decoded = decode_upload_path_segment(encoded);
    if (!decoded || !is_safe_upload_name(decoded)) {
        cwist_free(decoded);
        send_upload_not_found(res);
        return;
    }

    if (!is_profile_pic_asset(req->db, decoded)) {
        cwist_free(decoded);
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cwist_sstring_assign(res->body, "Not a profile picture asset.");
        return;
    }

    char path[PATH_MAX];
    int written = snprintf(path, sizeof(path), "public/profile/%s", decoded);
    if (written < 0 || written >= (int)sizeof(path) || !path_is_within_dir("public/profile", path)) {
        cwist_free(decoded);
        send_upload_not_found(res);
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        written = snprintf(path, sizeof(path), "public/uploads/%s", decoded);
        if (written < 0 || written >= (int)sizeof(path) || !path_is_within_dir("public/uploads", path)) {
            cwist_free(decoded);
            send_upload_not_found(res);
            return;
        }
    }

    const char *raw = cwist_query_map_get(req->query_params, "raw");
    bool ok;
    if (raw && strcmp(raw, "1") == 0 && flywire_request_authorized(req)) {
        ok = send_cached_file_response(req, res, path, mime_type(decoded), FILE_CACHE_CONTROL, NULL);
    } else {
        ok = send_static_asset_webp_response(req, res, "profile", path, decoded, 512, 512);
    }
    if (!ok) {
        cwist_free(decoded);
        send_upload_not_found(res);
        return;
    }
    cwist_free(decoded);
}

void handler_file_repo(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    char sql[] =
        "SELECT a.id, a.user_id, a.filename, a.mime_type, a.file_path, a.size, a.created_at, a.thumb_path, a.preview_path "
        "FROM files a "
        "LEFT JOIN files b ON (a.post_id = b.post_id OR (a.post_id IS NULL AND b.post_id IS NULL)) "
        "AND a.filename = b.filename AND a.id < b.id "
        "WHERE (a.post_id = 0 OR a.post_id IS NULL) AND b.id IS NULL AND (a.file_path IS NULL OR a.file_path NOT LIKE '%/.thumbs/%') "
        "ORDER BY a.id DESC LIMIT 200";
    cJSON *files = NULL;
    cwist_db_query(req->db, sql, &files);
    char *pp = get_profile_pic(req->db, uid, role);
    cwist_sstring *page = render_file_repo(files, is_dark(req), role, uid, pp, is_mobile_request(req));
    if (files) cJSON_Delete(files);
    send_html_res(res, page);
    free(pp);
}

void handler_file_preview(cwist_http_request *req, cwist_http_response *res) {
    const char *id_str = cwist_query_map_get(req->path_params, "id");
    int id = id_str ? atoi(id_str) : 0;
    if (id <= 0) {
        send_upload_not_found(res);
        return;
    }

    cJSON *file = db_file_get(req->db, id);
    if (!file || file_lock_for(req, file) == FILE_LOCK_DENIED) {
        if (file) cJSON_Delete(file);
        send_upload_not_found(res);
        return;
    }

    char path[PATH_MAX];
    char mime_buf[128];
    if (!build_image_preview_variant(req, file, path, sizeof(path), mime_buf, sizeof(mime_buf))) {
        cJSON_Delete(file);
        send_upload_not_found(res);
        return;
    }
    if (!send_cached_file_response(req, res, path, mime_buf, IMAGE_CACHE_CONTROL, NULL)) {
        send_upload_not_found(res);
    }
    cJSON_Delete(file);
}

void handler_file_preview_handshake(cwist_http_request *req, cwist_http_response *res) {
    const char *id_str = cwist_query_map_get(req->path_params, "id");
    if (!id_str) {
        send_json_response(res, session_error_json("preview not found"), CWIST_HTTP_NOT_FOUND);
        return;
    }

    cJSON *file = db_file_get(req->db, atoi(id_str));
    if (!file || file_lock_for(req, file) == FILE_LOCK_DENIED) {
        if (file) cJSON_Delete(file);
        send_json_response(res, session_error_json("preview not found"), CWIST_HTTP_NOT_FOUND);
        return;
    }

    char path[PATH_MAX];
    char mime_buf[128];
    if (!build_image_preview_variant(req, file, path, sizeof(path), mime_buf, sizeof(mime_buf))) {
        cJSON_Delete(file);
        send_json_response(res, session_error_json("preview not found"), CWIST_HTTP_NOT_FOUND);
        return;
    }

    const char *filename = json_string_or_empty(file, "filename");
    bool mobile = is_mobile_request(req);
    int requested_chunk_size = atoi(cwist_query_map_get(req->query_params, "chunk_size") ? cwist_query_map_get(req->query_params, "chunk_size") : "0");
    tasfa_queue_sweep(g_q_downloads, tasfa_download_session_limit(), 300);
    int score = link_score_from_inputs(
        cwist_query_map_get(req->query_params, "link_stability_score"),
        cwist_query_map_get(req->query_params, "link_effective_type"),
        cwist_query_map_get(req->query_params, "link_downlink_mbps"),
        cwist_query_map_get(req->query_params, "link_rtt_ms"),
        cwist_query_map_get(req->query_params, "link_retry_events"),
        cwist_query_map_get(req->query_params, "link_timeout_events"),
        cwist_query_map_get(req->query_params, "link_save_data")
    );
    cJSON *obj = NULL;
    char media_name[512];
    snprintf(media_name, sizeof(media_name), "preview_%s", id_str);
    int fast_link_max = fast_download_chunk_max_from_request(
        cwist_query_map_get(req->query_params, "link_downlink_mbps"),
        cwist_query_map_get(req->query_params, "link_rtt_ms"),
        cwist_query_map_get(req->query_params, "link_effective_type"),
        cwist_query_map_get(req->query_params, "link_save_data")
    );
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) {
        cJSON_Delete(file);
        send_json_response(res, session_error_json("preview not found"), CWIST_HTTP_NOT_FOUND);
        return;
    }
    if (!init_download_session(filename, mime_buf, path, (long long)st.st_size, mobile, score, requested_chunk_size, fast_link_max, atoi(id_str), media_name, &obj)) {
        cJSON_Delete(file);
        send_json_response(res, session_error_json("preview handshake failed"), CWIST_HTTP_INTERNAL_ERROR);
        return;
    }
    const char *session_id = json_string_or_empty(obj, "session_id");
    if (!tasfa_queue_try_enter(g_q_downloads, tasfa_download_session_limit(), session_id)) {
        cleanup_download_session(session_id);
        cJSON_Delete(obj);
        cJSON_Delete(file);
        send_queued_json(res, "too many concurrent downloads", 3);
        return;
    }
    if (!is_client_connected(req)) {
        tasfa_queue_leave(g_q_downloads, tasfa_download_session_limit(), session_id);
        cleanup_download_session(session_id);
        cJSON_Delete(obj);
        cJSON_Delete(file);
        send_json_response(res, session_error_json("client disconnected"), CWIST_HTTP_SERVICE_UNAVAILABLE);
        return;
    }
    cJSON_Delete(file);
    send_json_response(res, obj, CWIST_HTTP_OK);
}

void handler_file_preview_chunk(cwist_http_request *req, cwist_http_response *res) {
    handler_file_download_chunk(req, res);
}

void handler_file_detail_get(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    const char *id_str = cwist_query_map_get(req->path_params, "id");
    if (!id_str) { res->status_code = CWIST_HTTP_NOT_FOUND; cwist_sstring_assign(res->body, "Not found"); return; }
    cJSON *file = db_file_get(req->db, atoi(id_str));
    if (file && file_lock_for(req, file) == FILE_LOCK_DENIED) { cJSON_Delete(file); file = NULL; }
    if (!file) { res->status_code = CWIST_HTTP_NOT_FOUND; cwist_sstring_assign(res->body, "Not found"); return; }
    cJSON *comments = db_comment_list_by_target(req->db, "file", atoi(id_str));
    social_apply_blocks(req->db, uid, comments, "user_id", false);
    char *pp = get_profile_pic(req->db, uid, role);
    cwist_sstring *page = render_file_detail(file, comments, is_dark(req), role, pp, uid, is_mobile_request(req));
    cJSON_Delete(file);
    if (comments) cJSON_Delete(comments);
    send_html_res(res, page);
    free(pp);
}

void handler_file_download(cwist_http_request *req, cwist_http_response *res) {
    const char *id_str = cwist_query_map_get(req->path_params, "id");
    if (!id_str) { send_upload_not_found(res); return; }

    cJSON *file = db_file_get(req->db, atoi(id_str));
    if (file && file_lock_for(req, file) == FILE_LOCK_DENIED) { cJSON_Delete(file); file = NULL; }
    if (!file) { send_upload_not_found(res); return; }

    cJSON *jpath = cJSON_GetObjectItem(file, "file_path");
    cJSON *jfilename = cJSON_GetObjectItem(file, "filename");
    cJSON *jmime = cJSON_GetObjectItem(file, "mime_type");
    cJSON *jthumb = cJSON_GetObjectItem(file, "thumb_path");
    cJSON *jpreview = cJSON_GetObjectItem(file, "preview_path");
    char resolved_path[PATH_MAX];
    snprintf(resolved_path, sizeof(resolved_path), "%s", (jpath && jpath->type == cJSON_String && jpath->valuestring) ? jpath->valuestring : "");
    const char *filename = (jfilename && jfilename->type == cJSON_String && jfilename->valuestring) ? jfilename->valuestring : "download";
    const char *mime = (jmime && jmime->type == cJSON_String && jmime->valuestring) ? jmime->valuestring : "application/octet-stream";
    const char *thumb_path = (jthumb && jthumb->type == cJSON_String && jthumb->valuestring) ? jthumb->valuestring : "";
    const char *preview_path = (jpreview && jpreview->type == cJSON_String && jpreview->valuestring) ? jpreview->valuestring : "";
    bool is_image = strncmp(mime, "image/", 6) == 0;
    bool is_media = strncmp(mime, "video/", 6) == 0 || strncmp(mime, "audio/", 6) == 0;

    /* Offloaded objects live in the S3 bucket: hand the client a time-limited
     * presigned URL instead of a local file. */
    if (s3_path_is(resolved_path)) {
        char presigned[2048];
        bool ok = s3_presign_get(s3_path_key(resolved_path), presigned, sizeof(presigned), 3600);
        cJSON_Delete(file);
        if (!ok) { send_upload_not_found(res); return; }
        redirect(res, presigned);
        return;
    }
    if (!is_image && !is_media && (!mime[0] || strcmp(mime, "application/octet-stream") == 0)) {
        const char *name_mime = mime_type(filename);
        if (name_mime) {
            if (strncmp(name_mime, "image/", 6) == 0) {
                mime = name_mime;
                is_image = true;
            } else if (strncmp(name_mime, "video/", 6) == 0 || strncmp(name_mime, "audio/", 6) == 0) {
                mime = name_mime;
                is_media = true;
            }
        }
    }

    struct stat st;
    if (!is_safe_public_path(resolved_path) || !path_is_within_dir("public/uploads", resolved_path) ||
        stat(resolved_path, &st) != 0 || st.st_size <= 0) {
        cJSON_Delete(file);
        send_upload_not_found(res);
        return;
    }

    char detected_mime[128] = {0};
    if (mime_type_from_data(resolved_path, detected_mime, sizeof(detected_mime))) {
        mime = detected_mime;
        is_image = strncmp(mime, "image/", 6) == 0;
        is_media = strncmp(mime, "video/", 6) == 0 || strncmp(mime, "audio/", 6) == 0;
    }

    if (is_image) {
        const char *w_str = cwist_query_map_get(req->query_params, "w");
        const char *h_str = cwist_query_map_get(req->query_params, "h");
        if (w_str && h_str) {
            int w = atoi(w_str);
            int h = atoi(h_str);
            if (w > 0 && h > 0) {
                if (w >= h) {
                    if (w < 1080) w = 1080;
                    if (h < 720) h = 720;
                } else {
                    if (w < 720) w = 720;
                    if (h < 1080) h = 1080;
                }
                if (w > 3072) w = 3072;
                if (h > 3072) h = 3072;

                char thumb_img_path[PATH_MAX];
                snprintf(thumb_img_path, sizeof(thumb_img_path), "public/uploads/.thumbs/%d_%dx%d.webp", atoi(id_str), w, h);
                struct stat pst;
                if (stat(thumb_img_path, &pst) != 0 || !S_ISREG(pst.st_mode) || pst.st_size <= 0) {
                    if (generate_image_thumb(resolved_path, thumb_img_path, w, h)) {
                        snprintf(resolved_path, sizeof(resolved_path), "%s", thumb_img_path);
                        mime = "image/webp";
                    }
                } else {
                    snprintf(resolved_path, sizeof(resolved_path), "%s", thumb_img_path);
                    mime = "image/webp";
                }
            }
        }
    }

    const char *path = resolved_path;

    bool wants_preview = false;
    const char *preview_q = cwist_query_map_get(req->query_params, "preview");
    if (preview_q && (strcmp(preview_q, "1") == 0 || strcmp(preview_q, "true") == 0)) {
        wants_preview = true;
    }
    char generated_preview[PATH_MAX] = {0};
    if (wants_preview && strcmp(mime, "image/gif") == 0) {
        struct stat pst;
        if (preview_path[0] && strncmp(preview_path, "public/uploads/", 15) == 0 &&
            stat(preview_path, &pst) == 0 && S_ISREG(pst.st_mode) && pst.st_size > 0) {
            path = preview_path;
        } else {
            snprintf(generated_preview, sizeof(generated_preview), "public/uploads/.previews/%d.mp4", atoi(id_str));
            if ((stat(generated_preview, &pst) != 0 || !S_ISREG(pst.st_mode) || pst.st_size <= 0) &&
                !generate_video_preview(path, generated_preview, 720)) {
                cJSON_Delete(file);
                send_upload_not_found(res);
                return;
            }
            db_file_set_preview_paths(req->db, atoi(id_str), thumb_path, generated_preview);
            path = generated_preview;
        }
        filename = "preview.mp4";
        mime = "video/mp4";
        is_image = false;
        is_media = true;
    }

    const char *fallback = cwist_query_map_get(req->query_params, "tasfa_fallback");
    bool is_fallback = fallback && strcmp(fallback, "1") == 0;
    /* A replica pulling the bytes it replicates: no browser, no TASFA session. */
    bool is_peer = flywire_request_authorized(req);

    if (!is_fallback && !is_peer && g_config.use_tasfa && !is_image) {
        bool has_valid_session = false;
        const char *session_id = cwist_http_header_get(req->headers, "X-TASFA-Session-ID");
        const char *session_token = cwist_http_header_get(req->headers, "X-TASFA-Session-Token");
        if (!session_id || !session_token) {
            session_id = cwist_query_map_get(req->query_params, "session_id");
            session_token = cwist_query_map_get(req->query_params, "session_token");
        }
        if (session_id && session_token) {
            cJSON *meta = load_download_session_cached(session_id);
            if (meta) {
                cJSON *tok = cJSON_GetObjectItem(meta, "session_token");
                if (tok && cJSON_IsString(tok) && tok->valuestring && secure_str_eq(session_token, tok->valuestring)) {
                    has_valid_session = true;
                }
                cJSON_Delete(meta);
            }
        }
        if (!has_valid_session) {
            cJSON_Delete(file);
            res->status_code = CWIST_HTTP_FORBIDDEN;
            cwist_sstring_assign(res->body, "Direct download disabled; use the reliable transfer path.");
            return;
        }
    }

    bool dangerous_mime = upload_mime_is_dangerous(mime) || upload_mime_is_dangerous(mime_type(filename));
    if (dangerous_mime) {
        mime = "application/octet-stream";
        is_image = false;
        is_media = false;
    }

    char safe_disp_name[256];
    sanitize_content_disposition_filename(filename, safe_disp_name, sizeof(safe_disp_name));
    char disp[512];
    snprintf(disp, sizeof(disp), "%s; filename=\"%s\"", (is_image || is_media) ? "inline" : "attachment", safe_disp_name);
    cwist_http_header_add(&res->headers, "Content-Disposition", disp);

    if (!is_peer) db_file_increment_download(req->db, atoi(id_str));

    bool not_modified = false;
    bool ok = send_cached_file_response(req, res, path, mime, is_image ? IMAGE_CACHE_CONTROL : FILE_CACHE_CONTROL, &not_modified);
    cJSON_Delete(file);
    if (!ok) {
        send_upload_not_found(res);
        return;
    }
}

/* Remove a file's bytes, thumbnail and preview, then its row (journaled,
 * so replicas drop it too). The caller has checked permission. */
bool file_delete_record(cwist_db *db, cJSON *f, int by_uid) {
    if (!f) return false;
    int fid = json_int(f, "id", 0);
    if (fid <= 0) return false;
    cJSON *fpath = cJSON_GetObjectItem(f, "file_path");
    cJSON *thumb_path = cJSON_GetObjectItem(f, "thumb_path");
    cJSON *preview_path = cJSON_GetObjectItem(f, "preview_path");
    if (fpath && fpath->valuestring && fpath->valuestring[0]) {
        storage_delete_file(fpath->valuestring);
    }
    if (thumb_path && thumb_path->valuestring && thumb_path->valuestring[0] && is_safe_public_path(thumb_path->valuestring)) {
        unlink(thumb_path->valuestring);
    } else if (thumb_path && thumb_path->valuestring && thumb_path->valuestring[0]) {
        CWIST_LOG_WARN("Refusing to delete unsafe thumb path: %s", thumb_path->valuestring);
    }
    if (preview_path && preview_path->valuestring && preview_path->valuestring[0] &&
        (!fpath || !fpath->valuestring || strcmp(preview_path->valuestring, fpath->valuestring) != 0) &&
        is_safe_public_path(preview_path->valuestring)) {
        unlink(preview_path->valuestring);
    } else if (preview_path && preview_path->valuestring && preview_path->valuestring[0]) {
        CWIST_LOG_WARN("Refusing to delete unsafe preview path: %s", preview_path->valuestring);
    }
    if (!db_file_delete(db, fid)) {
        CWIST_LOG_ERROR("File delete failed: fid=%d by_uid=%d", fid, by_uid);
        return false;
    }
    CWIST_LOG_INFO("File deleted: fid=%d by_uid=%d", fid, by_uid);
    return true;
}

void handler_file_delete(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    cwist_query_map *kv = cwist_query_map_create(); cwist_query_map_parse(kv, req->body->data);
    const char *id_str = cwist_query_map_get(kv, "id");
    const char *delete_pin = cwist_query_map_get(kv, "delete_pin");
    /* not_found | forbidden | failed | deleted */
    const char *outcome = "not_found";
    if (id_str) {
        cJSON *f = db_file_get(req->db, atoi(id_str));
        if (f) {
            int file_uid = json_int(f, "user_id", 0);
            cJSON *pin_hash = cJSON_GetObjectItem(f, "delete_pin_hash");
            bool pin_ok = delete_pin && pin_hash && pin_hash->valuestring && pin_hash->valuestring[0] &&
                          auth_verify_password(delete_pin, pin_hash->valuestring);
            bool can_delete = (role[0] && strcmp(role, "admin") == 0) || (file_uid > 0 && file_uid == uid) || pin_ok;
            if (can_delete) {
                outcome = file_delete_record(req->db, f, uid) ? "deleted" : "failed";
                if (strcmp(outcome, "deleted") == 0) page_cache_invalidate_all();
            } else {
                outcome = "forbidden";
                CWIST_LOG_WARN("File delete forbidden: fid=%s by_uid=%d role=%s", id_str, uid, role);
            }
            cJSON_Delete(f);
        }
    }
    cwist_query_map_destroy(kv);
    /* The editor deletes over XHR and must know whether the file is really
     * gone; dropping its card on a failed delete left the file attached to
     * the post with no way to see it from the editor. */
    if (cwist_http_header_get(req->headers, "X-Requested-With")) {
        bool ok = strcmp(outcome, "deleted") == 0;
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddBoolToObject(obj, "ok", ok);
        if (!ok) cJSON_AddStringToObject(obj, "error", outcome);
        send_json_response(res, obj, ok ? CWIST_HTTP_OK
                                        : strcmp(outcome, "forbidden") == 0 ? CWIST_HTTP_FORBIDDEN
                                        : strcmp(outcome, "not_found") == 0 ? CWIST_HTTP_NOT_FOUND
                                        : CWIST_HTTP_INTERNAL_ERROR);
        return;
    }
    redirect(res, "/files");
}
