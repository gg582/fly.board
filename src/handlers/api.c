#define _POSIX_C_SOURCE 200809L
#include "handlers_internal.h"
#include "config/write_policy.h"
#include "../db/db_internal.h"
#include "../db/revision.h"
#include "cwist/board_tree.h"
#include <curl/curl.h>
#include <time.h>
#include <ctype.h>
#include <stdint.h>
#define CWIST_INTERCEPT_MALLOC
#include <cwist/core/mem/intercept.h>

#define TRANSLATION_MAX_REQUEST (100U * 1024U)
#define TRANSLATION_MAX_RESPONSE (256U * 1024U)

typedef struct {
    cwist_sstring *body;
    bool overflow;
} translation_response_buffer;

static size_t translation_write_callback(void *data, size_t size, size_t count, void *userdata) {
    translation_response_buffer *buffer = userdata;
    size_t bytes = size * count;
    if (buffer->body->size + bytes > TRANSLATION_MAX_RESPONSE) {
        buffer->overflow = true;
        return 0;
    }
    cwist_sstring_append_len(buffer->body, data, bytes);
    return bytes;
}

/* 64-bit FNV-1a hash used as the translation cache key. */
static int64_t translation_hash(const char *text) {
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return (int64_t)h;
}

static bool is_invalid_translation_text(const char *text) {
    if (!text || !text[0]) return true;
    if (strstr(text, "MYMEMORY WARNING") != NULL) return true;
    if (strstr(text, "QUERY LENGTH LIMIT") != NULL) return true;
    if (strstr(text, "INVALID LANGUAGE PAIR") != NULL) return true;
    if (strstr(text, "INVALID TARGET LANGUAGE") != NULL) return true;
    if (strstr(text, "INVALID SOURCE LANGUAGE") != NULL) return true;
    if (strstr(text, "NO QUERY SPECIFIED") != NULL) return true;
    if (strstr(text, "PLEASE SELECT") != NULL) return true;
    if (strncmp(text, "INVALID ", 8) == 0) return true;
    return false;
}

static char *translation_cache_get(cwist_db *db, const char *src, const char *tgt, const char *text) {
    if (!db || !text || !text[0]) return NULL;
    const char *sql = "SELECT source_text, translated_text FROM translation_cache WHERE src=? AND tgt=? AND hash=? LIMIT 1";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(fly_db_conn(db), sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;
    sqlite3_bind_text(stmt, 1, src, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, tgt, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, translation_hash(text));
    char *cached = NULL;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *orig = (const char *)sqlite3_column_text(stmt, 0);
        const char *trans = (const char *)sqlite3_column_text(stmt, 1);
        /* guard against the (astronomically unlikely) hash collision and cached error strings */
        if (orig && trans && strcmp(orig, text) == 0 && !is_invalid_translation_text(trans)) {
            cached = strdup(trans);
        }
    }
    sqlite3_finalize(stmt);
    return cached;
}

static void translation_cache_put(cwist_db *db, const char *src, const char *tgt,
                                  const char *text, const char *translated, const char *provider) {
    if (!db || !text || !text[0] || !translated || !translated[0]) return;
    if (strcmp(text, translated) == 0) return; /* untranslated passthrough is not worth caching */
    if (is_invalid_translation_text(translated)) return; /* do not cache error texts */
    const char *sql = "INSERT INTO translation_cache (src, tgt, hash, source_text, translated_text, provider) "
                      "VALUES (?,?,?,?,?,?) ON CONFLICT(src, tgt, hash) DO NOTHING";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(fly_db_conn(db), sql, -1, &stmt, NULL) != SQLITE_OK) return;
    sqlite3_bind_text(stmt, 1, src, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, tgt, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, translation_hash(text));
    sqlite3_bind_text(stmt, 4, text, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, translated, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, provider, -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

static void translation_json_error(cwist_http_response *res, int status, const char *message) {
    cJSON *object = cJSON_CreateObject();
    cJSON_AddBoolToObject(object, "ok", false);
    cJSON_AddStringToObject(object, "error", message);
    char *json = cJSON_PrintUnformatted(object);
    cJSON_Delete(object);
    res->status_code = status;
    cwist_http_header_add(&res->headers, "Content-Type", "application/json; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-store");
    cwist_sstring_assign(res->body, json ? json : "{\"ok\":false}");
    cwist_free(json);
}

static char *translate_text_via_api(CURL *curl, const char *text, const char *source, const char *target) {
    if (!text || !text[0]) return strdup("");
    char *escaped = curl_easy_escape(curl, text, 0);
    if (!escaped) return NULL;

    const char *src = (source && strcmp(source, "auto") != 0 && strlen(source) > 0) ? source : "auto";
    const char *tgt = (target && strlen(target) > 0) ? target : "ko";

    char url[512];
    snprintf(url, sizeof(url),
             "https://translate.googleapis.com/translate_a/single?client=gtx&sl=%s&tl=%s&dt=t",
             src, tgt);

    cwist_sstring *post_fields = cwist_sstring_create();
    cwist_sstring_append(post_fields, "q=");
    cwist_sstring_append(post_fields, escaped);
    curl_free(escaped);

    translation_response_buffer buffer = {cwist_sstring_create(), false};
    struct curl_slist *headers = curl_slist_append(NULL, "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)");
    headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded;charset=utf-8");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_fields->data ? post_fields->data : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)post_fields->size);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 20000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, translation_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);

    CURLcode result = CURLE_OK;
    long status = 0;
    /* Google may answer 429 when the host IP is rate-limited; back off and retry. */
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {
            struct timespec ts = {attempt, 0}; /* 1s, then 2s */
            nanosleep(&ts, NULL);
            buffer.body->size = 0;
            if (buffer.body->data) buffer.body->data[0] = '\0';
            buffer.overflow = false;
        }
        result = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        if (result == CURLE_OK && status != 429) break;
    }
    curl_slist_free_all(headers);
    cwist_sstring_destroy(post_fields);

    if (result != CURLE_OK || buffer.overflow || status < 200 || status >= 300 || buffer.body->size == 0) {
        CWIST_LOG_WARN("Google translate API error: curl_res=%d status=%ld size=%zu overflow=%d",
                       (int)result, status, buffer.body->size, (int)buffer.overflow);
    }

    char *translated = NULL;
    if (result == CURLE_OK && !buffer.overflow && status >= 200 && status < 300 && buffer.body->size > 0) {
        cJSON *root = cJSON_ParseWithLength(buffer.body->data, buffer.body->size);
        if (root && cJSON_IsArray(root)) {
            cJSON *sentences = cJSON_GetArrayItem(root, 0);
            if (sentences && cJSON_IsArray(sentences)) {
                cwist_sstring *comb = cwist_sstring_create();
                int scount = cJSON_GetArraySize(sentences);
                for (int i = 0; i < scount; i++) {
                    cJSON *sent = cJSON_GetArrayItem(sentences, i);
                    if (sent && cJSON_IsArray(sent)) {
                        cJSON *seg = cJSON_GetArrayItem(sent, 0);
                        if (seg && seg->valuestring) {
                            cwist_sstring_append(comb, seg->valuestring);
                        }
                    }
                }
                if (comb->data && comb->data[0] && !is_invalid_translation_text(comb->data)) {
                    translated = strdup(comb->data);
                }
                cwist_sstring_destroy(comb);
            }
            cJSON_Delete(root);
        }
    }
    cwist_sstring_destroy(buffer.body);
    return translated;
}

