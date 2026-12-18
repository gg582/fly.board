#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "tasfa_internal.h"
#include <cwist/core/mem/alloc.h>

/* Session buffers stay outside thread-local GC; every release uses CWIST. */
#define malloc cwist_malloc
#include "core/fly_alloc.h"
#define calloc fly_calloc_untracked
#define realloc cwist_realloc
#define free cwist_free

int g_media_concurrency = 0;
pthread_mutex_t g_media_mtx = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_media_cond = PTHREAD_COND_INITIALIZER;

long long tasfa_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return ((long long)ts.tv_sec * 1000LL) + ((long long)ts.tv_nsec / 1000000LL);
}

bool is_mobile_request(cwist_http_request *req) {
    const char *ua = cwist_http_header_get(req->headers, "User-Agent");
    if (!ua) return false;
    const char *p = ua;
    while (*p) {
        if (strncasecmp(p, "Mobile", 6) == 0 || strncasecmp(p, "Android", 7) == 0 ||
            strncasecmp(p, "iPhone", 6) == 0 || strncasecmp(p, "iPad", 4) == 0 ||
            strncasecmp(p, "Mobi", 4) == 0) {
            return true;
        }
        p++;
    }
    return false;
}

static int normalize_chunk_size_hint(int requested, int fallback, int min_value, int max_value) {
    if (requested <= 0) return fallback;
    int quantum = 128 * 1024;
    requested = (requested / quantum) * quantum;
    if (requested < quantum) requested = quantum;
    if (requested < min_value) {
        while (requested < min_value && requested > 0) requested *= 2;
    }
    if (requested > max_value) {
        while (requested > max_value) requested /= 2;
    }
    if (requested < min_value) return min_value;
    if (requested > max_value) return max_value;
    return requested;
}

int choose_chunk_size_upload(bool mobile, int requested) {
    int fallback = mobile ? TASFA_UPLOAD_CHUNK_SIZE_MOBILE : TASFA_UPLOAD_CHUNK_SIZE_DEFAULT;
    int max_value = mobile ? TASFA_UPLOAD_CHUNK_SIZE_MOBILE_MAX : TASFA_UPLOAD_CHUNK_SIZE_MAX;
    return normalize_chunk_size_hint(requested, fallback, TASFA_UPLOAD_CHUNK_SIZE_MIN, max_value);
}

int tasfa_upload_session_limit(void) {
    int limit = g_config.max_total_parallel_uploads;
    if (limit < 1) limit = 1;
    if (limit > TASFA_MAX_CONCURRENT_UPLOADS) limit = TASFA_MAX_CONCURRENT_UPLOADS;
    return limit;
}

int tasfa_download_session_limit(void) {
    int limit = g_config.max_concurrent_downloads;
    if (limit < 1) limit = 1;
    if (limit > TASFA_MAX_CONCURRENT_DOWNLOADS) limit = TASFA_MAX_CONCURRENT_DOWNLOADS;
    return limit;
}

int tasfa_upload_parallel_limit(void) {
    int limit = g_config.max_upload_parallel_chunks;
    if (limit < 1) limit = 1;
    if (limit > TASFA_UPLOAD_MAX_PARALLEL) limit = TASFA_UPLOAD_MAX_PARALLEL;
    return limit;
}

int fast_download_chunk_max_from_request(const char *downlink_mbps, const char *rtt_ms, const char *effective_type, const char *save_data) {
    if (!downlink_mbps || !downlink_mbps[0]) return TASFA_DOWNLOAD_CHUNK_SIZE_MAX;
    char *end = NULL;
    double downlink = strtod(downlink_mbps, &end);
    if (end == downlink_mbps || downlink < 500.0) return TASFA_DOWNLOAD_CHUNK_SIZE_MAX;
    if (save_data && strcmp(save_data, "1") == 0) return TASFA_DOWNLOAD_CHUNK_SIZE_MAX;
    if (effective_type && (strcmp(effective_type, "slow-2g") == 0 || strcmp(effective_type, "2g") == 0 || strcmp(effective_type, "3g") == 0)) {
        return TASFA_DOWNLOAD_CHUNK_SIZE_MAX;
    }
    if (rtt_ms && rtt_ms[0]) {
        end = NULL;
        double rtt = strtod(rtt_ms, &end);
        if (end != rtt_ms && rtt > 80.0) return TASFA_DOWNLOAD_CHUNK_SIZE_MAX;
    }
    return downlink >= 900.0 ? TASFA_DOWNLOAD_CHUNK_SIZE_ULTRA_MAX : TASFA_DOWNLOAD_CHUNK_SIZE_FAST_MAX;
}

