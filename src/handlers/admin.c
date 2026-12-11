#define _POSIX_C_SOURCE 200809L
#include "handlers_internal.h"
#include "cwist/board_tree.h"
#include "config/config.h"
#include "config/write_policy.h"
#include "tools/backup.h"
#include "utils/email.h"
#include "utils/moderation_filter.h"
#include "engine/flywire.h"
#include "engine/flywire_status.h"
#include "engine/community.h"
#include "engine/bdr.h"
#include "../db/subscriber.h"
#include <openssl/mem.h>
#define CWIST_INTERCEPT_MALLOC
#include <cwist/core/mem/intercept.h>

void handler_admin_dashboard(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    int uid = 0; char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    char *pp = get_profile_pic(req->db, uid, role);
    const char *msg = cwist_query_map_get(req->query_params, "msg");
    /* Backup target and last run, for the Scheduled Backups section. The
     * secret key and passphrase never leave the server: only whether they
     * are set. */
    backup_settings_t bs;
    bool has_target = backup_settings_load(&bs);
    cJSON *backup = cJSON_CreateObject();
    cJSON_AddStringToObject(backup, "target", has_target ? bs.target : "");
    cJSON_AddBoolToObject(backup, "enabled", has_target && bs.enabled);
    cJSON_AddBoolToObject(backup, "ready", has_target && backup_settings_ready(&bs));
    cJSON_AddStringToObject(backup, "endpoint", bs.endpoint);
    cJSON_AddStringToObject(backup, "region", bs.region);
    cJSON_AddStringToObject(backup, "bucket", bs.bucket);
    cJSON_AddStringToObject(backup, "access_key", bs.access_key);
    cJSON_AddBoolToObject(backup, "has_secret_key", bs.secret_key[0] != '\0');
    cJSON_AddStringToObject(backup, "prefix", bs.prefix);
    cJSON_AddBoolToObject(backup, "use_path_style", bs.use_path_style);
    cJSON_AddStringToObject(backup, "path", bs.path);
    cJSON_AddNumberToObject(backup, "keep", bs.keep);
    cJSON_AddBoolToObject(backup, "has_passphrase", bs.passphrase[0] != '\0');
    OPENSSL_cleanse(&bs, sizeof(bs));
    static const char *const status_keys[] = {"backup_last_at", "backup_last_result", "backup_last_error",
                                              "backup_last_name", "backup_last_size"};
    for (size_t i = 0; i < sizeof(status_keys) / sizeof(status_keys[0]); i++) {
        char value[512] = {0};
        db_site_setting_get(req->db, status_keys[i], value, sizeof(value));
        cJSON_AddStringToObject(backup, status_keys[i] + 7, value); /* drop "backup_" */
    }
    /* FlyWire card: mode/URLs/checkpoint; on a primary also journal stats. */
    cJSON *flywire = cJSON_CreateObject();
    cJSON_AddStringToObject(flywire, "mode", flywire_mode());
    cJSON_AddStringToObject(flywire, "primary_url", flywire_primary_url());
    {
        char seqbuf[32];
        snprintf(seqbuf, sizeof(seqbuf), "%lld", flywire_checkpoint_read());
        cJSON_AddStringToObject(flywire, "local_seq", seqbuf);
    }
    {
        long long jmax = db_sync_journal_max_seq(req->db);
        long long jcount = db_sync_journal_count(req->db);
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", jmax);
        cJSON_AddStringToObject(flywire, "journal_max", buf);
        snprintf(buf, sizeof(buf), "%lld", jcount);
        cJSON_AddStringToObject(flywire, "journal_count", buf);
        cJSON_AddStringToObject(flywire, "token_set", flywire_token()[0] ? "1" : "0");
    }
    /* Every node's health report (own first): replication, missing files,
     * last autoupdate cycle. */
    cJSON_AddItemToObject(flywire, "nodes", flywire_status_nodes_view());
    cwist_sstring *page = render_admin_dashboard(is_dark(req), pp, is_mobile_request(req), msg,
                                                 db_report_count_open(req->db), backup, flywire,
                                                 db_subscriber_list(req->db, 50, 0),
                                                 db_subscriber_count(req->db));
    cJSON_Delete(flywire);
    cJSON_Delete(backup);
    send_html_res(res, page);
    free(pp);
}