/* Keyless fallback: MyMemory free API (anonymous quota ~10k chars/day). */
static char *translate_text_via_mymemory(CURL *curl, const char *text, const char *source, const char *target) {
    if (!text || !text[0]) return strdup("");
    if (!source || !source[0] || strcmp(source, "auto") == 0) return NULL; /* langpair is mandatory */

    char *escaped = curl_easy_escape(curl, text, 0);
    if (!escaped) return NULL;

    const char *tgt = (target && target[0]) ? target : "ko";
    cwist_sstring *post_fields = cwist_sstring_create();
    cwist_sstring_append(post_fields, "q=");
    cwist_sstring_append(post_fields, escaped);
    cwist_sstring_append(post_fields, "&langpair=");
    cwist_sstring_append(post_fields, source);
    cwist_sstring_append(post_fields, "%7C");
    cwist_sstring_append(post_fields, tgt);
    curl_free(escaped);

    translation_response_buffer buffer = {cwist_sstring_create(), false};
    struct curl_slist *headers = curl_slist_append(NULL, "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)");
    headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded;charset=utf-8");

    curl_easy_setopt(curl, CURLOPT_URL, "https://api.mymemory.translated.net/get");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_fields->data ? post_fields->data : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)post_fields->size);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 15000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, translation_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);

    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    cwist_sstring_destroy(post_fields);

    char *translated = NULL;
    if (result == CURLE_OK && !buffer.overflow && status >= 200 && status < 300 && buffer.body->size > 0) {
        cJSON *root = cJSON_ParseWithLength(buffer.body->data, buffer.body->size);
        cJSON *data = root ? cJSON_GetObjectItemCaseSensitive(root, "responseData") : NULL;
        cJSON *tt = data ? cJSON_GetObjectItemCaseSensitive(data, "translatedText") : NULL;
        cJSON *rs = root ? cJSON_GetObjectItemCaseSensitive(root, "responseStatus") : NULL;
        /* MyMemory reports failures (bad langpair, quota, limits) as HTTP 200
         * with responseStatus != 200 and the error text stuffed into
         * translatedText - never present those as a translation. */
        bool status_ok = true;
        if (cJSON_IsNumber(rs)) {
            status_ok = ((int)cJSON_GetNumberValue(rs) == 200);
        } else if (cJSON_IsString(rs) && rs->valuestring) {
            status_ok = (atoi(rs->valuestring) == 200);
        }
        if (status_ok && cJSON_IsString(tt) && tt->valuestring && tt->valuestring[0]) {
            if (!is_invalid_translation_text(tt->valuestring)) {
                translated = strdup(tt->valuestring);
            }
        }
        if (root) cJSON_Delete(root);
    } else {
        CWIST_LOG_WARN("MyMemory translate API error: curl_res=%d status=%ld", (int)result, status);
    }
    cwist_sstring_destroy(buffer.body);
    return translated;
}