int choose_chunk_size_download(bool mobile, int requested, long long total_size, int fast_link_max) {
    int fallback = mobile ? TASFA_DOWNLOAD_CHUNK_SIZE_MOBILE : TASFA_DOWNLOAD_CHUNK_SIZE_DEFAULT;
    int max_value = fast_link_max > TASFA_DOWNLOAD_CHUNK_SIZE_MAX ? fast_link_max : TASFA_DOWNLOAD_CHUNK_SIZE_MAX;
    /* Large files: bigger chunks reduce per-chunk RTT overhead, critical for mobile HD video */
    if (total_size > 100 * 1024 * 1024LL) {
        fallback = mobile ? (10 * 1024 * 1024) : (16 * 1024 * 1024);
    }
    if (total_size > 1024 * 1024 * 1024LL) {
        fallback = max_value > TASFA_DOWNLOAD_CHUNK_SIZE_MAX ? max_value : (mobile ? (14 * 1024 * 1024) : (32 * 1024 * 1024));
    }
    return normalize_chunk_size_hint(requested, fallback, TASFA_DOWNLOAD_CHUNK_SIZE_MIN, max_value);
}

void normalize_tasfa_image_dimensions(int *width, int *height) {
    const int min_dimension = 256;
    const int max_dimension = 1920;
    const int bucket = 128;
    int w = width ? *width : 0;
    int h = height ? *height : 0;

    if (w < min_dimension) w = min_dimension;
    if (h < min_dimension) h = min_dimension;
    if (w > max_dimension) w = max_dimension;
    if (h > max_dimension) h = max_dimension;

    w = ((w + bucket - 1) / bucket) * bucket;
    h = ((h + bucket - 1) / bucket) * bucket;
    if (w > max_dimension) w = max_dimension;
    if (h > max_dimension) h = max_dimension;
    if (width) *width = w;
    if (height) *height = h;
}

void add_keepalive_headers(cwist_http_response *res) {
    /* Connection and Keep-Alive are handled globally by global_middleware. */
    (void)res;
}

void send_queued_json(cwist_http_response *res, const char *msg, int retry_after) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", false);
    cJSON_AddBoolToObject(obj, "queued", true);
    cJSON_AddStringToObject(obj, "error", msg ? msg : "server busy");
    cJSON_AddNumberToObject(obj, "retry_after", retry_after > 0 ? retry_after : 0);
    res->status_code = (cwist_http_status_t)429;
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    char retry_buf[16];
    snprintf(retry_buf, sizeof(retry_buf), "%d", retry_after > 0 ? retry_after : 0);
    cwist_http_header_add(&res->headers, "Retry-After", retry_buf);
    add_keepalive_headers(res);
    char *json = cJSON_PrintUnformatted(obj);
    cwist_sstring_assign(res->body, json ? json : "{}");
    if (json) cwist_free(json);
    cJSON_Delete(obj);
}

static const char *http_status_text(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 410: return "Gone";
        case 413: return "Payload Too Large";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default:  return "Unknown";
    }
}

void send_json_response(cwist_http_response *res, cJSON *obj, int status_code) {
    char *json = cJSON_PrintUnformatted(obj);
    res->status_code = (cwist_http_status_t)status_code;
    cwist_sstring_assign(res->status_text, (char *)http_status_text(status_code));
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    /* Dynamic JSON (sessions, handshake, chunk errors) must not be cached. */
    cwist_http_header_add(&res->headers, "Cache-Control", "no-store, no-cache, must-revalidate, private");
    cwist_http_header_add(&res->headers, "Vary", "Origin, Accept-Encoding");
    add_keepalive_headers(res);
    cwist_sstring_assign(res->body, json ? json : "{}");
    if (json) cwist_free(json);
    cJSON_Delete(obj);
}

cJSON *session_error_json(const char *error) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", false);
    cJSON_AddStringToObject(obj, "error", error ? error : "unknown error");
    return obj;
}