static void form_copy(char *dst, size_t size, cwist_query_map *kv, const char *key) {
    const char *v = cwist_query_map_get(kv, key);
    snprintf(dst, size, "%s", v ? v : "");
    /* trim surrounding whitespace */
    size_t n = strlen(dst);
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\t')) dst[--n] = '\0';
    size_t lead = strspn(dst, " \t");
    if (lead) memmove(dst, dst + lead, strlen(dst + lead) + 1);
}

/* Register, update or remove the scheduled-backup target. Blank secret
 * fields keep the stored values, so the form never has to echo them. */
void handler_admin_backup_post(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    cwist_query_map *kv = cwist_query_map_create();
    if (req->body && req->body->data) cwist_query_map_parse(kv, req->body->data);
    const char *action = cwist_query_map_get(kv, "action");
    const char *msg = "backup_error";
    if (action && !strcmp(action, "remove")) {
        if (backup_settings_remove()) msg = "backup_removed";
    } else if (action && !strcmp(action, "run")) {
        backup_settings_t cur;
        bool ready = backup_settings_load(&cur) && backup_settings_ready(&cur);
        OPENSSL_cleanse(&cur, sizeof(cur));
        msg = !ready ? "backup_not_ready" : backup_spawn() ? "backup_started" : "backup_error";
    } else {
        backup_settings_t old, s;
        backup_settings_load(&old);
        memset(&s, 0, sizeof(s));
        form_copy(s.target, sizeof(s.target), kv, "target");
        s.enabled = cwist_query_map_get(kv, "enabled") != NULL;
        form_copy(s.endpoint, sizeof(s.endpoint), kv, "endpoint");
        form_copy(s.region, sizeof(s.region), kv, "region");
        form_copy(s.bucket, sizeof(s.bucket), kv, "bucket");
        form_copy(s.access_key, sizeof(s.access_key), kv, "access_key");
        form_copy(s.secret_key, sizeof(s.secret_key), kv, "secret_key");
        if (!s.secret_key[0]) memcpy(s.secret_key, old.secret_key, sizeof(s.secret_key));
        form_copy(s.prefix, sizeof(s.prefix), kv, "prefix");
        s.use_path_style = cwist_query_map_get(kv, "use_path_style") != NULL;
        form_copy(s.path, sizeof(s.path), kv, "path");
        const char *keep = cwist_query_map_get(kv, "keep");
        s.keep = keep ? atoi(keep) : 14;
        form_copy(s.passphrase, sizeof(s.passphrase), kv, "passphrase");
        if (cwist_query_map_get(kv, "clear_passphrase")) s.passphrase[0] = '\0';
        else if (!s.passphrase[0]) memcpy(s.passphrase, old.passphrase, sizeof(s.passphrase));
        bool valid = (!strcmp(s.target, "s3") || !strcmp(s.target, "dir")) && s.keep >= 1 && s.keep <= 1000 &&
                     (!s.passphrase[0] || strlen(s.passphrase) >= 12) &&
                     (strcmp(s.target, "dir") || s.path[0] == '/') &&
                     (strcmp(s.target, "s3") || !strncmp(s.endpoint, "https://", 8) || !strncmp(s.endpoint, "http://", 7));
        if (valid && backup_settings_save(&s)) msg = backup_settings_ready(&s) ? "backup_saved" : "backup_incomplete";
        else if (!valid) msg = "backup_invalid";
        OPENSSL_cleanse(&old, sizeof(old));
        OPENSSL_cleanse(&s, sizeof(s));
    }
    cwist_query_map_destroy(kv);
    CWIST_LOG_INFO("Backup settings action=%s -> %s", action ? action : "save", msg);
    char url[96];
    snprintf(url, sizeof(url), "/admin/dashboard?msg=%s#backups", msg);
    redirect(res, url);
}