void handler_api_translate(cwist_http_request *req, cwist_http_response *res) {
    if (!req->body || !req->body->data || req->body->size < 2 || req->body->size > TRANSLATION_MAX_REQUEST) {
        translation_json_error(res, CWIST_HTTP_BAD_REQUEST, "invalid translation request");
        return;
    }

    cJSON *input = cJSON_ParseWithLength(req->body->data, req->body->size);
    if (!input) {
        translation_json_error(res, CWIST_HTTP_BAD_REQUEST, "invalid json");
        return;
    }

    cJSON *source = cJSON_GetObjectItemCaseSensitive(input, "source");
    cJSON *target = cJSON_GetObjectItemCaseSensitive(input, "target");
    cJSON *chunks = cJSON_GetObjectItemCaseSensitive(input, "chunks");
    if (!cJSON_IsString(source) || !cJSON_IsString(target) || !cJSON_IsArray(chunks)) {
        cJSON_Delete(input);
        translation_json_error(res, CWIST_HTTP_BAD_REQUEST, "invalid translation payload");
        return;
    }

    int count = cJSON_GetArraySize(chunks);
    if (count < 1 || count > 64) {
        cJSON_Delete(input);
        translation_json_error(res, CWIST_HTTP_BAD_REQUEST, "invalid chunk count");
        return;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        cJSON_Delete(input);
        translation_json_error(res, CWIST_HTTP_SERVICE_UNAVAILABLE, "curl init failed");
        return;
    }

    cJSON *out_array = cJSON_CreateArray();
    const char *src_str = source->valuestring;
    const char *tgt_str = target->valuestring;
    int success_count = 0;
    bool called_upstream = false;

    for (int i = 0; i < count; i++) {
        cJSON *chunk = cJSON_GetArrayItem(chunks, i);
        if (!chunk || !chunk->valuestring) {
            cJSON_AddItemToArray(out_array, cJSON_CreateString(""));
            continue;
        }
        char *trans = translation_cache_get(req->db, src_str, tgt_str, chunk->valuestring);
        const char *provider = "cache";
        if (!trans) {
            if (called_upstream) {
                /* space out upstream calls to stay under Google's per-IP rate limit */
                struct timespec ts = {0, 100 * 1000 * 1000};
                nanosleep(&ts, NULL);
            }
            called_upstream = true;
            trans = translate_text_via_api(curl, chunk->valuestring, src_str, tgt_str);
            provider = "google";
        }
        if (!trans) {
            trans = translate_text_via_mymemory(curl, chunk->valuestring, src_str, tgt_str);
            provider = "mymemory";
        }
        if (trans) {
            if (strcmp(provider, "cache") != 0) {
                translation_cache_put(req->db, src_str, tgt_str, chunk->valuestring, trans, provider);
            }
            cJSON_AddItemToArray(out_array, cJSON_CreateString(trans));
            free(trans);
            success_count++;
        } else {
            /* Partial failure tolerance: keep the original text rather than failing the whole batch */
            CWIST_LOG_WARN("Translation failed for chunk %d/%d (src=%s tgt=%s), falling back to original",
                           i + 1, count, src_str, tgt_str);
            cJSON_AddItemToArray(out_array, cJSON_CreateString(chunk->valuestring));
        }
    }

    curl_easy_cleanup(curl);
    cJSON_Delete(input);

    cJSON *resp_obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp_obj, "ok", true);
    cJSON_AddItemToObject(resp_obj, "parts", out_array);
    cJSON_AddNumberToObject(resp_obj, "translated_count", success_count);
    char *json = cJSON_PrintUnformatted(resp_obj);
    cJSON_Delete(resp_obj);

    cwist_http_header_add(&res->headers, "Content-Type", "application/json; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-store");
    cwist_sstring_assign(res->body, json ? json : "{\"ok\":true,\"parts\":[]}");
    if (json) cwist_free(json);
}

void handler_api_preview(cwist_http_request *req, cwist_http_response *res) {
    cwist_sstring *html = render_markdown_to_html(req->body->data);
    if (html) {
        cwist_http_header_add(&res->headers, "Content-Type", "text/html; charset=utf-8");
        cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
        cwist_sstring *wrapped = cwist_sstring_create();
        cwist_sstring_append(wrapped, "<div class='markdown-body'>");
        cwist_sstring_append_sstring(wrapped, html);
        cwist_sstring_append(wrapped, "</div>");
        cwist_sstring_assign(res->body, wrapped->data);
        cwist_sstring_destroy(wrapped);
        cwist_sstring_destroy(html);
    } else {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "render error");
    }
}