bool is_safe_segment(const char *value) {
    if (!value || !value[0] || value[0] == '.') return false;
    size_t len = 0;
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (!(isalnum(*p) || *p == '-' || *p == '_' || *p == '.')) return false;
        if (*p == '.' && p[1] == '.') return false;
        if (++len > 128) return false;
    }
    return true;
}

bool is_safe_filename_simple(const char *name) {
    return is_safe_filename_segment(name);
}

bool is_safe_upload_asset_name(const char *name) {
    if (is_safe_filename_segment(name)) return true;
    if (!name) return false;
    if (strncmp(name, ".thumbs/", 8) == 0) return is_safe_filename_segment(name + 8);
    if (strncmp(name, ".previews/", 10) == 0) return is_safe_filename_segment(name + 10);
    return false;
}

char *decode_segment(const char *src) {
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
            unsigned int value = 0;
            sscanf(src + i + 1, "%2x", &value);
            if (value == 0) {
                cwist_free(out);
                return NULL;
            }
            out[j++] = (char)value;
            i += 2;
        } else {
            out[j++] = src[i];
        }
    }
    out[j] = '\0';
    return out;
}

const char *json_string(cJSON *obj, const char *key, const char *def) {
    cJSON *item = cJSON_GetObjectItem(obj, key);
    if (item && cJSON_IsString(item) && item->valuestring) return item->valuestring;
    return def;
}

long long json_long_long(cJSON *obj, const char *key, long long def) {
    cJSON *item = cJSON_GetObjectItem(obj, key);
    if (!item) return def;
    if (cJSON_IsNumber(item)) return (long long)item->valuedouble;
    if (cJSON_IsString(item) && item->valuestring) return atoll(item->valuestring);
    return def;
}

double json_double(cJSON *obj, const char *key, double def) {
    cJSON *item = cJSON_GetObjectItem(obj, key);
    if (!item) return def;
    if (cJSON_IsNumber(item)) return item->valuedouble;
    if (cJSON_IsString(item) && item->valuestring) return atof(item->valuestring);
    return def;
}

bool random_hex(char *out, size_t bytes_len) {
    unsigned char buf[64];
    if (!out || bytes_len == 0 || bytes_len > sizeof(buf)) return false;
    if (RAND_bytes(buf, (int)bytes_len) != 1) return false;
    for (size_t i = 0; i < bytes_len; i++) snprintf(out + (i * 2), 3, "%02x", buf[i]);
    out[bytes_len * 2] = '\0';
    return true;
}

bool secure_str_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t a_len = strlen(a);
    size_t b_len = strlen(b);
    if (a_len != b_len) return false;
    return CRYPTO_memcmp(a, b, a_len) == 0;
}

char *hex_encode_alloc(const unsigned char *data, size_t len) {
    if (!data || !len) return NULL;
    char *out = (char *)cwist_alloc((len * 2) + 1);
    if (!out) return NULL;
    for (size_t i = 0; i < len; i++) snprintf(out + (i * 2), 3, "%02x", data[i]);
    out[len * 2] = '\0';
    return out;
}

int link_score_from_inputs(const char *score_str, const char *effective_type, const char *downlink_str,
                           const char *rtt_str, const char *retry_str, const char *timeout_str, const char *save_data_str) {
    return media_quality_score_from_link(score_str, effective_type, downlink_str, rtt_str, retry_str, timeout_str, save_data_str);
}

void choose_upload_window(bool mobile, int score, int *initial_parallel, int *max_parallel, int *pacing_ms) {
    int initial_value = TASFA_UPLOAD_DEFAULT_PARALLEL;
    int max_value = TASFA_UPLOAD_MAX_PARALLEL;
    int pace = 0;
    if (score >= 45) { initial_value = 32; max_value = 48; }
    else if (score >= 25) { initial_value = 24; max_value = 32; pace = 0; }
    else if (score >= 10) { initial_value = 16; max_value = 24; pace = 1; }
    else { initial_value = 10; max_value = 16; pace = 3; }

    int floor = mobile ? 4 : 8;
    if (initial_value < floor) initial_value = floor;

    int configured_max = tasfa_upload_parallel_limit();
    if (max_value > configured_max) max_value = configured_max;
    if (initial_value > max_value) initial_value = max_value;
    if (initial_parallel) *initial_parallel = initial_value;
    if (max_parallel) *max_parallel = max_value;
    if (pacing_ms) *pacing_ms = pace;
}