/* Send a test message through the same SMTP path as signup verification
 * mails.  The recipient defaults to FLY_SMTP_FROM so a blank form still
 * proves the pipe works. */
void handler_admin_test_email_post(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    /* Without FLY_SMTP_* the sender falls back to local Postfix on
     * 127.0.0.1:25 (see src/utils/email.c), so always attempt the send. */
    const char *msg = "test_email_failed";
    {
        cwist_query_map *kv = cwist_query_map_create();
        if (req->body && req->body->data) cwist_query_map_parse(kv, req->body->data);
        char to[256];
        form_copy(to, sizeof(to), kv, "email");
        cwist_query_map_destroy(kv);
        if (!to[0]) {
            const char *from = getenv("FLY_SMTP_FROM");
            if (!from || !from[0]) from = getenv("FLY_SMTP_USER");
            snprintf(to, sizeof(to), "%s", from ? from : "");
        }
        if (to[0]) {
            time_t now = time(NULL);
            char body[512];
            snprintf(body, sizeof(body),
                     "This is a test email from fly.board.\n\nSent at: %s", ctime(&now));
            msg = email_send(to, "fly.board test email", body) ? "test_email_sent" : "test_email_failed";
        }
    }
    CWIST_LOG_INFO("Admin test email -> %s", msg);
    redirect(res, "/admin/dashboard?msg=test_email#test-email");
}

/* Remove one newsletter subscriber (id from the admin dashboard list). */
void handler_admin_subscriber_delete_post(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    const char *msg = "subscriber_deleted";
    cwist_query_map *kv = cwist_query_map_create();
    if (kv) {
        if (req->body && req->body->data) cwist_query_map_parse(kv, req->body->data);
        int id = atoi(cwist_query_map_get(kv, "id") ? cwist_query_map_get(kv, "id") : "0");
        cwist_query_map_destroy(kv);
        if (id <= 0 || !db_subscriber_delete(req->db, id)) msg = "subscriber_delete_failed";
    }
    CWIST_LOG_INFO("Admin subscriber delete -> %s", msg);
    redirect(res, "/admin/dashboard?msg=subscriber_deleted#subscribers");
}

void handler_dashboard(cwist_http_request *req, cwist_http_response *res) {
    int uid = 0;
    char role[32] = {0};
    if (!auth_require_login(req, res, &uid, role, sizeof(role))) return;
    if (strcmp(role, "admin") == 0) {
        handler_admin_dashboard(req, res);
    } else {
        redirect(res, "/profile");
    }
}