void handler_api_upload(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    /* Editor attachments belong to a post, so they follow the post scope. */
    if (!write_policy_can_post(role)) {
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"posting not allowed\"}");
        return;
    }
    const char *ctype = cwist_http_header_get(req->headers, "Content-Type");
    if (!ctype || !strstr(ctype, "multipart/form-data")) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"multipart required\"}");
        return;
    }
    const char *bnd = strstr(ctype, "boundary=");
    if (!bnd) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"boundary missing\"}");
        return;
    }
    bnd += 9;
    if (*bnd == '\"') bnd++;
    size_t bnd_len = strcspn(bnd, "\"\r\n; ");
    char *boundary = (char *)cwist_alloc(bnd_len + 1);
    memcpy(boundary, bnd, bnd_len);
    boundary[bnd_len] = '\0';
    FLY_LOG_DEBUG("[UPLOAD] body size=%zu first_bytes=%.80s", req->body->size, req->body->data ? req->body->data : "(null)");
    form_field_t *fields = multipart_parse(req->body->data, req->body->size, boundary);
    cwist_free(boundary);
    form_field_t *f = form_find(fields, "file");
    const char *post_id_str = cwist_query_map_get(req->query_params, "post_id");
    int post_id = post_id_str ? atoi(post_id_str) : 0;
    int media_quality_score = media_quality_score_from_link(
        cwist_query_map_get(req->query_params, "media_quality_score"),
        cwist_query_map_get(req->query_params, "link_effective_type"),
        cwist_query_map_get(req->query_params, "link_downlink_mbps"),
        cwist_query_map_get(req->query_params, "link_rtt_ms"),
        cwist_query_map_get(req->query_params, "link_retry_events"),
        cwist_query_map_get(req->query_params, "link_timeout_events"),
        cwist_query_map_get(req->query_params, "link_save_data")
    );

    upload_result_t result = {0};
    bool ok = process_file_upload(req->db, f, uid, post_id, media_quality_score, &result);

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", ok);
    if (ok) {
        cJSON_AddNumberToObject(obj, "file_id", result.file_id);
        cJSON_AddStringToObject(obj, "filename", result.filename);
        cJSON_AddStringToObject(obj, "mime_type", result.mime_type);
        cJSON_AddStringToObject(obj, "url", result.url);
        cJSON_AddStringToObject(obj, "blob_url", result.url);
        cJSON_AddStringToObject(obj, "html", result.html);
        cJSON_AddNumberToObject(obj, "size", (double)result.file_size);
        CWIST_LOG_INFO("API upload success: uid=%d post_id=%d filename='%s' size=%zu mime=%s", uid, post_id, result.filename, result.file_size, result.mime_type);
    } else {
        cJSON_AddStringToObject(obj, "error", result.error);
        CWIST_LOG_WARN("API upload failed: %s uid=%d", result.error, uid);
    }
    multipart_free(fields);
    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
    cwist_sstring_assign(res->body, json ? json : "{}");
    if (json) cwist_free(json);
}

/* POST /api/autosave - server-side draft autosave from the markdown editor.
 * First save creates a draft row owned by the caller; later saves update it.
 * Only draft posts can be updated: a published/scheduled post is never
 * touched, so a stray autosave cannot corrupt live content. Login required;
 * guests keep the localStorage-only draft. */
void handler_api_autosave_post(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
    if (uid <= 0) {
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"login required\"}");
        return;
    }
    cwist_query_map *kv = cwist_query_map_create();
    if (!kv || !req->body || !req->body->data) {
        if (kv) cwist_query_map_destroy(kv);
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"bad request\"}");
        return;
    }
    cwist_query_map_parse(kv, req->body->data);
    int draft_id = atoi(cwist_query_map_get(kv, "draft_id") ? cwist_query_map_get(kv, "draft_id") : "0");
    int board_id = atoi(cwist_query_map_get(kv, "board_id") ? cwist_query_map_get(kv, "board_id") : "0");
    const char *title = cwist_query_map_get(kv, "title");
    const char *content = cwist_query_map_get(kv, "content");
    const char *summary = cwist_query_map_get(kv, "summary");
    const char *tags = cwist_query_map_get(kv, "tags");
    if (!title) title = "";
    if (!content) content = "";
    if (!summary) summary = "";

    int id = 0;
    if (draft_id > 0) {
        cJSON *post = db_post_get_by_id(req->db, draft_id);
        if (!post || !is_author_or_admin(post, uid, role) ||
            strcmp(json_string_or_empty(post, "status"), "draft") != 0) {
            if (post) cJSON_Delete(post);
            cwist_query_map_destroy(kv);
            res->status_code = CWIST_HTTP_NOT_FOUND;
            cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"draft not found\"}");
            return;
        }
        if (board_id <= 0) board_id = json_int(post, "board_id", 0);
        const char *eff_title = title[0] ? title : "Untitled";
        bool ok = db_post_update(req->db, draft_id, board_id, eff_title, content, summary,
                                 json_string_or_empty(post, "pqc_signature"),
                                 json_int(post, "is_notice", 0), json_int(post, "is_secret", 0),
                                 json_string_or_empty(post, "category"), NULL, NULL);
        if (ok) {
            char *sl = generate_slug(eff_title);
            if (sl) {
                db_post_refresh_auto_slug(req->db, draft_id, sl, NULL);
                cwist_free(sl);
            }
            if (tags) db_tag_set_for_post(req->db, draft_id, tags);
        }
        id = ok ? draft_id : 0;
        cJSON_Delete(post);
    } else {
        if (board_id <= 0) {
            cwist_query_map_destroy(kv);
            res->status_code = CWIST_HTTP_BAD_REQUEST;
            cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"board required\"}");
            return;
        }
        const char *eff_title = title[0] ? title : "Untitled";
        char *sl = generate_slug(eff_title);
        char *slug = NULL;
        id = db_post_create_with_auto_slug(req->db, board_id, uid,
                                           eff_title, sl ? sl : "post",
                                           content, summary, NULL, 0, 0, "", "draft", NULL, &slug);
        if (sl) cwist_free(sl);
        if (id > 0 && tags) db_tag_set_for_post(req->db, id, tags);
        if (slug) cwist_free(slug);
    }
    cwist_query_map_destroy(kv);
    if (id <= 0) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"save failed\"}");
        return;
    }
    char json[64];
    snprintf(json, sizeof(json), "{\"ok\":true,\"id\":%d}", id);
    cwist_sstring_assign(res->body, json);
}