void choose_download_profile(bool mobile, int score, int *initial_parallel, int *max_parallel, int *pacing_ms, int *coalesce_chunks) {
    int initial_value = 18, max_value = 36, pace = 0, coalesce = 12;
    if (score < 25) { initial_value = 10; max_value = 18; pace = 4; coalesce = 4; }
    else if (score < 45) { initial_value = 14; max_value = 28; pace = 1; coalesce = 8; }
    else if (score < 65) { initial_value = 18; max_value = 36; pace = 0; coalesce = 12; }
    else { initial_value = 24; max_value = 48; coalesce = 16; }
    /* Mobile high-res video: ensure enough parallelism to keep pipe full despite high RTT */
    if (mobile) {
        if (initial_value < 14) initial_value = 14;
        if (max_value < 28) max_value = 28;
        if (coalesce < 8) coalesce = 8;
    }
    if (max_value > TASFA_DOWNLOAD_MAX_PARALLEL) max_value = TASFA_DOWNLOAD_MAX_PARALLEL;
    if (initial_value > max_value) initial_value = max_value;
    if (initial_parallel) *initial_parallel = initial_value;
    if (max_parallel) *max_parallel = max_value;
    if (pacing_ms) *pacing_ms = pace;
    if (coalesce_chunks) *coalesce_chunks = coalesce;
}

bool str_contains_ci_local(const char *haystack, const char *needle) {
    if (!haystack || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool is_client_connected(cwist_http_request *req) {
    if (!req || req->client_fd < 0) return true; /* background worker: no fd, assume ok */
    char buf;
    ssize_t r = recv(req->client_fd, &buf, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r == 0) {
        return false; /* EOF: client closed connection */
    }
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return true; /* Still connected, no data */
        }
        return false; /* Client disconnected due to error */
    }
    return true; /* Data available, client still connected */
}

static bool copy_file_chunked(const char *src, const char *dst) {
    FILE *fsrc = fopen(src, "rb");
    if (!fsrc) return false;
    FILE *fdst = fopen(dst, "wb");
    if (!fdst) {
        fclose(fsrc);
        return false;
    }
    char buf[65536];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), fsrc)) > 0) {
        if (fwrite(buf, 1, n, fdst) != n) {
            ok = false;
            break;
        }
    }
    fclose(fsrc);
    fclose(fdst);
    return ok;
}

int rename_fallback(const char *src, const char *dst) {
    if (rename(src, dst) == 0) return 0;
    if (errno == EXDEV) {
        if (copy_file_chunked(src, dst)) {
            unlink(src);
            return 0;
        }
    }
    return -1;
}

bool sha256_file(const char *path, unsigned char out[32]) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) SHA256_Update(&ctx, buf, n);
    fclose(f);
    SHA256_Final(out, &ctx);
    return true;
}

/* --- Rolling SHA-256 over the upload temp file ---
 * Data chunks arrive out of order, so the ctx only consumes the contiguous
 * prefix: each stored chunk is recorded, and every chunk that extends the
 * already-received prefix is read back from the temp file and fed in offset
 * order. Finalize uses the ctx only when the whole file was consumed;
 * otherwise it falls back to sha256_file(). Any rewrite of already-consumed
 * bytes (HTP peeling recovery, integrity resets) invalidates the slot. The
 * registry is in-memory only: after a server restart mid-upload no slot
 * exists and finalize transparently falls back to the full re-read. */

typedef struct {
    char upload_id[33];
    bool used;
    long long total_size;
    int chunk_size;
    int data_chunks;
    int next_chunk;   /* first data chunk not yet fed to the ctx */
    long long consumed; /* bytes fed to the ctx */
    char *received;   /* per-data-chunk received bitmap */
    SHA256_CTX ctx;
} rolling_hash_slot_t;

#define TASFA_ROLLING_HASH_SLOTS 256
static rolling_hash_slot_t g_rolling_hashes[TASFA_ROLLING_HASH_SLOTS];
static pthread_mutex_t g_rolling_hash_mtx = PTHREAD_MUTEX_INITIALIZER;

static rolling_hash_slot_t *rolling_hash_find_locked(const char *upload_id) {
    if (!upload_id || !upload_id[0]) return NULL;
    for (int i = 0; i < TASFA_ROLLING_HASH_SLOTS; i++) {
        if (g_rolling_hashes[i].used && strcmp(g_rolling_hashes[i].upload_id, upload_id) == 0)
            return &g_rolling_hashes[i];
    }
    return NULL;
}