void handler_admin_write_policy_post(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    cwist_query_map *kv = cwist_query_map_create();
    if (req->body && req->body->data) cwist_query_map_parse(kv, req->body->data);
    write_policy_t policy = write_policy_get();
    const char *post_scope = cwist_query_map_get(kv, "post_scope");
    const char *comment_scope = cwist_query_map_get(kv, "comment_scope");
    bool ok = write_scope_parse(post_scope, &policy.post) &&
              write_scope_parse(comment_scope, &policy.comment);
    /* An unchecked checkbox is simply absent from the form body. */
    policy.require_board = cwist_query_map_get(kv, "require_board") != NULL;
    policy.spam_honeypot = cwist_query_map_get(kv, "spam_honeypot") != NULL;
    const char *limit = cwist_query_map_get(kv, "spam_rate_limit");
    int limit_val = limit && limit[0] ? atoi(limit) : 0;
    if (limit_val < 0 || limit_val > SPAM_RATE_LIMIT_MAX) ok = false;
    else policy.spam_rate_limit = limit_val;
    moderation_filter_policy_t filter = moderation_filter_get();
    filter.enabled = cwist_query_map_get(kv, "moderation_filter_enabled") != NULL;
    filter.case_fold = cwist_query_map_get(kv, "moderation_filter_case_fold") != NULL;
    const char *filter_action = cwist_query_map_get(kv, "moderation_filter_action");
    if (filter_action && strcmp(filter_action, "reject") == 0) filter.action = MODERATION_FILTER_REJECT;
    else if (filter_action && strcmp(filter_action, "pending") == 0) filter.action = MODERATION_FILTER_PENDING;
    else ok = false;
    const char *filter_limit = cwist_query_map_get(kv, "moderation_filter_match_limit");
    int filter_limit_val = filter_limit && filter_limit[0] ? atoi(filter_limit) : 0;
    if (filter_limit_val <= 0 || filter_limit_val > MODERATION_FILTER_MATCH_LIMIT_MAX) ok = false;
    else filter.match_limit = (size_t)filter_limit_val;
    const char *rules = cwist_query_map_get(kv, "moderation_filter_rules");
    if (!rules || strlen(rules) > AHO_MODERATION_RULES_MAX_BYTES) ok = false;
    else snprintf(filter.rules, sizeof(filter.rules), "%s", rules);
    cwist_query_map_destroy(kv);
    if (ok) ok = write_policy_set(req->db, &policy) && moderation_filter_set(req->db, &filter);
    if (ok) {
        int actor_uid = 0;
        char actor_role[32] = {0};
        auth_is_logged_in(req, &actor_uid, actor_role, sizeof(actor_role));
        audit_record(actor_uid, "admin.permission.write_policy", "site", "success", "posting and commenting scopes");
        CWIST_LOG_INFO("Write policy updated: posts=%s comments=%s require_board=%s spam_honeypot=%s spam_rate_limit=%d moderation_filter=%s",
                       write_scope_name(policy.post), write_scope_name(policy.comment),
                       policy.require_board ? "yes" : "no", policy.spam_honeypot ? "yes" : "no",
                       policy.spam_rate_limit, filter.enabled ? "yes" : "no");
        /* Cached pages carry the New Post button and comment forms. This
         * also bumps the shared route BDR; the other workers' page caches
         * miss through the policy generation in their keys. */
        page_cache_invalidate_all();
    } else {
        CWIST_LOG_ERROR("Write policy update failed");
    }
    redirect(res, ok ? "/admin/dashboard?msg=saved" : "/admin/dashboard?msg=error");
}

/* Save the upload MIME allow/deny policy (upload.settings).  The textarea
 * edits the list belonging to the selected mode; the other list is kept. */
void handler_admin_upload_policy_post(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    cwist_query_map *kv = cwist_query_map_create();
    if (req->body && req->body->data) cwist_query_map_parse(kv, req->body->data);
    const char *mode = cwist_query_map_get(kv, "mode");
    const char *list = cwist_query_map_get(kv, "list");
    bool ok = mode && list &&
              (strcmp(mode, UPLOAD_POLICY_MODE_DENY) == 0 || strcmp(mode, UPLOAD_POLICY_MODE_ALLOW) == 0) &&
              strlen(list) < UPLOAD_POLICY_LIST_MAX;
    if (ok) {
        snprintf(g_upload_policy.mode, sizeof(g_upload_policy.mode), "%s", mode);
        if (strcmp(mode, UPLOAD_POLICY_MODE_ALLOW) == 0)
            snprintf(g_upload_policy.allowlist, sizeof(g_upload_policy.allowlist), "%s", list);
        else
            snprintf(g_upload_policy.denylist, sizeof(g_upload_policy.denylist), "%s", list);
        ok = upload_policy_save("upload.settings");
        /* Refresh from disk so this process serves the new policy at once. */
        if (ok) upload_policy_load("upload.settings");
    }
    cwist_query_map_destroy(kv);
    if (ok) {
        int actor_uid = 0;
        char actor_role[32] = {0};
        auth_is_logged_in(req, &actor_uid, actor_role, sizeof(actor_role));
        audit_record(actor_uid, "admin.permission.upload_policy", "site", "success", upload_policy_mode());
    }
    if (ok)
        CWIST_LOG_INFO("Upload policy updated: mode=%s list=%s", upload_policy_mode(), upload_policy_active_list());
    else
        CWIST_LOG_ERROR("Upload policy update failed");
    redirect(res, ok ? "/admin/dashboard?msg=upload_saved#upload-policy"
                     : "/admin/dashboard?msg=upload_error#upload-policy");
}