/* GET /api/revisions?post_id=N - revision list for the editor page.
 * Author or admin only; the list carries no content. */
void handler_api_revisions_get(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
    int post_id = atoi(cwist_query_map_get(req->query_params, "post_id") ? cwist_query_map_get(req->query_params, "post_id") : "0");
    cJSON *post = post_id > 0 ? db_post_get_by_id(req->db, post_id) : NULL;
    if (!post || !is_author_or_admin(post, uid, role)) {
        if (post) cJSON_Delete(post);
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"not found\"}");
        return;
    }
    cJSON_Delete(post);
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddItemToObject(obj, "revisions", db_revision_list(req->db, post_id, 50));
    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    cwist_sstring_assign(res->body, json ? json : "{}");
    if (json) cwist_free(json);
}

/* GET /api/revision?id=N - one full revision (content included), for the
 * editor's "Load" button. Same author/admin gate as the list. */
void handler_api_revision_get(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
    int rev_id = atoi(cwist_query_map_get(req->query_params, "id") ? cwist_query_map_get(req->query_params, "id") : "0");
    cJSON *rev = rev_id > 0 ? db_revision_get(req->db, rev_id) : NULL;
    if (!rev) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"not found\"}");
        return;
    }
    int post_id = json_int(rev, "post_id", 0);
    cJSON *post = db_post_get_by_id(req->db, post_id);
    bool allowed = post && is_author_or_admin(post, uid, role);
    if (post) cJSON_Delete(post);
    if (!allowed) {
        cJSON_Delete(rev);
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "{\"ok\":false,\"error\":\"not found\"}");
        return;
    }
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddItemToObject(obj, "revision", rev);
    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    cwist_sstring_assign(res->body, json ? json : "{}");
    if (json) cwist_free(json);
}