static void rolling_hash_drop_locked(rolling_hash_slot_t *slot) {
    free(slot->received);
    memset(slot, 0, sizeof(*slot));
}

void tasfa_rolling_hash_reset(const char *upload_id) {
    pthread_mutex_lock(&g_rolling_hash_mtx);
    rolling_hash_slot_t *slot = rolling_hash_find_locked(upload_id);
    if (slot) rolling_hash_drop_locked(slot);
    pthread_mutex_unlock(&g_rolling_hash_mtx);
}

/* A recovered/re-sent chunk that was already fed to the ctx would desync the
 * digest; drop the slot so finalize falls back to the full re-read. */
void tasfa_rolling_hash_notify_rewrite(const char *upload_id, int chunk_index) {
    pthread_mutex_lock(&g_rolling_hash_mtx);
    rolling_hash_slot_t *slot = rolling_hash_find_locked(upload_id);
    if (slot && chunk_index < slot->next_chunk) rolling_hash_drop_locked(slot);
    pthread_mutex_unlock(&g_rolling_hash_mtx);
}

/* Read back the contiguous not-yet-consumed chunk prefix and extend the
 * digest.  I/O and hashing run WITHOUT g_rolling_hash_mtx (a global lock
 * held across pread() of the whole file serialized every concurrent upload
 * behind one disk reader); the mutex is only taken to snapshot the small
 * slot state and to commit the result.  The commit validates that no other
 * thread consumed the slot in the meantime: concurrent note_chunk calls for
 * the same upload would make the digest order undefined, so the slot is
 * dropped and finalize transparently falls back to the full re-read. */
static void rolling_hash_consume(const char *upload_id, const char *path) {
    if (!path || !path[0]) return;
    pthread_mutex_lock(&g_rolling_hash_mtx);
    rolling_hash_slot_t *slot = rolling_hash_find_locked(upload_id);
    if (!slot) {
        pthread_mutex_unlock(&g_rolling_hash_mtx);
        return;
    }
    int start = slot->next_chunk;
    int end = start;
    while (end < slot->data_chunks && slot->received[end] == '1') end++;
    int chunk_size = slot->chunk_size;
    int data_chunks = slot->data_chunks;
    long long total_size = slot->total_size;
    pthread_mutex_unlock(&g_rolling_hash_mtx);
    if (end <= start) return;

    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    unsigned char *buf = (unsigned char *)cwist_alloc(65536);
    if (!buf) { close(fd); return; }
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    long long consumed = 0;
    bool ok = true;
    for (int chunk = start; chunk < end; chunk++) {
        long long offset = (long long)chunk * (long long)chunk_size;
        long long len = total_size - offset;
        if (len > chunk_size) len = chunk_size;
        if (len <= 0) break;
        long long done = 0;
        while (done < len) {
            size_t want = ((size_t)(len - done) > 65536) ? 65536 : (size_t)(len - done);
            ssize_t n = pread(fd, buf, want, (off_t)(offset + done));
            if (n <= 0) { ok = false; break; }
            SHA256_Update(&ctx, buf, (size_t)n);
            done += n;
        }
        if (!ok) break;
        consumed += len;
    }
    cwist_free(buf);
    close(fd);
    if (!ok) return; /* leave the slot untouched; a later call retries */

    pthread_mutex_lock(&g_rolling_hash_mtx);
    slot = rolling_hash_find_locked(upload_id);
    if (slot && slot->next_chunk == start && slot->chunk_size == chunk_size &&
        slot->data_chunks == data_chunks && slot->total_size == total_size && end <= slot->data_chunks) {
        slot->ctx = ctx;
        slot->consumed += consumed;
        slot->next_chunk = end;
    } else if (slot) {
        /* Concurrent consumer advanced the slot, or geometry changed: the
         * digest order is no longer reliable.  Drop it. */
        rolling_hash_drop_locked(slot);
    }
    pthread_mutex_unlock(&g_rolling_hash_mtx);
}