/* Save the appearance upload chunk size. It lives in layout.settings so the
 * appearance version bump reloads it in every worker and replicas pull it. */
void handler_admin_upload_chunk_post(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    cwist_query_map *kv = cwist_query_map_create();
    if (req->body && req->body->data) cwist_query_map_parse(kv, req->body->data);
    const char *value = cwist_query_map_get(kv, "upload_chunk_kib");
    bool ok = value && layout_value_valid("upload_chunk_kib", value);
    if (ok) {
        int previous = g_layout_settings.upload_chunk_kib;
        g_layout_settings.upload_chunk_kib = atoi(value);
        ok = layout_settings_save("layout.settings");
        if (ok) {
            int uid = 0;
            char role[32] = {0};
            auth_is_logged_in(req, &uid, role, sizeof(role));
            audit_record(uid, "admin.upload.chunk_size", "site", "success", value);
            page_cache_invalidate_all();
            engine_bdr_bump_appearance();
            CWIST_LOG_INFO("Upload chunk size set to %d KiB", g_layout_settings.upload_chunk_kib);
        } else {
            g_layout_settings.upload_chunk_kib = previous;
            CWIST_LOG_ERROR("Upload chunk size update failed");
        }
    }
    cwist_query_map_destroy(kv);
    redirect(res, ok ? "/admin/dashboard?msg=chunk_saved#upload-chunk"
                     : "/admin/dashboard?msg=chunk_error#upload-chunk");
}

void handler_admin_users(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    int uid = 0; char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    cJSON *users = db_user_list(req->db);
    char *pp = get_profile_pic(req->db, uid, role);
    const char *msg = cwist_query_map_get(req->query_params, "msg");
    cwist_sstring *page = render_user_admin(users, is_dark(req), pp, is_mobile_request(req), msg);
    if (users) cJSON_Delete(users);
    send_html_res(res, page);
    free(pp);
}

void handler_admin_user_local_admin_post(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    int actor_uid = 0;
    char actor_role[32] = {0};
    auth_is_logged_in(req, &actor_uid, actor_role, sizeof(actor_role));
    cwist_query_map *kv = cwist_query_map_create();
    if (!kv || !req->body || !req->body->data) {
        if (kv) cwist_query_map_destroy(kv);
        redirect(res, "/admin/users?msg=local_error#local-admin");
        return;
    }
    cwist_query_map_parse(kv, req->body->data);
    const char *action = cwist_query_map_get(kv, "action");
    const char *id_str = cwist_query_map_get(kv, "id");
    int target_uid = id_str ? atoi(id_str) : 0;
    bool transfer = action && strcmp(action, "transfer") == 0;
    bool valid_action = transfer || (action && strcmp(action, "disable") == 0);
    int source_uid = auth_site_admin_uid();
    cJSON *source = db_user_get_by_id(req->db, source_uid);
    bool already_disabled = source && json_int(source, "active", 1) == 0;
    if (source) cJSON_Delete(source);

    const char *msg = "local_error";
    if (already_disabled) {
        msg = "local_already_disabled";
    } else if (valid_action && db_user_disable_site_admin(req->db, source_uid, target_uid, transfer)) {
        msg = transfer ? "local_transferred" : "local_disabled";
        char target[64];
        char detail[96];
        snprintf(target, sizeof(target), "user:%d", source_uid);
        snprintf(detail, sizeof(detail), "remaining_admin_id=%d transfer=%d", target_uid, transfer ? 1 : 0);
        audit_record(actor_uid, "admin.user.local_admin", target, "disabled", detail);
        page_cache_invalidate_all();
        CWIST_LOG_INFO("Local Admin disabled: source_uid=%d target_uid=%d transfer=%d actor_uid=%d",
                       source_uid, target_uid, transfer ? 1 : 0, actor_uid);
    } else {
        CWIST_LOG_WARN("Local Admin change refused/failed: source_uid=%d target_uid=%d action=%s",
                       source_uid, target_uid, action ? action : "missing");
    }
    cwist_query_map_destroy(kv);
    char url[128];
    snprintf(url, sizeof(url), "/admin/users?msg=%s#local-admin", msg);
    redirect(res, url);
}