void handler_api_boards_json(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    bool is_admin = strcmp(role, "admin") == 0;

    cJSON *boards = db_board_list(req->db);
    cJSON *tree = db_board_tree_get_all();
    cJSON *ordered = cJSON_CreateArray();
    append_boards_flat(ordered, boards, tree, 0, 4);

    cJSON *out = cJSON_CreateArray();
    if (ordered && out) {
        int n = cJSON_GetArraySize(ordered);
        for (int i = 0; i < n; i++) {
            cJSON *bo = cJSON_GetArrayItem(ordered, i);
            if (!bo) continue;
            int bid = json_int(bo, "id", 0);
            if (bid <= 0 || !db_board_can_user_access(req->db, bid, uid, is_admin)) continue;
            cJSON *slug = cJSON_GetObjectItem(bo, "slug");
            cJSON *name = cJSON_GetObjectItem(bo, "name");
            if (!slug || !slug->valuestring || !slug->valuestring[0] ||
                !name || !name->valuestring || !name->valuestring[0]) continue;
            cJSON *item = cJSON_CreateObject();
            if (!item) continue;
            cJSON_AddStringToObject(item, "slug", slug->valuestring);
            cJSON_AddStringToObject(item, "name", name->valuestring);
            int depth = json_int(bo, "depth", 0);
            cJSON_AddNumberToObject(item, "depth", depth);
            cJSON *post_count = cJSON_GetObjectItem(bo, "post_count");
            cJSON_AddNumberToObject(item, "post_count", post_count ? post_count->valuedouble : 0);
            cJSON_AddItemToArray(out, item);
        }
    }
    if (tree) cJSON_Delete(tree);
    if (ordered) cJSON_Delete(ordered);

    char *json = out ? cJSON_PrintUnformatted(out) : NULL;
    cwist_http_header_add(&res->headers, "Content-Type", "application/json; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
    cwist_sstring_assign(res->body, json ? json : "[]");

    if (json) cwist_free(json);
    if (out) cJSON_Delete(out);
    if (boards) cJSON_Delete(boards);
}

/* ---- Progressive Themes ---- */
void handler_themes_json(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    char *json = theme_build_all_json();
    cwist_http_header_add(&res->headers, "Content-Type", "application/json; charset=utf-8");
    /* Themes only change when an admin edits settings (which goes through a
     * POST and bumps the BDR cache), so short public caching is safe - and
     * keeps this off the critical path on repeat loads. */
    cwist_http_header_add(&res->headers, "Cache-Control", "public, max-age=60");
    if (json) {
        cwist_sstring_assign(res->body, json);
        cwist_free(json);
    }
}

/* ---- RSS Feed: see blog.c ---- */
static void append_rss_link(cwist_sstring *rss, const char *root, const char *path) {
    if (root && root[0]) {
        cwist_sstring_append(rss, root);
        size_t len = strlen(root);
        if (len > 0 && root[len - 1] == '/' && path[0] == '/') {
            path++;
        }
    }
    cwist_sstring_append(rss, path);
}

/* ---- Sitemap / robots ---- */
static void append_sitemap_url(cwist_sstring *sm, const char *path, const char *lastmod) {
    cwist_sstring_append(sm, "<url>\n<loc>");
    append_rss_link(sm, g_config.root_url, path);
    cwist_sstring_append(sm, "</loc>\n");
    if (lastmod && strlen(lastmod) >= 10) {
        cwist_sstring_append(sm, "<lastmod>");
        cwist_sstring_append_len(sm, lastmod, 10); /* YYYY-MM-DD */
        cwist_sstring_append(sm, "</lastmod>\n");
    }
    cwist_sstring_append(sm, "</url>\n");
}

void handler_sitemap_xml(cwist_http_request *req, cwist_http_response *res) {
    cJSON *posts = db_post_list_search(req->db, 0, NULL, NULL, NULL, 5000, 0);
    cwist_sstring *sm = cwist_sstring_create();
    cwist_sstring_append(sm, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    cwist_sstring_append(sm, "<urlset xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\">\n");

    static const char *const static_paths[] = {"/", "/boards", "/files", "/archive", "/series"};
    for (size_t i = 0; i < sizeof(static_paths) / sizeof(static_paths[0]); i++) {
        if (site_section_path_disabled(static_paths[i])) continue;
        append_sitemap_url(sm, static_paths[i], NULL);
    }

    if (posts) {
        int n = cJSON_GetArraySize(posts);
        for (int i = 0; i < n; i++) {
            cJSON *p = cJSON_GetArrayItem(posts, i);
            cJSON *secret = cJSON_GetObjectItem(p, "is_secret");
            if (secret && secret->valueint) continue;
            cJSON *slug = cJSON_GetObjectItem(p, "slug");
            if (!slug || !slug->valuestring || !slug->valuestring[0]) continue;
            cwist_sstring *path = cwist_sstring_create();
            cwist_sstring_append(path, "/post/");
            cwist_sstring_append_escaped(path, slug->valuestring);
            cJSON *upd = cJSON_GetObjectItem(p, "updated_at");
            cJSON *crt = cJSON_GetObjectItem(p, "created_at");
            const char *lastmod = (upd && upd->valuestring && upd->valuestring[0]) ? upd->valuestring
                                : (crt && crt->valuestring) ? crt->valuestring : NULL;
            append_sitemap_url(sm, path->data, lastmod);
            cwist_sstring_destroy(path);
        }
        cJSON_Delete(posts);
    }
    cJSON *boards = db_board_list(req->db);
    cJSON *board = NULL;
    cJSON_ArrayForEach(board, boards) {
        if (json_int(board, "admin_only", 0) || json_int(board, "read_perm", 0) > 0 ||
            json_int(board, "post_count", 0) <= 0) continue;
        cJSON *slug_item = cJSON_GetObjectItem(board, "slug");
        const char *slug = cJSON_IsString(slug_item) ? slug_item->valuestring : "";
        if (!slug[0]) continue;
        cwist_sstring *path = cwist_sstring_create();
        cwist_sstring_append(path, "/board/");
        cwist_sstring_append_escaped(path, slug);
        append_sitemap_url(sm, path->data, NULL);
        cwist_sstring_destroy(path);
    }
    if (boards) cJSON_Delete(boards);
    cJSON *series = site_section_enabled("series") ? db_series_list(req->db, 0, true) : NULL;
    cJSON *sr = NULL;
    cJSON_ArrayForEach(sr, series) {
        char spath[48];
        snprintf(spath, sizeof(spath), "/series/%d", json_int(sr, "id", 0));
        cJSON *latest = cJSON_GetObjectItem(sr, "latest");
        append_sitemap_url(sm, spath, cJSON_IsString(latest) ? latest->valuestring : NULL);
    }
    if (series) cJSON_Delete(series);
    cwist_sstring_append(sm, "</urlset>");

    cwist_http_header_add(&res->headers, "Content-Type", "application/xml; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "public, max-age=3600");
    cwist_sstring_assign(res->body, sm->data);
    cwist_sstring_destroy(sm);
}

void handler_robots_txt(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring *robots = cwist_sstring_create();
    const char *rlvl = robots_level();
    if (strcmp(rlvl, "block") == 0) {
        cwist_sstring_append(robots, "User-agent: *\nDisallow: /\n");
    } else {
        cwist_sstring_append(robots, "User-agent: *\nAllow: /\n");
        if (strcmp(rlvl, "restrict") == 0) {
            cwist_sstring_append(robots,
                "Disallow: /admin\n"
                "Disallow: /admin/\n"
                "Disallow: /api/\n"
                "Disallow: /login\n"
                "Disallow: /logout\n"
                "Disallow: /register\n"
                "Disallow: /profile\n"
                "Disallow: /notifications\n"
                "Disallow: /notification\n");
        }
        cwist_sstring_append(robots, "Sitemap: ");
        append_rss_link(robots, g_config.root_url, "/sitemap.xml");
        cwist_sstring_append(robots, "\n");
    }

    /* AI/LLM policy: restrict and block both keep known training crawlers
     * out; the difference is only whether /llms.txt itself is served. */
    if (strcmp(llms_level(), "allow") != 0) {
        static const char *const ai_bots[] = {
            "GPTBot", "ChatGPT-User", "OAI-SearchBot", "ClaudeBot",
            "Claude-User", "anthropic-ai", "CCBot", "Google-Extended",
            "PerplexityBot", "Bytespider", "Amazonbot", "meta-externalagent",
            "FacebookBot", "Applebot-Extended", "cohere-ai", "Diffbot",
            "ImagesiftBot", "Omgilibot", "YouBot",
        };
        for (size_t i = 0; i < sizeof(ai_bots) / sizeof(ai_bots[0]); i++) {
            cwist_sstring_append(robots, "User-agent: ");
            cwist_sstring_append(robots, ai_bots[i]);
            cwist_sstring_append(robots, "\nDisallow: /\n");
        }
    }

    cwist_http_header_add(&res->headers, "Content-Type", "text/plain; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "public, max-age=3600");
    cwist_sstring_assign(res->body, robots->data);
    cwist_sstring_destroy(robots);
}

void handler_llms_txt(cwist_http_request *req, cwist_http_response *res) {
    if (strcmp(llms_level(), "block") == 0) {
        res->status_code = 404;
        cwist_http_header_add(&res->headers, "Content-Type", "text/plain; charset=utf-8");
        cwist_sstring_assign(res->body, "Not found\n");
        return;
    }

    /* llmstxt.org convention: H1 name, blockquote summary, then link lists. */
    cwist_sstring *b = cwist_sstring_create();
    cwist_sstring_append(b, "# ");
    cwist_sstring_append(b, g_config.title);
    cwist_sstring_append(b, "\n\n> ");
    cwist_sstring_append(b, g_config.subtitle);
    cwist_sstring_append(b, "\n\n## Site\n\n");
    cwist_sstring_append(b, "- [Home](");
    cwist_sstring_append(b, g_config.root_url);
    cwist_sstring_append(b, ")\n- [Boards](");
    append_rss_link(b, g_config.root_url, "/boards");
    cwist_sstring_append(b, ")\n- [Files](");
    append_rss_link(b, g_config.root_url, "/files");
    cwist_sstring_append(b, ")\n- [Sitemap](");
    append_rss_link(b, g_config.root_url, "/sitemap.xml");
    cwist_sstring_append(b, ")\n");
    if (g_config.use_rss) {
        cwist_sstring_append(b, "- [RSS](");
        append_rss_link(b, g_config.root_url, "/rss.xml");
        cwist_sstring_append(b, ")\n");
    }

    cJSON *posts = db_post_list_search(req->db, 0, NULL, NULL, NULL, 20, 0);
    if (posts) {
        int n = cJSON_GetArraySize(posts);
        bool header_printed = false;
        for (int i = 0; i < n; i++) {
            cJSON *p = cJSON_GetArrayItem(posts, i);
            cJSON *secret = cJSON_GetObjectItem(p, "is_secret");
            if (secret && secret->valueint) continue;
            cJSON *slug = cJSON_GetObjectItem(p, "slug");
            if (!slug || !slug->valuestring || !slug->valuestring[0]) continue;
            cJSON *title = cJSON_GetObjectItem(p, "title");
            const char *title_s = (title && title->valuestring && title->valuestring[0])
                                  ? title->valuestring : slug->valuestring;
            if (!header_printed) {
                cwist_sstring_append(b, "\n## Recent posts\n\n");
                header_printed = true;
            }
            cwist_sstring_append(b, "- [");
            cwist_sstring_append(b, title_s);
            cwist_sstring_append(b, "](");
            append_rss_link(b, g_config.root_url, "/post/");
            cwist_sstring_append(b, slug->valuestring);
            cwist_sstring_append(b, ")\n");
        }
        cJSON_Delete(posts);
    }

    cwist_http_header_add(&res->headers, "Content-Type", "text/markdown; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "public, max-age=3600");
    cwist_sstring_assign(res->body, b->data);
    cwist_sstring_destroy(b);
}

/* ---- My Files ---- */
void handler_api_my_files(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    if (!auth_require_login(req, res, &uid, role, sizeof(role))) return;
    cJSON *files = db_file_list_by_user(req->db, uid, 200);
    char *json = files ? cJSON_PrintUnformatted(files) : NULL;
    cwist_http_header_add(&res->headers, "Content-Type", "application/json; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
    cwist_sstring_assign(res->body, json ? json : "[]");
    if (json) cwist_free(json);
    if (files) cJSON_Delete(files);
}

/* ---- Post vote ---- */
void handler_post_vote(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    bool logged_in = auth_require_login(req, res, &uid, role, sizeof(role));
    if (!logged_in) {
        res->status_code = CWIST_HTTP_OK;
        cwist_sstring_assign(res->body, "");
        uid = 0;
    }
    cwist_query_map *kv = cwist_query_map_create(); cwist_query_map_parse(kv, req->body->data);
    const char *post_id_str = cwist_query_map_get(kv, "post_id");
    const char *vote_type_str = cwist_query_map_get(kv, "vote_type");
    if (!post_id_str || !vote_type_str) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "Missing parameters");
        cwist_query_map_destroy(kv);
        return;
    }
    int post_id = atoi(post_id_str);
    int vote_type = atoi(vote_type_str);
    cJSON *target = db_post_get_by_id(req->db, post_id);
    bool votable = post_is_public(target) && post_lock_viewer_ok(req, target, uid, role);
    char target_slug[256] = {0};
    if (target) {
        cJSON *s = cJSON_GetObjectItem(target, "slug");
        if (cJSON_IsString(s) && s->valuestring) snprintf(target_slug, sizeof(target_slug), "%s", s->valuestring);
        cJSON_Delete(target);
    }
    if (!votable) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not found");
        cwist_query_map_destroy(kv);
        return;
    }
    if (!config_vote_allowed(logged_in, role)) {
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cJSON *err = cJSON_CreateObject();
        cJSON_AddBoolToObject(err, "ok", false);
        cJSON_AddStringToObject(err, "error", strcmp(g_config.vote_only, "admin") == 0
            ? "Only admins can vote" : "Login required to vote");
        char *ejson = cJSON_PrintUnformatted(err);
        cJSON_Delete(err);
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
        cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
        cwist_sstring_assign(res->body, ejson ? ejson : "{}");
        if (ejson) cwist_free(ejson);
        cwist_query_map_destroy(kv);
        return;
    }
    if (logged_in) {
        if (vote_type == 0) {
            db_post_vote_remove(req->db, post_id, uid);
            CWIST_LOG_INFO("Vote removed: post_id=%d uid=%d", post_id, uid);
        } else {
            db_post_vote(req->db, post_id, uid, vote_type);
            CWIST_LOG_INFO("Vote cast: post_id=%d uid=%d vote_type=%d", post_id, uid, vote_type);
        }
    } else {
        if (vote_type != 0) {
            db_post_vote_anon(req->db, post_id, vote_type);
            CWIST_LOG_INFO("Anon vote cast: post_id=%d vote_type=%d", post_id, vote_type);
        }
    }
    if (target_slug[0]) page_cache_invalidate_post(target_slug);
    cJSON *counts = db_post_vote_counts(req->db, post_id);
    int user_vote = logged_in ? db_post_user_vote(req->db, post_id, uid) : 0;
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", true);
    if (counts) {
        cJSON *up = cJSON_GetObjectItem(counts, "up");
        cJSON *down = cJSON_GetObjectItem(counts, "down");
        cJSON_AddNumberToObject(obj, "up", up && up->type == cJSON_Number ? up->valuedouble : 0);
        cJSON_AddNumberToObject(obj, "down", down && down->type == cJSON_Number ? down->valuedouble : 0);
        cJSON_Delete(counts);
    } else {
        cJSON_AddNumberToObject(obj, "up", 0);
        cJSON_AddNumberToObject(obj, "down", 0);
    }
    cJSON_AddNumberToObject(obj, "user_vote", user_vote);
    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
    cwist_sstring_assign(res->body, json ? json : "{}");
    if (json) cwist_free(json);
    cwist_query_map_destroy(kv);
}

/* ---- Prometheus / OpenTelemetry Metrics Endpoint ---- */
void handler_api_metrics(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring *m = cwist_sstring_create();
    int post_count = db_post_count(req->db, 0);

    cwist_sstring_append(m, "# HELP flyboard_posts_total Total number of posts in database.\n");
    cwist_sstring_append(m, "# TYPE flyboard_posts_total counter\n");
    char pbuf[64];
    snprintf(pbuf, sizeof(pbuf), "flyboard_posts_total %d\n\n", post_count);
    cwist_sstring_append(m, pbuf);

    cwist_sstring_append(m, "# HELP flyboard_up_status Operational status of flyboard process.\n");
    cwist_sstring_append(m, "# TYPE flyboard_up_status gauge\n");
    cwist_sstring_append(m, "flyboard_up_status 1\n");

    cwist_http_header_add(&res->headers, "Content-Type", "text/plain; version=0.0.4; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-cache, private");
    cwist_sstring_assign(res->body, m->data);
    cwist_sstring_destroy(m);
}

/* ---- Network Error Logging (NEL) / Reporting API collector ----
 * Browsers POST application/reports+json batches here (the site advertises
 * this endpoint via the Report-To/NEL headers).  Each entry carries the
 * client-side view of a network failure (QUIC/TCP resets, protocol errors)
 * that never reaches our access log.  Logged at ERROR level because the
 * process runs with WARN suppressed in production, and every NEL entry
 * represents a request that failed for a real user. */
#define NEL_MAX_BODY (64 * 1024)
#define NEL_MAX_ENTRIES 32

static const char *nel_str(cJSON *obj, const char *key) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (item && cJSON_IsString(item)) ? item->valuestring : "";
}

void handler_api_reports(cwist_http_request *req, cwist_http_response *res) {
    res->status_code = CWIST_HTTP_NO_CONTENT;
    cwist_sstring_assign(res->body, "");
    cwist_http_header_add(&res->headers, "Content-Length", "0");

    if (!req->body || !req->body->data || req->body->size == 0 || req->body->size > NEL_MAX_BODY) {
        return;
    }

    cJSON *reports = cJSON_ParseWithLength(req->body->data, req->body->size);
    if (!reports) return;

    cJSON *entry = NULL;
    int logged = 0;
    cJSON_ArrayForEach(entry, reports) {
        if (++logged > NEL_MAX_ENTRIES) break;
        cJSON *body = cJSON_GetObjectItemCaseSensitive(entry, "body");
        CWIST_LOG_ERROR("[NEL] type=%s url=%s err=%s protocol=%s phase=%s status=%d method=%s server_ip=%s elapsed=%dms ua=%s",
                       nel_str(entry, "type"),
                       nel_str(entry, "url"),
                       body ? nel_str(body, "type") : "",
                       body ? nel_str(body, "protocol") : "",
                       body ? nel_str(body, "phase") : "",
                       body ? json_int(body, "status_code", 0) : 0,
                       body ? nel_str(body, "method") : "",
                       body ? nel_str(body, "server_ip") : "",
                       body ? json_int(body, "elapsed_time", 0) : 0,
                       nel_str(entry, "user_agent"));
    }
    cJSON_Delete(reports);
}