bool tasfa_rolling_hash_note_chunk(const char *upload_id, const char *temp_path,
                                   int chunk_index, int chunk_size, int data_chunks,
                                   long long total_size) {
    if (!upload_id || chunk_index < 0 || chunk_index >= data_chunks || chunk_size <= 0 || total_size <= 0)
        return false;
    bool consume = false;
    pthread_mutex_lock(&g_rolling_hash_mtx);
    rolling_hash_slot_t *slot = rolling_hash_find_locked(upload_id);
    if (slot && (slot->chunk_size != chunk_size || slot->data_chunks != data_chunks || slot->total_size != total_size)) {
        /* Session geometry changed (e.g. re-init after chunk-size renegotiation). */
        rolling_hash_drop_locked(slot);
        slot = NULL;
    }
    if (!slot) {
        for (int i = 0; i < TASFA_ROLLING_HASH_SLOTS; i++) {
            if (!g_rolling_hashes[i].used) { slot = &g_rolling_hashes[i]; break; }
        }
        if (slot) {
            memset(slot, 0, sizeof(*slot));
            slot->received = (char *)calloc((size_t)data_chunks + 1, 1);
            if (!slot->received) {
                memset(slot, 0, sizeof(*slot));
                slot = NULL;
            } else {
                snprintf(slot->upload_id, sizeof(slot->upload_id), "%s", upload_id);
                slot->used = true;
                slot->total_size = total_size;
                slot->chunk_size = chunk_size;
                slot->data_chunks = data_chunks;
                SHA256_Init(&slot->ctx);
            }
        }
    }
    if (slot) {
        if (chunk_index < slot->next_chunk) {
            /* Already fed to the ctx; a rewrite would desync the digest. */
            rolling_hash_drop_locked(slot);
        } else {
            slot->received[chunk_index] = '1';
            consume = true;
        }
    }
    pthread_mutex_unlock(&g_rolling_hash_mtx);
    if (consume) rolling_hash_consume(upload_id, temp_path);
    return true;
}

bool tasfa_rolling_hash_finish(const char *upload_id, const char *path, int chunk_size,
                               int data_chunks, long long total_size, unsigned char out[32]) {
    bool ok = false;
    bool geometry_ok = false;
    pthread_mutex_lock(&g_rolling_hash_mtx);
    rolling_hash_slot_t *slot = rolling_hash_find_locked(upload_id);
    if (slot) {
        geometry_ok = slot->chunk_size == chunk_size && slot->data_chunks == data_chunks &&
                      slot->total_size == total_size;
        if (!geometry_ok) {
            /* One-shot: always release the slot (caller falls back on failure). */
            rolling_hash_drop_locked(slot);
        }
    }
    pthread_mutex_unlock(&g_rolling_hash_mtx);

    if (geometry_ok) rolling_hash_consume(upload_id, path);

    pthread_mutex_lock(&g_rolling_hash_mtx);
    slot = rolling_hash_find_locked(upload_id);
    if (slot) {
        if (slot->consumed == slot->total_size && slot->next_chunk >= slot->data_chunks) {
            SHA256_Final(out, &slot->ctx);
            ok = true;
        }
        /* One-shot: always release the slot (caller falls back on failure). */
        rolling_hash_drop_locked(slot);
    }
    pthread_mutex_unlock(&g_rolling_hash_mtx);
    return ok;
}

int clamp_int(int value, int min_value, int max_value) {
    if (value < min_value) return min_value;
    if (value > max_value) return max_value;
    return value;
}

bool tasfa_media_concurrency_acquire(cwist_http_request *req) {
    bool need_disconnect_check = (req && req->client_fd >= 0);
    pthread_mutex_lock(&g_media_mtx);
    while (g_media_concurrency >= TASFA_MAX_MEDIA_CONCURRENCY) {
        if (need_disconnect_check) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000; /* 100ms */
            if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            int rc = pthread_cond_timedwait(&g_media_cond, &g_media_mtx, &ts);
            if (rc == ETIMEDOUT && !is_client_connected(req)) {
                pthread_mutex_unlock(&g_media_mtx);
                return false;
            }
        } else {
            pthread_cond_wait(&g_media_cond, &g_media_mtx);
        }
    }
    g_media_concurrency++;
    pthread_mutex_unlock(&g_media_mtx);
    return true;
}

void tasfa_media_concurrency_release(void) {
    pthread_mutex_lock(&g_media_mtx);
    if (g_media_concurrency > 0) {
        g_media_concurrency--;
    }
    pthread_cond_signal(&g_media_cond);
    pthread_mutex_unlock(&g_media_mtx);
}