void handler_admin_user_role(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    int actor_uid = 0;
    char actor_role[32] = {0};
    auth_is_logged_in(req, &actor_uid, actor_role, sizeof(actor_role));
    cwist_query_map *kv = cwist_query_map_create(); cwist_query_map_parse(kv, req->body->data);
    const char *id_str = cwist_query_map_get(kv, "id");
    const char *role = cwist_query_map_get(kv, "role");
    const char *active = community_roles_enabled() ? cwist_query_map_get(kv, "active") : NULL;
    int target_uid = id_str ? atoi(id_str) : 0;
    if (active) {
        cJSON *target = target_uid > 0 ? db_user_get_by_id(req->db, target_uid) : NULL;
        const char *target_role = json_string_or_empty(target, "role");
        bool valid = active[0] && active[1] == '\0' && (active[0] == '0' || active[0] == '1');
        if (!target || auth_is_site_admin(target_uid) || strcmp(target_role, "admin") == 0) {
            CWIST_LOG_WARN("User status update refused: uid=%d is missing or an admin", target_uid);
        } else if (valid && community_user_set_active(req->db, target_uid, active[0] == '1')) {
            char target[64];
            snprintf(target, sizeof(target), "user:%d", target_uid);
            audit_record(actor_uid, "admin.user.active", target, active[0] == '1' ? "enabled" : "disabled", "account status");
            CWIST_LOG_INFO("User status updated: uid=%d active=%s", target_uid, active);
        } else {
            CWIST_LOG_ERROR("User status update failed: uid=%d active='%s'", target_uid, active);
        }
        if (target) cJSON_Delete(target);
    } else if (id_str && role) {
        bool valid_role = !community_roles_enabled() || strcmp(role, "user") == 0 ||
                          strcmp(role, "moderator") == 0 || strcmp(role, "admin") == 0;
        if (auth_is_site_admin(target_uid)) {
            CWIST_LOG_WARN("User role update refused: uid=%d is the admin.settings account", target_uid);
        } else if (target_uid > 0 && valid_role && db_user_update_role(req->db, target_uid, role)) {
            char target[64];
            snprintf(target, sizeof(target), "user:%d", target_uid);
            audit_record(actor_uid, "admin.user.role", target, "success", role);
            CWIST_LOG_INFO("User role updated: uid=%d role='%s'", target_uid, role);
            page_cache_invalidate_all();
        } else {
            CWIST_LOG_ERROR("User role update failed: uid=%d role='%s'", target_uid, role);
        }
    } else {
        CWIST_LOG_WARN("User role update failed: missing fields");
    }
    cwist_query_map_destroy(kv);
    const char *referer = cwist_http_header_get(req->headers, "Referer");
    redirect_referer_safe(res, referer, "/admin/users");
}

/* Lockout recovery: clear a user's TOTP secret, enabled flag, and recovery
 * codes so they can sign in with the password alone and set 2FA up again. */
void handler_admin_user_totp_reset_post(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    cwist_query_map *kv = cwist_query_map_create();
    if (!kv) { redirect(res, "/admin/users"); return; }
    cwist_query_map_parse(kv, req->body->data);
    int target_uid = atoi(cwist_query_map_get(kv, "id") ? cwist_query_map_get(kv, "id") : "0");
    cwist_query_map_destroy(kv);
    if (target_uid > 0 && !auth_is_site_admin(target_uid) &&
        db_user_update_totp(req->db, target_uid, "", false) &&
        db_user_update_totp_recovery(req->db, target_uid, "")) {
        CWIST_LOG_INFO("Admin reset TOTP: uid=%d", target_uid);
    } else {
        CWIST_LOG_WARN("Admin TOTP reset refused/failed: uid=%d", target_uid);
    }
    const char *referer = cwist_http_header_get(req->headers, "Referer");
    redirect_referer_safe(res, referer, "/admin/users");
}

void handler_admin_files_drop(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    int count = db_file_drop_all(req->db);
    CWIST_LOG_INFO("Admin dropped all files: count=%d", count);
    page_cache_invalidate_all();
    const char *referer = cwist_http_header_get(req->headers, "Referer");
    redirect_referer_safe(res, referer, "/files");
}

void handler_admin_boards_get(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    int uid = 0; char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    char *pp = get_profile_pic(req->db, uid, role);
    cJSON *boards = db_board_list(req->db);
    cJSON *tree = db_board_tree_get_all();
    cJSON *ordered = cJSON_CreateArray();
    append_boards_flat(ordered, boards, tree, 0, 4);
    cwist_sstring *page = render_admin_boards(ordered, tree, is_dark(req), pp, is_mobile_request(req));
    if (ordered) cJSON_Delete(ordered);
    if (boards) cJSON_Delete(boards);
    if (tree) cJSON_Delete(tree);
    send_html_res(res, page);
    free(pp);
}

/* ---- API ---- */

static const char *attachments_view(const char *v) {
    static const char *const views[] = {"unused", "attached", "orphan", "embedded", "repository", "all"};
    for (size_t i = 0; v && i < sizeof(views) / sizeof(views[0]); i++)
        if (strcmp(v, views[i]) == 0) return views[i];
    return "unused";
}

void handler_admin_attachments_get(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    cJSON *files = db_file_list_admin(req->db);
    char *pp = get_profile_pic(req->db, uid, role);
    cwist_sstring *page = render_admin_attachments(files, attachments_view(cwist_query_map_get(req->query_params, "view")),
                                                   cwist_query_map_get(req->query_params, "msg"),
                                                   is_dark(req), pp, is_mobile_request(req));
    if (files) cJSON_Delete(files);
    free(pp);
    cwist_http_header_add(&res->headers, "Cache-Control", "no-store, private");
    send_html_res(res, page);
}

typedef struct {
    int ids[512];
    int count;
} attachment_selection;

/* Selected files arrive as f<id>=1 (one field per checkbox). */
static void collect_attachment_id(const char *key, const char *value, void *ctx) {
    attachment_selection *sel = (attachment_selection *)ctx;
    (void)value;
    if (!key || key[0] != 'f' || !key[1]) return;
    for (const char *p = key + 1; *p; p++)
        if (*p < '0' || *p > '9') return;
    int id = atoi(key + 1);
    if (id > 0 && sel->count < (int)(sizeof(sel->ids) / sizeof(sel->ids[0]))) sel->ids[sel->count++] = id;
}

void handler_admin_attachments_delete_post(cwist_http_request *req, cwist_http_response *res) {
    if (!auth_require_admin(req, res)) return;
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    cwist_query_map *kv = cwist_query_map_create();
    if (req->body && req->body->data) cwist_query_map_parse(kv, req->body->data);
    const char *view = attachments_view(cwist_query_map_get(kv, "view"));
    attachment_selection sel = {0};
    cwist_query_map_foreach(kv, collect_attachment_id, &sel);
    int deleted = 0, failed = 0;
    for (int i = 0; i < sel.count; i++) {
        cJSON *f = db_file_get(req->db, sel.ids[i]);
        if (!f) continue; /* already gone */
        if (file_delete_record(req->db, f, uid)) deleted++;
        else failed++;
        cJSON_Delete(f);
    }
    if (deleted > 0) page_cache_invalidate_all();
    CWIST_LOG_INFO("Admin attachments delete: %d selected, %d deleted, %d failed by uid=%d",
                   sel.count, deleted, failed, uid);
    cwist_query_map_destroy(kv);
    char url[96];
    if (sel.count == 0) snprintf(url, sizeof(url), "/admin/attachments?view=%s&msg=none", view);
    else if (failed > 0) snprintf(url, sizeof(url), "/admin/attachments?view=%s&msg=partial-%d", view, deleted);
    else snprintf(url, sizeof(url), "/admin/attachments?view=%s&msg=deleted-%d", view, deleted);
    redirect(res, url);
}
