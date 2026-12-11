#define _POSIX_C_SOURCE 200809L
#include "render.h"
#include "render_internal.h"
#include "config/write_policy.h"
#include "config/config.h"
#include "utils/moderation_filter.h"
#include "engine/community.h"
#include "auth/auth.h"
#include "db/db.h"
#include <cwist/core/sstring/sstring.h>
#include <stdio.h>
#include <string.h>

static void append_local_admin_panel(cwist_sstring *b, cJSON *users, const char *msg) {
    if (msg && msg[0]) {
        const char *text = strcmp(msg, "local_transferred") == 0 ? "Local Admin content was transferred and its password login is disabled."
                         : strcmp(msg, "local_disabled") == 0 ? "Local Admin password login is disabled."
                         : strcmp(msg, "local_already_disabled") == 0 ? "Local Admin is already disabled."
                         : "Local Admin was not changed. Choose another active administrator with 2FA enabled.";
        cwist_sstring_append(b, "<div class='alert'>");
        cwist_sstring_append_escaped(b, text);
        cwist_sstring_append(b, "</div>");
    }
    cJSON *local = NULL;
    int eligible = 0;
    cJSON *u = NULL;
    cJSON_ArrayForEach(u, users) {
        int id = json_int(u, "id", 0);
        if (auth_is_site_admin(id)) local = u;
        if (!auth_is_site_admin(id) && json_int(u, "active", 1) == 1 &&
            json_int(u, "ghosted", 0) == 0 && strcmp(json_string_or_empty(u, "role"), "admin") == 0 &&
            json_int(u, "totp_enabled", 0) == 1) {
            eligible++;
        }
    }
    if (!local) return;
    bool active = json_int(local, "active", 1) == 1;
    cwist_sstring_append(b, "<section class='card' id='local-admin'><h2 style='margin-top:0'>Local Admin</h2>");
    cwist_sstring_append(b, "<p class='board-card-desc'>The account from admin.settings. Its account settings support TOTP setup and recovery codes.</p>");
    if (!active) {
        cwist_sstring_append(b, "<p><span class='tag'>disabled</span> The admin.settings password can no longer sign in. Restarting the server does not reactivate this account.</p></section>");
        return;
    }
    cwist_sstring_append(b, "<p><span class='tag'>active</span> Choose another active administrator with 2FA enabled before disabling this account.</p>");
    if (eligible == 0) {
        cwist_sstring_append(b, "<p>No eligible target administrator exists. Promote another account and enable its 2FA first.</p></section>");
        return;
    }
    cwist_sstring_append(b, "<form action='/admin/user/local-admin' method='post' data-confirm='Apply the selected Local Admin operation? The current Local Admin sessions will be revoked.'>");
    cwist_sstring_append(b, "<label for='local-admin-target'>Remaining administrator</label><br><select id='local-admin-target' name='id' required>");
    cJSON_ArrayForEach(u, users) {
        int id = json_int(u, "id", 0);
        if (auth_is_site_admin(id) || json_int(u, "active", 1) != 1 ||
            json_int(u, "ghosted", 0) != 0 || strcmp(json_string_or_empty(u, "role"), "admin") != 0 ||
            json_int(u, "totp_enabled", 0) != 1) continue;
        char id_buf[32];
        snprintf(id_buf, sizeof(id_buf), "<option value='%d'>", id);
        cwist_sstring_append(b, id_buf);
        cwist_sstring_append_escaped(b, json_string_or_empty(u, "username"));
        cwist_sstring_append(b, "</option>");
    }
    cwist_sstring_append(b, "</select><div style='display:flex;gap:8px;flex-wrap:wrap;margin-top:12px'>");
    cwist_sstring_append(b, "<button type='submit' name='action' value='transfer' class='btn'>Transfer content and disable</button>");
    cwist_sstring_append(b, "<button type='submit' name='action' value='disable' class='btn btn-outline'>Disable without transferring content</button>");
    cwist_sstring_append(b, "</div></form></section>");
}

cwist_sstring *render_user_admin(cJSON *users, bool dark, const char *profile_pic, bool is_mobile, const char *msg) {
    cwist_sstring *b = cwist_sstring_create();
    cwist_sstring_assign(b, "<div class='hero'><h1>User Admin</h1></div>");
    append_local_admin_panel(b, users, msg);
    cwist_sstring_append(b, "<div class='card admin-user-card'><div class='table-scroll'><table class='admin-user-table' style='width:100%;border-collapse:collapse'>");
    cwist_sstring_append(b, "<thead><tr><th style='text-align:left;padding:8px'>User</th><th style='text-align:left;padding:8px'>Email</th><th class='admin-role-col' style='text-align:left;padding:8px'>Role</th><th class='admin-action-col' style='text-align:left;padding:8px'>Action</th></tr></thead><tbody>");
    cJSON *u = NULL;
    cJSON_ArrayForEach(u, users) {
        int id = json_int(u, "id", 0);
        bool local = auth_is_site_admin(id);
        bool active = json_int(u, "active", 1) == 1;
        const char *role = json_string_or_empty(u, "role");
        char uid_buf[32];
        snprintf(uid_buf, sizeof(uid_buf), "%d", id);
        cwist_sstring_append(b, "<tr><td style='padding:8px'>");
        cwist_sstring_append_escaped(b, json_string_or_empty(u, "username"));
        if (local) cwist_sstring_append(b, " <span class='tag'>Local Admin</span>");
        if (!active) cwist_sstring_append(b, " <span class='tag'>suspended</span>");
        cwist_sstring_append(b, "</td><td style='padding:8px'>");
        cwist_sstring_append_escaped(b, json_string_or_empty(u, "email"));
        cwist_sstring_append(b, "</td><td class='admin-role-cell' style='padding:8px'>");
        cwist_sstring_append_escaped(b, role);
        cwist_sstring_append(b, "</td><td class='admin-action-cell' style='padding:8px'>");
        if (!local) {
            cwist_sstring_append(b, "<form class='admin-role-form' action='/admin/user/role' method='post'><input type='hidden' name='id' value='");
            cwist_sstring_append(b, uid_buf);
            cwist_sstring_append(b, "'>");
            if (!community_roles_enabled()) {
                cwist_sstring_append(b, "<select class='admin-role-select' name='role'><option value='user'>user</option><option value='admin'>admin</option></select>");
            } else {
                static const char *const roles[] = {"user", "moderator", "admin"};
                cwist_sstring_append(b, "<select class='admin-role-select' name='role'>");
                for (size_t r = 0; r < sizeof(roles) / sizeof(roles[0]); r++) {
                    cwist_sstring_append(b, "<option value='");
                    cwist_sstring_append(b, roles[r]);
                    cwist_sstring_append(b, strcmp(role, roles[r]) == 0 ? "' selected>" : "'>");
                    cwist_sstring_append(b, roles[r]);
                    cwist_sstring_append(b, "</option>");
                }
                cwist_sstring_append(b, "</select>");
            }
            cwist_sstring_append(b, "<button type='submit' class='btn' style='font-size:12px;padding:4px 10px;margin-left:6px'>Set</button></form>");
        }
        if (community_roles_enabled() && !local && strcmp(role, "admin") != 0) {
            cwist_sstring_append(b, " <form action='/admin/user/role' method='post' style='display:inline'><input type='hidden' name='id' value='");
            cwist_sstring_append(b, uid_buf);
            cwist_sstring_append(b, "'><input type='hidden' name='active' value='");
            cwist_sstring_append(b, active ? "0" : "1");
            cwist_sstring_append(b, "'><button type='submit' class='btn btn-outline' style='font-size:12px;padding:4px 10px'>");
            cwist_sstring_append(b, active ? "Suspend" : "Restore");
            cwist_sstring_append(b, "</button></form>");
        }
        cwist_sstring_append(b, " <a href='/account/settings?id=");
        cwist_sstring_append(b, uid_buf);
        cwist_sstring_append(b, "' class='btn btn-outline' style='font-size:12px;padding:4px 10px;text-decoration:none'>Edit</a>");
        if (json_int(u, "totp_enabled", 0) == 1) {
            cwist_sstring_append(b, " <span class='tag' style='font-size:11px;padding:3px 8px'>2FA</span>");
            if (!local) {
                cwist_sstring_append(b, " <form class='admin-totp-reset-form' action='/admin/user/totp-reset' method='post' style='display:inline'><input type='hidden' name='id' value='");
                cwist_sstring_append(b, uid_buf);
                cwist_sstring_append(b, "'><button type='submit' class='btn btn-outline' style='font-size:12px;padding:4px 10px' data-confirm='Reset two-factor for this user? They can sign in with their password alone.'>Reset 2FA</button></form>");
            }
        }
        if (!local && json_int(u, "ghosted", 0) == 0) {
            cwist_sstring_append(b, " <form action='/admin/user/reset-link' method='post' style='display:inline'><input type='hidden' name='id' value='");
            cwist_sstring_append(b, uid_buf);
            cwist_sstring_append(b, "'><button type='submit' class='btn btn-outline' style='font-size:12px;padding:4px 10px' data-confirm='Create a one-time password reset link for this user? Their current password keeps working until the link is used.'>Reset password</button></form>");
            cwist_sstring_append(b, " <form class='admin-delete-form' action='/unregister' method='post' style='display:inline'><input type='hidden' name='id' value='");
            cwist_sstring_append(b, uid_buf);
            cwist_sstring_append(b, "'><button type='submit' class='btn btn-outline' style='font-size:12px;padding:4px 10px' data-confirm='Delete?'>Delete</button></form>");
        }
        cwist_sstring_append(b, "</td></tr>");
    }
    cwist_sstring_append(b, "</tbody></table></div></div>");
    cwist_sstring_append(b, "<div class='card' style='margin-top:20px'><h3 style='margin-top:0'>File Admin</h3>");
    cwist_sstring_append(b, "<form action='/admin/files/drop' method='post' data-confirm='Drop ALL files? This cannot be undone.'>");
    cwist_sstring_append(b, "<button type='submit' class='btn btn-outline' style='color:#c00;border-color:#c00'>Drop All Files</button></form></div>");
    cwist_sstring *page = render_page("User Admin", b->data, dark, "admin", profile_pic, is_mobile);
    cwist_sstring_destroy(b);
    return page;
}

static void append_scope_select(cwist_sstring *b, const char *name, write_scope_t current) {
    static const struct { write_scope_t scope; const char *label; } options[] = {
        {WRITE_SCOPE_GUEST, "Guest: anyone, no account needed"},
        {WRITE_SCOPE_MEMBER, "Member: registered members and admins"},
        {WRITE_SCOPE_ADMIN, "Admin: admins only"},
    };
    cwist_sstring_append(b, "<select name='");
    cwist_sstring_append(b, name);
    cwist_sstring_append(b, "'>");
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        cwist_sstring_append(b, "<option value='");
        cwist_sstring_append(b, write_scope_name(options[i].scope));
        cwist_sstring_append(b, options[i].scope == current ? "' selected>" : "'>");
        cwist_sstring_append(b, options[i].label);
        cwist_sstring_append(b, "</option>");
    }
    cwist_sstring_append(b, "</select>");
}

static void append_write_policy_section(cwist_sstring *b, const char *msg) {
    write_policy_t policy = write_policy_get();
    cwist_sstring_append(b, "<section class='board-line fade-in' style='animation-delay:0.15s'><div class='board-line-head'><h2 class='board-line-title'>Write Policy</h2></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Pick the lowest tier (Guest, Member, Admin) that may write posts and comments, and whether every post needs a board.</p>");
    if (msg && strcmp(msg, "saved") == 0) {
        cwist_sstring_append(b, "<div class='alert'>Write policy saved.</div>");
    } else if (msg && strcmp(msg, "error") == 0) {
        cwist_sstring_append(b, "<div class='alert'>Write policy could not be saved.</div>");
    }
    cwist_sstring_append(b, "<form action='/admin/write-policy' method='post'>");
    cwist_sstring_append(b, "<label>Who can write posts</label>");
    append_scope_select(b, "post_scope", policy.post);
    cwist_sstring_append(b, "<label>Who can write comments</label>");
    append_scope_select(b, "comment_scope", policy.comment);
    cwist_sstring_append(b, "<label class='check-row'><input type='checkbox' name='require_board' value='1'");
    if (policy.require_board) cwist_sstring_append(b, " checked");
    cwist_sstring_append(b, "> Require a board for every post</label>");
    cwist_sstring_append(b, "<h3 style='margin:20px 0 4px'>Spam defense (optional)</h3>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Both are off by default. Neither stores anything about writers in the database: the honeypot only checks the submitted form, and the rate limit keeps keyed hashes of accounts or addresses in memory for 10 minutes, under a key that changes at every restart. Admins are never limited. HTTP/3 requests carry no address, so anonymous writers on HTTP/3 are not rate limited.</p>");
    cwist_sstring_append(b, "<label class='check-row'><input type='checkbox' name='spam_honeypot' value='1'");
    if (policy.spam_honeypot) cwist_sstring_append(b, " checked");
    cwist_sstring_append(b, "> Honeypot: reject forms that fill a hidden field or are sent within 3 seconds</label>");
    char limit_buf[16];
    snprintf(limit_buf, sizeof(limit_buf), "%d", policy.spam_rate_limit);
    cwist_sstring_append(b, "<label for='spam-rate-limit'>Rate limit: posts, comments, reports and sign-ups per writer per 10 minutes (0 = off)</label>");
    cwist_sstring_append(b, "<input id='spam-rate-limit' type='number' name='spam_rate_limit' min='0' max='1000' value='");
    cwist_sstring_append(b, limit_buf);
    cwist_sstring_append(b, "' style='max-width:120px'>");
    moderation_filter_policy_t filter = moderation_filter_get();
    cwist_sstring_append(b, "<h3 style='margin:20px 0 4px'>Banned-word filter (optional)</h3>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Check post and comment bodies against newline-delimited UTF-8 patterns. Overlapping matches count separately; scanning stops at the match limit. Simple case folding covers ASCII, Latin-1, Greek, and Cyrillic. Administrators and moderators bypass this filter.</p>");
    cwist_sstring_append(b, "<label class='check-row'><input type='checkbox' name='moderation_filter_enabled' value='1'");
    if (filter.enabled) cwist_sstring_append(b, " checked");
    cwist_sstring_append(b, "> Enable banned-word filtering</label>");
    cwist_sstring_append(b, "<label for='moderation-filter-action'>Decision on a match</label><select id='moderation-filter-action' name='moderation_filter_action'>");
    cwist_sstring_append(b, "<option value='pending'");
    if (filter.action == MODERATION_FILTER_PENDING) cwist_sstring_append(b, " selected");
    cwist_sstring_append(b, ">Pending review</option><option value='reject'");
    if (filter.action == MODERATION_FILTER_REJECT) cwist_sstring_append(b, " selected");
    cwist_sstring_append(b, ">Reject</option></select>");
    cwist_sstring_append(b, "<label class='check-row'><input type='checkbox' name='moderation_filter_case_fold' value='1'");
    if (filter.case_fold) cwist_sstring_append(b, " checked");
    cwist_sstring_append(b, "> Use simple Unicode case folding</label>");
    snprintf(limit_buf, sizeof(limit_buf), "%zu", filter.match_limit);
    cwist_sstring_append(b, "<label for='moderation-filter-match-limit'>Maximum matches per submission (1-1024)</label><input id='moderation-filter-match-limit' type='number' name='moderation_filter_match_limit' min='1' max='1024' value='");
    cwist_sstring_append(b, limit_buf);
    cwist_sstring_append(b, "' style='max-width:120px'>");
    cwist_sstring_append(b, "<label for='moderation-filter-rules'>Banned words or phrases (one per line; blank lines ignored)</label><textarea id='moderation-filter-rules' name='moderation_filter_rules' rows='8' maxlength='16384'>");
    cwist_sstring_append_escaped(b, filter.rules);
    cwist_sstring_append(b, "</textarea>");
    cwist_sstring_append(b, "<div style='margin-top:12px'><button type='submit' class='btn'>Save Write Policy</button></div>");
    cwist_sstring_append(b, "</form></section>");
}

static const char *bstr(cJSON *o, const char *k) {
    cJSON *v = o ? cJSON_GetObjectItem(o, k) : NULL;
    return cJSON_IsString(v) ? v->valuestring : "";
}

static void input_row(cwist_sstring *b, const char *label, const char *name, const char *type, const char *value,
                      const char *placeholder) {
    cwist_sstring_append(b, "<label for='bk-");
    cwist_sstring_append(b, name);
    cwist_sstring_append(b, "'>");
    cwist_sstring_append(b, label);
    cwist_sstring_append(b, "</label><input id='bk-");
    cwist_sstring_append(b, name);
    cwist_sstring_append(b, "' name='");
    cwist_sstring_append(b, name);
    cwist_sstring_append(b, "' type='");
    cwist_sstring_append(b, type);
    cwist_sstring_append(b, "' autocomplete='off' value='");
    cwist_sstring_append_escaped(b, value ? value : "");
    cwist_sstring_append(b, "' placeholder='");
    cwist_sstring_append_escaped(b, placeholder ? placeholder : "");
    cwist_sstring_append(b, "'>");
}

/* Scheduled backups: register an external target (S3-compatible bucket or
 * a mounted directory), see the last run, run one now. */
static void append_backup_section(cwist_sstring *b, cJSON *bk, const char *msg) {
    const char *target = bstr(bk, "target");
    bool ready = cJSON_IsTrue(cJSON_GetObjectItem(bk, "ready"));
    cwist_sstring_append(b, "<section id='backups' class='board-line fade-in' style='animation-delay:0.2s'><div class='board-line-head'><h2 class='board-line-title'>Scheduled Backups</h2></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Register an external target to back up the site every day at 03:00: posts, comments, boards, signatures, uploads and settings in one signed archive (the same as <code>fly_board --backup</code>). Nothing runs until a target is registered.</p>");
    static const struct { const char *code, *text; } notes[] = {
        {"backup_saved", "Backup target saved. Backups run daily at 03:00."},
        {"backup_incomplete", "Saved, but the target is incomplete or disabled, so no backups will run."},
        {"backup_invalid", "Not saved: choose a target, use an http(s) endpoint or an absolute directory path, keep 1-1000 archives, and a passphrase of 12+ characters if any."},
        {"backup_removed", "Backup target removed. Scheduled backups are off."},
        {"backup_started", "Backup started. Reload this page in a minute to see the result."},
        {"backup_not_ready", "Register a complete, enabled target first."},
        {"backup_error", "The backup action failed; see the server log."},
    };
    for (size_t i = 0; msg && i < sizeof(notes) / sizeof(notes[0]); i++) {
        if (!strcmp(msg, notes[i].code)) {
            cwist_sstring_append(b, "<div class='alert'>");
            cwist_sstring_append(b, notes[i].text);
            cwist_sstring_append(b, "</div>");
        }
    }

    /* Status */
    cwist_sstring_append(b, "<p><strong>Status:</strong> ");
    if (!target[0]) cwist_sstring_append(b, "no target registered");
    else if (!ready) cwist_sstring_append(b, "registered, but incomplete or disabled");
    else {
        cwist_sstring_append(b, "active &middot; ");
        cwist_sstring_append(b, !strcmp(target, "s3") ? "S3 bucket " : "directory ");
        cwist_sstring_append(b, "<code>");
        cwist_sstring_append_escaped(b, !strcmp(target, "s3") ? bstr(bk, "bucket") : bstr(bk, "path"));
        cwist_sstring_append(b, "</code>");
    }
    const char *last_at = bstr(bk, "last_at");
    if (last_at[0]) {
        cwist_sstring_append(b, "<br><strong>Last run:</strong> ");
        cwist_sstring_append_escaped(b, last_at);
        cwist_sstring_append(b, " UTC &middot; ");
        bool ok = !strcmp(bstr(bk, "last_result"), "ok");
        cwist_sstring_append(b, ok ? "succeeded" : "<span style='color:#c00'>failed</span>");
        if (ok) {
            char sz[64];
            snprintf(sz, sizeof(sz), " (%.1f MB) ", atof(bstr(bk, "last_size")) / 1048576.0);
            cwist_sstring_append(b, sz);
            cwist_sstring_append(b, "<code>");
            cwist_sstring_append_escaped(b, bstr(bk, "last_name"));
            cwist_sstring_append(b, "</code>");
        } else {
            cwist_sstring_append(b, ": ");
            cwist_sstring_append_escaped(b, bstr(bk, "last_error"));
        }
    }
    cwist_sstring_append(b, "</p>");

    /* Target form */
    bool is_dir = !strcmp(target, "dir");
    cwist_sstring_append(b, "<form action='/admin/backup' method='post'>");
    cwist_sstring_append(b, "<label for='bk-target'>Target</label><select id='bk-target' name='target'>");
    cwist_sstring_append(b, is_dir ? "<option value='s3'>S3-compatible bucket</option><option value='dir' selected>Directory (mounted disk, NFS, ...)</option>"
                                   : "<option value='s3' selected>S3-compatible bucket</option><option value='dir'>Directory (mounted disk, NFS, ...)</option>");
    cwist_sstring_append(b, "</select><fieldset style='border:1px solid var(--border);padding:8px 12px;margin-top:10px'><legend>S3-compatible bucket</legend>");
    input_row(b, "Endpoint", "endpoint", "url", bstr(bk, "endpoint"), "https://s3.eu-central-1.amazonaws.com");
    input_row(b, "Region", "region", "text", bstr(bk, "region"), "us-east-1");
    input_row(b, "Bucket", "bucket", "text", bstr(bk, "bucket"), "");
    input_row(b, "Access key", "access_key", "text", bstr(bk, "access_key"), "");
    input_row(b, "Secret key", "secret_key", "password",
              "", cJSON_IsTrue(cJSON_GetObjectItem(bk, "has_secret_key")) ? "stored; leave blank to keep" : "");
    input_row(b, "Key prefix", "prefix", "text", bstr(bk, "prefix"), "fly-backups/");
    cwist_sstring_append(b, "<label class='check-row'><input type='checkbox' name='use_path_style' value='1'");
    if (cJSON_IsTrue(cJSON_GetObjectItem(bk, "use_path_style"))) cwist_sstring_append(b, " checked");
    cwist_sstring_append(b, "> Path-style URLs (MinIO and most self-hosted stores)</label></fieldset>");
    cwist_sstring_append(b, "<fieldset style='border:1px solid var(--border);padding:8px 12px;margin-top:10px'><legend>Directory</legend>");
    input_row(b, "Absolute path", "path", "text", bstr(bk, "path"), "/mnt/backup/fly.board");
    cwist_sstring_append(b, "</fieldset>");
    char keep[16];
    snprintf(keep, sizeof(keep), "%d", cJSON_IsNumber(cJSON_GetObjectItem(bk, "keep")) ? cJSON_GetObjectItem(bk, "keep")->valueint : 14);
    input_row(b, "Archives to keep", "keep", "number", keep, "14");
    bool has_pass = cJSON_IsTrue(cJSON_GetObjectItem(bk, "has_passphrase"));
    input_row(b, "Passphrase for secrets (optional, 12+ characters)", "passphrase", "password", "",
              has_pass ? "stored; leave blank to keep" : "empty: secrets are not included");
    if (has_pass) cwist_sstring_append(b, "<label class='check-row'><input type='checkbox' name='clear_passphrase' value='1'> Stop including secrets (forget the passphrase)</label>");
    cwist_sstring_append(b, "<p class='board-card-desc'>With a passphrase, each archive also carries the signing seed, JWT secret, admin.settings, s3.settings and this target, sealed with AES-256-GCM. Keep the passphrase somewhere other than this server.</p>");
    cwist_sstring_append(b, "<label class='check-row'><input type='checkbox' name='enabled' value='1'");
    if (!target[0] || cJSON_IsTrue(cJSON_GetObjectItem(bk, "enabled"))) cwist_sstring_append(b, " checked");
    cwist_sstring_append(b, "> Run daily at 03:00</label>");
    cwist_sstring_append(b, "<div style='margin-top:12px;display:flex;gap:8px;flex-wrap:wrap'><button type='submit' class='btn'>Save Backup Target</button></div></form>");
    if (target[0]) {
        cwist_sstring_append(b, "<div style='margin-top:8px;display:flex;gap:8px;flex-wrap:wrap'>");
        if (ready) {
            cwist_sstring_append(b, "<form action='/admin/backup' method='post'><input type='hidden' name='action' value='run'><button type='submit' class='btn btn-outline'>Run Backup Now</button></form>");
        }
        cwist_sstring_append(b, "<form action='/admin/backup' method='post' data-confirm='Remove the backup target? Scheduled backups stop; archives already stored stay.'><input type='hidden' name='action' value='remove'><button type='submit' class='btn btn-outline' style='color:#c00;border-color:#c00'>Remove Target</button></form></div>");
    }
    cwist_sstring_append(b, "</section>");
}

/* Test the SMTP configuration used for signup verification emails. */
static void append_broadcast_section(cwist_sstring *b, const char *msg) {
    cwist_sstring_append(b, "<section id='broadcast' class='board-line fade-in' style='animation-delay:0.30s'><div class='board-line-head'><h2 class='board-line-title'>Broadcast Email</h2></div>");
    if (msg && !strcmp(msg, "broadcast_done")) {
        cwist_sstring_append(b, "<div class='alert'>Broadcast delivered to every verified user's inbox; see the server log for SMTP delivery counts.</div>");
    } else if (msg && !strcmp(msg, "broadcast_invalid")) {
        cwist_sstring_append(b, "<div class='alert'>Broadcast needs both a subject and a body.</div>");
    }
    cwist_sstring_append(b, "<p class='board-card-desc'>Send a message to every verified account: a copy lands in each user's webmail INBOX and another is submitted to their email address through the configured SMTP (or the local Postfix on 127.0.0.1:25).</p>");
    cwist_sstring_append(b, "<form action='/admin/broadcast' method='post' data-confirm='Email ALL verified users?'>");
    input_row(b, "Subject", "subject", "text", "", "");
    cwist_sstring_append(b, "<div style='margin-top:8px'><textarea name='body' rows='6' style='width:100%' placeholder='Message body' required></textarea></div>");
    cwist_sstring_append(b, "<div style='margin-top:12px'><button type='submit' class='btn'>Send Broadcast</button></div>");
    cwist_sstring_append(b, "</form></section>");
}

/* Newsletter subscribers: active count plus the newest 50, with per-row
 * removal. Data is loaded by the dashboard handler (see
 * handler_admin_dashboard) and passed in. */
static void append_subscribers_section(cwist_sstring *b, const char *msg, cJSON *subscribers, int active_count) {
    cwist_sstring_append(b, "<section id='subscribers' class='board-line fade-in' style='animation-delay:0.32s'><div class='board-line-head'><h2 class='board-line-title'>Newsletter Subscribers</h2></div>");
    if (msg && !strcmp(msg, "subscriber_deleted")) {
        cwist_sstring_append(b, "<div class='alert'>Subscriber removed.</div>");
    } else if (msg && !strcmp(msg, "subscriber_delete_failed")) {
        cwist_sstring_append(b, "<div class='alert'>Could not remove the subscriber; check the server log.</div>");
    }
    char line[192];
    snprintf(line, sizeof(line), "<p class='board-card-desc'>%d active subscriber%s. New posts are emailed to active subscribers when <code>newsletter_enabled=1</code> and the primary node runs with <code>FLY_NEWSLETTER_SEND=1</code>.</p>",
             active_count, active_count == 1 ? "" : "s");
    cwist_sstring_append(b, line);
    if (subscribers && cJSON_GetArraySize(subscribers) > 0) {
        cwist_sstring_append(b, "<div style='overflow-x:auto'><table style='width:100%;border-collapse:collapse'>");
        cwist_sstring_append(b, "<thead><tr><th style='text-align:left;padding:6px 8px'>Email</th><th style='text-align:left;padding:6px 8px'>Status</th><th style='text-align:left;padding:6px 8px'>Since</th><th style='text-align:left;padding:6px 8px'></th></tr></thead><tbody>");
        cJSON *s = NULL;
        cJSON_ArrayForEach(s, subscribers) {
            cwist_sstring_append(b, "<tr><td style='padding:6px 8px'>");
            cwist_sstring_append_escaped(b, json_string_or_empty(s, "email"));
            cwist_sstring_append(b, "</td><td style='padding:6px 8px'>");
            const char *status = json_string_or_empty(s, "status");
            cwist_sstring_append_escaped(b, status);
            cwist_sstring_append(b, "</td><td style='padding:6px 8px'>");
            const char *created = json_string_or_empty(s, "created_at");
            if (strlen(created) >= 10) cwist_sstring_append_len(b, created, 10);
            cwist_sstring_append(b, "</td><td style='padding:6px 8px'><form action='/admin/subscriber/delete' method='post' style='margin:0'>");
            char idbuf[16];
            snprintf(idbuf, sizeof(idbuf), "<input type='hidden' name='id' value='%d'>", json_int(s, "id", 0));
            cwist_sstring_append(b, idbuf);
            cwist_sstring_append(b, "<button type='submit' class='btn btn-outline' style='color:#c00;border-color:#c00;padding:2px 10px;font-size:12px'>Remove</button></form></td></tr>");
        }
        cwist_sstring_append(b, "</tbody></table></div>");
    } else {
        cwist_sstring_append(b, "<p class='board-card-desc'>No subscribers yet. The subscription form shows on post lists once the newsletter is enabled.</p>");
    }
    cwist_sstring_append(b, "</section>");
}

static void append_upload_chunk_section(cwist_sstring *b, const char *msg) {
    static const int sizes[] = {256, 512, 1024, 2048, 4096, 6144, 8192};
    cwist_sstring_append(b, "<section id='upload-chunk' class='board-line fade-in' style='animation-delay:0.18s'><div class='board-line-head'><h2 class='board-line-title'>Upload Chunk Size</h2></div>");
    if (msg && !strcmp(msg, "chunk_saved"))
        cwist_sstring_append(b, "<div class='alert'>Chunk size saved. It applies on every worker and replica right away.</div>");
    else if (msg && !strcmp(msg, "chunk_error"))
        cwist_sstring_append(b, "<div class='alert'>Could not save the chunk size. Check the server log.</div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Files uploaded on the appearance page (fonts, theme JSON, webfont scripts) are sent in pieces of this size. Smaller chunks are retried more cheaply on a flaky link; larger chunks need fewer requests.</p>");
    cwist_sstring_append(b, "<form action='/admin/upload-chunk' method='post' style='display:flex;gap:8px;align-items:center;flex-wrap:wrap'><select name='upload_chunk_kib' aria-label='Upload chunk size'>");
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        char option[96];
        if (sizes[i] < 1024)
            snprintf(option, sizeof(option), "<option value='%d'%s>%d KiB</option>", sizes[i],
                     sizes[i] == g_layout_settings.upload_chunk_kib ? " selected" : "", sizes[i]);
        else
            snprintf(option, sizeof(option), "<option value='%d'%s>%d MiB</option>", sizes[i],
                     sizes[i] == g_layout_settings.upload_chunk_kib ? " selected" : "", sizes[i] / 1024);
        cwist_sstring_append(b, option);
    }
    cwist_sstring_append(b, "</select><button type='submit' class='btn'>Save Chunk Size</button></form></section>");
}

static void append_upload_policy_section(cwist_sstring *b, const char *msg) {
    bool allow_mode = strcmp(upload_policy_mode(), UPLOAD_POLICY_MODE_ALLOW) == 0;
    cwist_sstring_append(b, "<section id='upload-policy' class='board-line fade-in' style='animation-delay:0.18s'><div class='board-line-head'><h2 class='board-line-title'>Upload Policy</h2></div>");
    if (msg && !strcmp(msg, "upload_saved")) {
        cwist_sstring_append(b, "<div class='alert'>Upload policy saved. It applies to new uploads immediately; other server workers pick it up on restart.</div>");
    } else if (msg && !strcmp(msg, "upload_error")) {
        cwist_sstring_append(b, "<div class='alert'>Could not save the upload policy. Check the server log.</div>");
    }
    cwist_sstring_append(b, "<p class='board-card-desc'>Allow or forbid uploaded file types by MIME type. Detection is by libmagic content sniffing (the actual file bytes), not the file extension. Entries are comma-separated; an entry ending in <code>/*</code> or <code>/</code> (e.g. <code>image/</code>) matches every type below it, other entries match exactly. In <b>denylist</b> mode everything is allowed except the listed types; in <b>allowlist</b> mode only the listed types are accepted.</p>");
    cwist_sstring_append(b, "<form action='/admin/upload-policy' method='post'>");
    cwist_sstring_append(b, "<div style='margin:8px 0'><label style='margin-right:16px'><input type='radio' name='mode' value='denylist'");
    cwist_sstring_append(b, allow_mode ? "" : " checked");
    cwist_sstring_append(b, "> Denylist (block the listed types)</label>");
    cwist_sstring_append(b, "<label><input type='radio' name='mode' value='allowlist'");
    cwist_sstring_append(b, allow_mode ? " checked" : "");
    cwist_sstring_append(b, "> Allowlist (only the listed types)</label></div>");
    cwist_sstring_append(b, "<textarea name='list' rows='5' style='width:100%' placeholder='e.g. image/, application/pdf'>");
    cwist_sstring_append_escaped(b, upload_policy_active_list());
    cwist_sstring_append(b, "</textarea>");
    cwist_sstring_append(b, "<div style='margin-top:8px;display:flex;gap:8px;align-items:center;flex-wrap:wrap'>");
    cwist_sstring_append(b, "<select id='upload-preset'><option value=''>Load a preset...</option>"
                            "<option value='wordpress'>WordPress-like (allowlist of common blog types)</option>"
                            "<option value='balanced'>Balanced (default: deny executables and scripts)</option>"
                            "<option value='media'>Media only (allowlist image/audio/video + PDF)</option>"
                            "<option value='permissive'>Permissive (allow everything)</option></select>");
    cwist_sstring_append(b, "<button type='button' class='btn btn-outline' id='upload-preset-apply'>Apply Preset</button></div>");
    cwist_sstring_append(b, "<div style='margin-top:12px'><button type='submit' class='btn'>Save Upload Policy</button></div>");
    cwist_sstring_append(b, "</form>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Presets follow conventions from other blog software (WordPress exposes an <code>upload_mimes</code> allowlist; Ghost ships a restrictive images-only list). A blocked upload is rejected with a clear error and the temp file is discarded.</p>");
    cwist_sstring_append(b, "<script>"
        "(function(){"
        "var p={"
        "wordpress:{m:'allowlist',l:'image/, audio/, video/, application/pdf, application/zip, application/msword, application/vnd.openxmlformats, application/vnd.oasis.opendocument.text, application/rtf, text/plain, text/csv'},"
        "balanced:{m:'denylist',l:'application/x-dosexec, application/x-msdownload, application/x-msdos-program, application/x-elf, application/x-executable, application/x-sh, application/x-bash, application/x-csh, application/x-perl, application/x-python, application/x-php, message/news'},"
        "media:{m:'allowlist',l:'image/, audio/, video/, application/pdf'},"
        "permissive:{m:'denylist',l:''}"
        "};"
        "var sel=document.getElementById('upload-preset');"
        "var btn=document.getElementById('upload-preset-apply');"
        "if(!sel||!btn)return;"
        "btn.addEventListener('click',function(){"
        "var v=p[sel.value];if(!v)return;"
        "var f=btn.closest('form');"
        "var radios=f.querySelectorAll('input[name=mode]');"
        "for(var k=0;k<radios.length;k++)radios[k].checked=radios[k].value===v.m;"
        "f.querySelector('textarea[name=list]').value=v.l;"
        "});"
        "})();"
        "</script></section>");
}

static double node_num(cJSON *o, const char *key, double def) {
    cJSON *v = cJSON_GetObjectItem(o, key);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

static const char *node_str(cJSON *o, const char *key) {
    cJSON *v = cJSON_GetObjectItem(o, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

static void append_age(cwist_sstring *b, long long secs) {
    char buf[48];
    if (secs < 0) snprintf(buf, sizeof(buf), "unknown");
    else if (secs < 120) snprintf(buf, sizeof(buf), "%llds ago", secs);
    else if (secs < 7200) snprintf(buf, sizeof(buf), "%lldm ago", secs / 60);
    else if (secs < 172800) snprintf(buf, sizeof(buf), "%lldh ago", secs / 3600);
    else snprintf(buf, sizeof(buf), "%lldd ago", secs / 86400);
    cwist_sstring_append(b, buf);
}

#define NODE_BAD "<span style='color:#c00'>"
/* A report older than this means the node stopped reporting. */
#define NODE_STALE_SECONDS 120

/* One row per node: role, version, sync, files on disk, autoupdate. */
static void append_flywire_nodes(cwist_sstring *b, cJSON *nodes) {
    if (!cJSON_IsArray(nodes) || cJSON_GetArraySize(nodes) == 0) {
        cwist_sstring_append(b, "<p class='board-card-desc'>No node reports yet: each node writes one about 15 seconds after it starts.</p>");
        return;
    }
    cwist_sstring_append(b, "<div style='overflow-x:auto'><table class='admin-table' style='width:100%;border-collapse:collapse'>"
                            "<thead><tr><th style='text-align:left'>Node</th><th style='text-align:left'>Version</th>"
                            "<th style='text-align:left'>Sync</th><th style='text-align:left'>Files</th>"
                            "<th style='text-align:left'>Autoupdate</th><th style='text-align:left'>Report</th></tr></thead><tbody>");
    char buf[256];
    cJSON *n = NULL;
    cJSON_ArrayForEach(n, nodes) {
        const char *role = node_str(n, "role");
        bool replica = !strcmp(role, "replica");
        long long age = (long long)node_num(n, "age", -1);
        cwist_sstring_append(b, "<tr style='border-top:1px solid rgba(127,127,127,.25)'><td><code>");
        cwist_sstring_append_escaped(b, node_str(n, "node"));
        cwist_sstring_append(b, "</code><br><small>");
        cwist_sstring_append_escaped(b, role);
        if (cJSON_IsTrue(cJSON_GetObjectItem(n, "self"))) cwist_sstring_append(b, " &middot; this node");
        cwist_sstring_append(b, "</small></td><td><code>");
        cwist_sstring_append_escaped(b, node_str(n, "version"));
        cwist_sstring_append(b, "</code></td><td>");

        /* Sync */
        if (replica) {
            long long latest = (long long)node_num(n, "latest_seq", -1);
            long long cp = (long long)node_num(n, "checkpoint", 0);
            const char *ferr = node_str(n, "feed_error");
            if (ferr[0]) {
                cwist_sstring_append(b, NODE_BAD);
                cwist_sstring_append_escaped(b, ferr);
                cwist_sstring_append(b, "</span><br>");
            }
            if (latest >= 0) {
                long long lag = latest - cp;
                snprintf(buf, sizeof(buf), "%sseq %lld, %lld row%s behind%s", lag > 200 ? NODE_BAD : "",
                         cp, lag, lag == 1 ? "" : "s", lag > 200 ? "</span>" : "");
            } else {
                snprintf(buf, sizeof(buf), "seq %lld, primary not reached yet", cp);
            }
            cwist_sstring_append(b, buf);
        } else {
            snprintf(buf, sizeof(buf), "journal seq %lld", (long long)node_num(n, "journal_max", -1));
            cwist_sstring_append(b, buf);
        }
        cwist_sstring_append(b, "</td><td>");

        /* Files */
        int total = (int)node_num(n, "files_total", -1);
        int missing = (int)node_num(n, "files_missing", -1);
        if (total < 0) {
            cwist_sstring_append(b, "not scanned yet");
        } else if (missing == 0) {
            snprintf(buf, sizeof(buf), "all %d present", total);
            cwist_sstring_append(b, buf);
        } else {
            snprintf(buf, sizeof(buf), NODE_BAD "%d of %d missing</span>", missing, total);
            cwist_sstring_append(b, buf);
            cJSON *sample = cJSON_GetObjectItem(n, "missing_sample");
            if (cJSON_IsArray(sample) && cJSON_GetArraySize(sample) > 0) {
                cwist_sstring_append(b, "<br><small>ids");
                cJSON *id = NULL;
                cJSON_ArrayForEach(id, sample) {
                    if (!cJSON_IsNumber(id)) continue;
                    snprintf(buf, sizeof(buf), " %d", (int)id->valuedouble);
                    cwist_sstring_append(b, buf);
                }
                if (missing > cJSON_GetArraySize(sample)) cwist_sstring_append(b, " &hellip;");
                cwist_sstring_append(b, "</small>");
            }
        }
        const char *fetch_err = node_str(n, "fetch_error");
        if (fetch_err[0]) {
            snprintf(buf, sizeof(buf), "<br><small>" NODE_BAD "last fetch failed: file %d, ",
                     (int)node_num(n, "fetch_error_id", 0));
            cwist_sstring_append(b, buf);
            cwist_sstring_append_escaped(b, fetch_err);
            cwist_sstring_append(b, "</span></small>");
        }
        cwist_sstring_append(b, "</td><td>");

        /* Autoupdate */
        cJSON *au = cJSON_GetObjectItem(n, "autoupdate");
        if (!cJSON_IsObject(au)) {
            cwist_sstring_append(b, "<small>no updater state</small>");
        } else {
            const char *last = node_str(au, "last");
            const char *failed = node_str(au, "failed");
            const char *msg = node_str(au, "message");
            bool ok = node_num(au, "ok", 1) != 0;
            cwist_sstring_append(b, "<code>");
            cwist_sstring_append_escaped(b, last[0] ? last : "-");
            cwist_sstring_append(b, "</code>");
            if (failed[0]) {
                cwist_sstring_append(b, "<br>" NODE_BAD "failed: ");
                cwist_sstring_append_escaped(b, failed);
                cwist_sstring_append(b, "</span>");
            }
            if (msg[0]) {
                cwist_sstring_append(b, ok ? "<br><small>" : "<br><small>" NODE_BAD);
                cwist_sstring_append_escaped(b, msg);
                cwist_sstring_append(b, ok ? "</small>" : "</span></small>");
            }
            long long at = (long long)node_num(au, "at", 0);
            long long rep_at = (long long)node_num(n, "at", 0);
            if (at > 0 && rep_at >= at) {
                cwist_sstring_append(b, "<br><small>checked ");
                append_age(b, rep_at - at + (age > 0 ? age : 0));
                cwist_sstring_append(b, "</small>");
            }
        }
        cwist_sstring_append(b, "</td><td>");
        if (age < 0 || age > NODE_STALE_SECONDS) cwist_sstring_append(b, NODE_BAD "stale, ");
        append_age(b, age);
        if (age < 0 || age > NODE_STALE_SECONDS) cwist_sstring_append(b, "</span>");
        cwist_sstring_append(b, "</td></tr>");
    }
    cwist_sstring_append(b, "</tbody></table></div>");
}

static void append_flywire_section(cwist_sstring *b, cJSON *fw) {
    const char *mode = bstr(fw, "mode");
    cwist_sstring_append(b, "<section id='flywire' class='board-line fade-in' style='animation-delay:0.22s'><div class='board-line-head'><h2 class='board-line-title'>FlyWire</h2></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Run this site on multiple servers: a primary serves reads and writes, replicas serve read-only copies kept in near-real-time sync (first bootstrap with <code>fly_board --restore</code>, then an internal delta feed). View counters are not synced.</p>");
    cwist_sstring_append(b, "<p><strong>Mode:</strong> ");
    if (!mode[0]) cwist_sstring_append(b, "off");
    else {
        cwist_sstring_append_escaped(b, mode);
        if (!strcmp(mode, "replica")) {
            cwist_sstring_append(b, " &middot; primary: <code>");
            cwist_sstring_append_escaped(b, bstr(fw, "primary_url"));
            cwist_sstring_append(b, "</code>");
        }
    }
    cwist_sstring_append(b, "<br><strong>Local checkpoint:</strong> seq ");
    cwist_sstring_append(b, bstr(fw, "local_seq"));
    if (!strcmp(mode, "primary")) {
        cwist_sstring_append(b, "<br><strong>Journal:</strong> ");
        cwist_sstring_append(b, bstr(fw, "journal_count"));
        cwist_sstring_append(b, " rows, newest seq ");
        cwist_sstring_append(b, bstr(fw, "journal_max"));
        if (bstr(fw, "token_set")[0] == '0') {
            cwist_sstring_append(b, "<br><span style='color:#c00'>No token configured in flywire.settings: the feed is disabled.</span>");
        }
    }
    cwist_sstring_append(b, "</p>");
    if (mode[0] && strcmp(mode, "off") != 0) {
        cwist_sstring_append(b, "<h3 style='margin:1rem 0 .5rem'>Nodes</h3>");
        append_flywire_nodes(b, cJSON_GetObjectItem(fw, "nodes"));
    }
    cwist_sstring_append(b, "<p class='board-card-desc'>Editing is not available here in this version: operators edit <code>flywire.settings</code> (mode, primary_url, token, poll_seconds) and restart the service.</p>");
    cwist_sstring_append(b, "</section>");
}

static void append_test_email_section(cwist_sstring *b, const char *msg) {
    cwist_sstring_append(b, "<section id='test-email' class='board-line fade-in' style='animation-delay:0.25s'><div class='board-line-head'><h2 class='board-line-title'>Test Email</h2></div>");
    if (msg && !strcmp(msg, "test_email_sent")) {
        cwist_sstring_append(b, "<div class='alert'>Test email sent. Check the recipient inbox.</div>");
    } else if (msg && !strcmp(msg, "test_email_no_smtp")) {
        cwist_sstring_append(b, "<div class='alert'>SMTP is not configured: FLY_SMTP_HOST is not set.</div>");
    } else if (msg && !strcmp(msg, "test_email_failed")) {
        cwist_sstring_append(b, "<div class='alert'>The test email could not be sent. Check the SMTP settings and the server log.</div>");
    }
    cwist_sstring_append(b, "<p class='board-card-desc'>Send a test message through the SMTP server used for signup verification emails. Leave the recipient blank to send to FLY_SMTP_FROM.</p>");
    cwist_sstring_append(b, "<form action='/admin/test-email' method='post'>");
    input_row(b, "Recipient (optional)", "email", "email", "", "defaults to FLY_SMTP_FROM");
    cwist_sstring_append(b, "<div style='margin-top:12px'><button type='submit' class='btn'>Send Test Email</button></div>");
    cwist_sstring_append(b, "</form></section>");
}

cwist_sstring *render_admin_dashboard(bool dark, const char *profile_pic, bool is_mobile, const char *msg, int open_reports, cJSON *backup, cJSON *flywire, cJSON *subscribers, int subscriber_count) {
    cwist_sstring *b = cwist_sstring_create();
    cwist_sstring_assign(b, "<div class='hero'><h1>Dashboard</h1></div>");
    cwist_sstring_append(b, "<div class='board-list stagger'>");
    cwist_sstring_append(b, "<section class='board-line fade-in'><div class='board-line-head'><h2 class='board-line-title'>Appearance</h2></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Choose site themes and tune fonts in a live blog preview.</p>");
    cwist_sstring_append(b, "<a href='/admin/appearance' class='btn'>Open Live Preview Editor</a></section>");
    char reports_line[160];
    snprintf(reports_line, sizeof(reports_line), "<p class='board-card-desc'>%d open report%s waiting for review.</p>",
             open_reports, open_reports == 1 ? "" : "s");
    cwist_sstring_append(b, "<section class='board-line fade-in'><div class='board-line-head'><h2 class='board-line-title'>Reports</h2></div>");
    cwist_sstring_append(b, reports_line);
    cwist_sstring_append(b, "<a href='/admin/reports' class='btn'>Go to Reports</a></section>");
    cwist_sstring_append(b, "<section class='board-line fade-in'><div class='board-line-head'><h2 class='board-line-title'>Approval queue</h2></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Review pending posts and comments when community moderation is enabled.</p>");
    cwist_sstring_append(b, "<a href='/admin/moderation' class='btn'>Go to Approval Queue</a></section>");
    cwist_sstring_append(b, "<section class='board-line fade-in'><div class='board-line-head'><h2 class='board-line-title'>Users</h2></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Manage user accounts and roles.</p>");
    cwist_sstring_append(b, "<a href='/admin/users' class='btn'>Go to Users</a></section>");
    cwist_sstring_append(b, "<section class='board-line fade-in'><div class='board-line-head'><h2 class='board-line-title'>Attachments</h2></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Every uploaded file, including post attachments that are no longer used in the post body.</p>");
    cwist_sstring_append(b, "<a href='/admin/attachments' class='btn'>Go to Attachments</a></section>");
    cwist_sstring_append(b, "<section class='board-line fade-in' style='animation-delay:0.05s'><div class='board-line-head'><h2 class='board-line-title'>Manage Boards</h2></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Organize board hierarchy and parent-child relationships.</p>");
    cwist_sstring_append(b, "<a href='/admin/boards' class='btn'>Go to Manage Boards</a></section>");
    cwist_sstring_append(b, "<section class='board-line fade-in' style='animation-delay:0.10s'><div class='board-line-head'><h2 class='board-line-title'>File Admin</h2></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Drop all uploaded files. This action cannot be undone.</p>");
    cwist_sstring_append(b, "<form action='/admin/files/drop' method='post' data-confirm='Drop ALL files? This cannot be undone.'>");
    cwist_sstring_append(b, "<button type='submit' class='btn btn-outline' style='color:#c00;border-color:#c00'>Drop All Files</button></form></section>");
    append_write_policy_section(b, msg);
    append_upload_policy_section(b, msg);
    append_upload_chunk_section(b, msg);
    append_backup_section(b, backup, msg);
    append_flywire_section(b, flywire);
    append_test_email_section(b, msg);
    append_broadcast_section(b, msg);
    append_subscribers_section(b, msg, subscribers, subscriber_count);
    cwist_sstring_append(b, "</div>");
    cwist_sstring *page = render_page("Dashboard", b->data, dark, "admin", profile_pic, is_mobile);
    cwist_sstring_destroy(b);
    return page;
}

cwist_sstring *render_admin_boards(cJSON *boards, cJSON *tree, bool dark, const char *profile_pic, bool is_mobile) {
    cwist_sstring *b = cwist_sstring_create();
    cwist_sstring_assign(b, "<div class='hero'><h1>Manage Boards</h1></div>");
    cwist_sstring_append(b, "<div class='card' style='overflow-x:auto'><table style='width:100%;border-collapse:collapse'>");
    cwist_sstring_append(b, "<thead><tr><th style='text-align:left;padding:8px'>ID</th><th style='text-align:left;padding:8px'>Name</th><th style='text-align:left;padding:8px'>Slug</th><th style='text-align:left;padding:8px'>Parent</th><th style='text-align:left;padding:8px'>Action</th></tr></thead><tbody>");
    if (boards) {
        int n = cJSON_GetArraySize(boards);
        for (int i = 0; i < n; i++) {
            cJSON *bo = cJSON_GetArrayItem(boards, i);
            int bid = json_int(bo, "id", 0);
            cJSON *name = cJSON_GetObjectItem(bo, "name");
            cJSON *slug = cJSON_GetObjectItem(bo, "slug");
            int parent_id = 0;
            const char *parent_name = "None";
            if (tree) {
                int tn = cJSON_GetArraySize(tree);
                for (int j = 0; j < tn; j++) {
                    cJSON *node = cJSON_GetArrayItem(tree, j);
                    if (json_int(node, "board_id", 0) == bid) {
                        parent_id = json_int(node, "parent_board_id", 0);
                        break;
                    }
                }
            }
            if (parent_id > 0 && boards) {
                int pn = cJSON_GetArraySize(boards);
                for (int k = 0; k < pn; k++) {
                    cJSON *pb = cJSON_GetArrayItem(boards, k);
                    if (json_int(pb, "id", 0) == parent_id) {
                        cJSON *pname = cJSON_GetObjectItem(pb, "name");
                        if (pname && pname->valuestring) parent_name = pname->valuestring;
                        break;
                    }
                }
            }
            int depth = json_int(bo, "depth", 0);
            char bid_buf[32];
            snprintf(bid_buf, sizeof(bid_buf), "%d", bid);
            cwist_sstring_append(b, "<tr><td style='padding:8px'>");
            cwist_sstring_append(b, bid_buf);
            cwist_sstring_append(b, "</td><td style='padding:8px'>");
            if (depth > 0) {
                for (int d = 0; d < depth; d++) cwist_sstring_append(b, "&mdash; ");
            }
            cwist_sstring_append_escaped(b, name && name->valuestring ? name->valuestring : "");
            cwist_sstring_append(b, "</td><td style='padding:8px'>");
            cwist_sstring_append_escaped(b, slug && slug->valuestring ? slug->valuestring : "");
            cwist_sstring_append(b, "</td><td style='padding:8px'>");
            cwist_sstring_append_escaped(b, parent_name);
            cwist_sstring_append(b, "</td><td style='padding:8px'>");
            cwist_sstring_append(b, "<a href='/board/");
            cwist_sstring_append(b, bid_buf);
            cwist_sstring_append(b, "/edit' class='btn btn-outline' style='font-size:12px;padding:4px 10px;text-decoration:none'>Edit</a>");
            cwist_sstring_append(b, "</td></tr>");
        }
    }
    cwist_sstring_append(b, "</tbody></table></div>");
    cwist_sstring *page = render_page("Manage Boards", b->data, dark, "admin", profile_pic, is_mobile);
    cwist_sstring_destroy(b);
    return page;
}

/* ---- Report queue ---- */

static const char *report_reason_label(const char *reason) {
    if (strcmp(reason, "spam") == 0) return "Spam or advertising";
    if (strcmp(reason, "abuse") == 0) return "Harassment or hate";
    if (strcmp(reason, "illegal") == 0) return "Illegal content";
    if (strcmp(reason, "privacy") == 0) return "Personal information";
    return "Other";
}

static const char *group_str(cJSON *o, const char *key) {
    cJSON *v = cJSON_GetObjectItem(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}

static void append_report_action(cwist_sstring *b, cJSON *g, const char *action, const char *label,
                                 const char *confirm, bool danger) {
    char id_buf[32];
    snprintf(id_buf, sizeof(id_buf), "%d", json_int(g, "target_id", 0));
    cwist_sstring_append(b, "<form action='/admin/reports/action' method='post' style='display:inline'");
    if (confirm) {
        cwist_sstring_append(b, " data-confirm='");
        cwist_sstring_append_escaped(b, confirm);
        cwist_sstring_append(b, "'");
    }
    cwist_sstring_append(b, "><input type='hidden' name='target_type' value='");
    cwist_sstring_append_escaped(b, group_str(g, "target_type"));
    cwist_sstring_append(b, "'><input type='hidden' name='target_id' value='");
    cwist_sstring_append(b, id_buf);
    cwist_sstring_append(b, "'><input type='hidden' name='action' value='");
    cwist_sstring_append(b, action);
    cwist_sstring_append(b, danger ? "'><button type='submit' class='btn btn-outline' style='color:#c00;border-color:#c00'>"
                                   : "'><button type='submit' class='btn btn-outline'>");
    cwist_sstring_append(b, label);
    cwist_sstring_append(b, "</button></form>");
}

cwist_sstring *render_admin_reports(cJSON *groups, const char *status, const char *msg, bool dark,
                                    const char *profile_pic, bool is_mobile) {
    cwist_sstring *b = cwist_sstring_create();
    cwist_sstring_assign(b, "<div class='hero'><h1>Reports</h1></div>");

    static const char *const tabs[][2] = {{"open", "Open"}, {"resolved", "Resolved"}, {"dismissed", "Dismissed"}, {"all", "All"}};
    cwist_sstring_append(b, "<nav style='display:flex;gap:8px;flex-wrap:wrap;margin-bottom:16px'>");
    for (size_t i = 0; i < sizeof(tabs) / sizeof(tabs[0]); i++) {
        bool cur = strcmp(status, tabs[i][0]) == 0;
        cwist_sstring_append(b, cur ? "<a class='btn' aria-current='page' href='/admin/reports?status=" : "<a class='btn btn-outline' href='/admin/reports?status=");
        cwist_sstring_append(b, tabs[i][0]);
        cwist_sstring_append(b, "'>");
        cwist_sstring_append(b, tabs[i][1]);
        cwist_sstring_append(b, "</a>");
    }
    cwist_sstring_append(b, "</nav>");

    if (msg) {
        const char *text = strcmp(msg, "deleted") == 0 ? "Content deleted and its reports resolved."
                         : strcmp(msg, "dismissed") == 0 ? "Reports dismissed."
                         : strcmp(msg, "resolved") == 0 ? "Reports resolved; the content was kept."
                         : "The action failed.";
        cwist_sstring_append(b, "<div class='alert'>");
        cwist_sstring_append(b, text);
        cwist_sstring_append(b, "</div>");
    }

    if (!cJSON_IsArray(groups) || cJSON_GetArraySize(groups) == 0) {
        cwist_sstring_append(b, "<p style='color:var(--muted);text-align:center;padding:40px 0'>No reports here.</p>");
    }

    cJSON *g = NULL;
    cJSON_ArrayForEach(g, groups) {
        const char *type = group_str(g, "target_type");
        bool is_comment = strcmp(type, "comment") == 0;
        cJSON *reports = cJSON_GetObjectItem(g, "reports");
        int n = cJSON_GetArraySize(reports);
        int open = 0;
        cJSON *r = NULL;
        cJSON_ArrayForEach(r, reports) {
            if (strcmp(group_str(r, "status"), REPORT_STATUS_OPEN) == 0) open++;
        }
        bool exists = cJSON_IsTrue(cJSON_GetObjectItem(g, "exists"));

        cwist_sstring_append(b, "<section class='card' style='margin-bottom:16px'>");
        cwist_sstring_append(b, "<div style='display:flex;justify-content:space-between;gap:12px;flex-wrap:wrap;align-items:baseline'><div>");
        cwist_sstring_append(b, is_comment ? "<span class='tag'>Comment</span> " : "<span class='tag'>Post</span> ");
        const char *slug = group_str(g, "post_slug");
        if (slug[0]) {
            cwist_sstring_append(b, "<a href='/post/");
            cwist_sstring_append_escaped(b, slug);
            cwist_sstring_append(b, "'>");
            cwist_sstring_append_escaped(b, group_str(g, "post_title")[0] ? group_str(g, "post_title") : "(untitled)");
            cwist_sstring_append(b, "</a>");
        } else {
            cwist_sstring_append(b, "<span style='color:var(--muted)'>(post deleted)</span>");
        }
        if (!exists) cwist_sstring_append(b, " <span style='color:var(--muted)'>&middot; content already removed</span>");
        cwist_sstring_append(b, "</div><div style='color:var(--muted);font-size:13px'>");
        char counts[96];
        snprintf(counts, sizeof(counts), "%d report%s, %d open", n, n == 1 ? "" : "s", open);
        cwist_sstring_append(b, counts);
        cwist_sstring_append(b, "</div></div>");

        /* What was reported, as plain text: never render reported markup. */
        const char *excerpt = group_str(g, "excerpt");
        if (exists && excerpt[0]) {
            char text[600];
            render_text_excerpt(excerpt, 280, text, sizeof(text));
            cwist_sstring_append(b, "<blockquote style='margin:12px 0;padding:8px 12px;border-left:3px solid var(--border);color:var(--muted);white-space:pre-wrap'>");
            cwist_sstring_append_escaped(b, text);
            cwist_sstring_append(b, "<div style='margin-top:6px;font-size:12px'>by ");
            cwist_sstring_append_escaped(b, group_str(g, "author")[0] ? group_str(g, "author") : "anonymous");
            cwist_sstring_append(b, "</div></blockquote>");
        }

        cwist_sstring_append(b, "<ul style='margin:8px 0;padding-left:20px'>");
        cJSON_ArrayForEach(r, reports) {
            cwist_sstring_append(b, "<li style='margin-bottom:6px'><strong>");
            cwist_sstring_append(b, report_reason_label(group_str(r, "reason")));
            cwist_sstring_append(b, "</strong> <span style='color:var(--muted);font-size:13px'>&middot; ");
            const char *who = group_str(r, "reporter_name");
            cwist_sstring_append_escaped(b, who[0] ? who : "anonymous");
            cwist_sstring_append(b, " &middot; ");
            cwist_sstring_append_escaped(b, group_str(r, "created_at"));
            const char *st = group_str(r, "status");
            if (strcmp(st, REPORT_STATUS_OPEN) != 0) {
                cwist_sstring_append(b, " &middot; ");
                cwist_sstring_append_escaped(b, st);
                const char *resolution = group_str(r, "resolution");
                if (resolution[0]) {
                    cwist_sstring_append(b, " (");
                    cwist_sstring_append_escaped(b, resolution);
                    cwist_sstring_append(b, ")");
                }
                const char *by = group_str(r, "resolver_name");
                if (by[0]) {
                    cwist_sstring_append(b, " by ");
                    cwist_sstring_append_escaped(b, by);
                }
            }
            cwist_sstring_append(b, "</span>");
            const char *detail = group_str(r, "detail");
            if (detail[0]) {
                cwist_sstring_append(b, "<div style='white-space:pre-wrap'>");
                cwist_sstring_append_escaped(b, detail);
                cwist_sstring_append(b, "</div>");
            }
            cwist_sstring_append(b, "</li>");
        }
        cwist_sstring_append(b, "</ul>");

        if (open > 0) {
            cwist_sstring_append(b, "<div style='display:flex;gap:8px;flex-wrap:wrap'>");
            if (exists) {
                append_report_action(b, g, "delete", is_comment ? "Delete comment" : "Delete post",
                                     is_comment ? "Delete this comment?" : "Delete this post with its files and comments?", true);
            }
            append_report_action(b, g, "resolve", exists ? "Keep content, resolve" : "Resolve", NULL, false);
            append_report_action(b, g, "dismiss", "Dismiss", NULL, false);
            cwist_sstring_append(b, "</div>");
        }
        cwist_sstring_append(b, "</section>");
    }

    cwist_sstring *page = render_page("Reports", b->data, dark, "admin", profile_pic, is_mobile);
    cwist_sstring_destroy(b);
    return page;
}

static void append_size(cwist_sstring *b, double bytes) {
    char buf[32];
    if (bytes >= 1024.0 * 1024.0 * 1024.0) snprintf(buf, sizeof(buf), "%.1f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024.0 * 1024.0) snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024.0) snprintf(buf, sizeof(buf), "%.0f KB", bytes / 1024.0);
    else snprintf(buf, sizeof(buf), "%.0f B", bytes);
    cwist_sstring_append(b, buf);
}

static bool attachment_in_view(const char *state, const char *view) {
    if (strcmp(view, "all") == 0) return true;
    if (strcmp(view, "unused") == 0) return strcmp(state, "attached") == 0 || strcmp(state, "orphan") == 0;
    return strcmp(state, view) == 0;
}

cwist_sstring *render_admin_attachments(cJSON *files, const char *view, const char *msg, bool dark,
                                        const char *profile_pic, bool is_mobile) {
    cwist_sstring *b = cwist_sstring_create();
    cwist_sstring_assign(b, "<div class='hero'><h1>Attachments</h1></div>");
    cwist_sstring_append(b, "<p class='board-card-desc'>Every stored file, including the ones attached to posts that the "
                            "<a href='/files'>Files</a> page does not list. <strong>Not in body</strong> files are attached "
                            "to a post but not used in its text (often a re-upload); they still show in the post's attachment "
                            "list. <strong>Orphans</strong> belong to a post that no longer exists.</p>");

    static const char *const tabs[][2] = {{"unused", "Not in body + orphans"}, {"attached", "Not in body"},
                                         {"orphan", "Orphans"}, {"embedded", "Used in posts"},
                                         {"repository", "Files page"}, {"all", "All"}};
    int counts[sizeof(tabs) / sizeof(tabs[0])] = {0};
    double total_bytes = 0;
    cJSON *f = NULL;
    cJSON_ArrayForEach(f, files) {
        const char *state = group_str(f, "state");
        for (size_t i = 0; i < sizeof(tabs) / sizeof(tabs[0]); i++)
            if (attachment_in_view(state, tabs[i][0])) counts[i]++;
        if (attachment_in_view(state, view)) {
            cJSON *sz = cJSON_GetObjectItem(f, "size");
            if (cJSON_IsNumber(sz)) total_bytes += sz->valuedouble;
        }
    }

    cwist_sstring_append(b, "<nav style='display:flex;gap:8px;flex-wrap:wrap;margin-bottom:16px'>");
    for (size_t i = 0; i < sizeof(tabs) / sizeof(tabs[0]); i++) {
        bool cur = strcmp(view, tabs[i][0]) == 0;
        char label[96];
        snprintf(label, sizeof(label), "%s (%d)", tabs[i][1], counts[i]);
        cwist_sstring_append(b, cur ? "<a class='btn' aria-current='page' href='/admin/attachments?view="
                                    : "<a class='btn btn-outline' href='/admin/attachments?view=");
        cwist_sstring_append(b, tabs[i][0]);
        cwist_sstring_append(b, "'>");
        cwist_sstring_append(b, label);
        cwist_sstring_append(b, "</a>");
    }
    cwist_sstring_append(b, "</nav>");

    if (msg) {
        cwist_sstring_append(b, "<div class='alert'>");
        if (strcmp(msg, "none") == 0) cwist_sstring_append(b, "No files were selected.");
        else if (strncmp(msg, "deleted-", 8) == 0) {
            int n = atoi(msg + 8);
            char text[96];
            snprintf(text, sizeof(text), "%d file%s deleted.", n, n == 1 ? "" : "s");
            cwist_sstring_append(b, text);
        } else if (strncmp(msg, "partial-", 8) == 0) {
            cwist_sstring_append(b, "Some files could not be deleted; check the server log.");
        } else {
            cwist_sstring_append(b, "The action failed.");
        }
        cwist_sstring_append(b, "</div>");
    }

    char summary[128];
    int shown = 0;
    for (size_t i = 0; i < sizeof(tabs) / sizeof(tabs[0]); i++)
        if (strcmp(view, tabs[i][0]) == 0) shown = counts[i];
    snprintf(summary, sizeof(summary), "<p style='color:var(--muted);font-size:13px'>%d file%s, ", shown, shown == 1 ? "" : "s");
    cwist_sstring_append(b, summary);
    append_size(b, total_bytes);
    cwist_sstring_append(b, "</p>");

    if (shown == 0) {
        cwist_sstring_append(b, "<p style='color:var(--muted);text-align:center;padding:40px 0'>Nothing here.</p>");
    } else {
        /* Checkboxes sit outside the bulk form (rows hold their own delete
         * forms, and forms cannot nest) and join it through form=. */
        cwist_sstring_append(b, "<form id='att-bulk' action='/admin/attachments/delete' method='post' "
                                "data-confirm='Delete the selected files? Posts that embed them will show broken media.'>"
                                "<input type='hidden' name='view' value='");
        cwist_sstring_append_escaped(b, view);
        cwist_sstring_append(b, "'><button type='submit' class='btn btn-outline' style='color:#c00;border-color:#c00;margin-bottom:12px'>"
                                "Delete selected</button></form>");
        cwist_sstring_append(b, "<div style='display:grid;gap:8px'>");
        cJSON_ArrayForEach(f, files) {
            const char *state = group_str(f, "state");
            if (!attachment_in_view(state, view)) continue;
            char id_buf[32];
            snprintf(id_buf, sizeof(id_buf), "%d", json_int(f, "id", 0));
            cwist_sstring_append(b, "<section class='card' style='display:flex;gap:12px;align-items:center;flex-wrap:wrap;padding:10px 12px'>");
            cwist_sstring_append(b, "<input type='checkbox' form='att-bulk' name='f");
            cwist_sstring_append(b, id_buf);
            cwist_sstring_append(b, "' value='1' aria-label='Select file ");
            cwist_sstring_append(b, id_buf);
            cwist_sstring_append(b, "'><div style='flex:1 1 240px;min-width:0'><div style='overflow-wrap:anywhere'><a href='/file/");
            cwist_sstring_append(b, id_buf);
            cwist_sstring_append(b, "'>");
            cwist_sstring_append_escaped(b, group_str(f, "filename"));
            cwist_sstring_append(b, "</a> <span class='tag'>");
            cwist_sstring_append(b, strcmp(state, "embedded") == 0 ? "Used in post"
                                  : strcmp(state, "attached") == 0 ? "Not in body"
                                  : strcmp(state, "orphan") == 0 ? "Orphan" : "Files page");
            cwist_sstring_append(b, "</span></div><div style='color:var(--muted);font-size:13px;overflow-wrap:anywhere'>#");
            cwist_sstring_append(b, id_buf);
            cwist_sstring_append(b, " &middot; ");
            cJSON *sz = cJSON_GetObjectItem(f, "size");
            append_size(b, cJSON_IsNumber(sz) ? sz->valuedouble : 0);
            cwist_sstring_append(b, " &middot; ");
            cwist_sstring_append_escaped(b, group_str(f, "created_at"));
            const char *who = group_str(f, "username");
            if (who[0]) {
                cwist_sstring_append(b, " &middot; ");
                cwist_sstring_append_escaped(b, who);
            }
            const char *slug = group_str(f, "post_slug");
            if (slug[0]) {
                cwist_sstring_append(b, " &middot; <a href='/post/");
                cwist_sstring_append_escaped(b, slug);
                cwist_sstring_append(b, "'>");
                cwist_sstring_append_escaped(b, group_str(f, "post_title")[0] ? group_str(f, "post_title") : "(untitled)");
                cwist_sstring_append(b, "</a>");
            } else if (strcmp(state, "orphan") == 0) {
                char gone[64];
                snprintf(gone, sizeof(gone), " &middot; post #%d (deleted)", json_int(f, "post_id", 0));
                cwist_sstring_append(b, gone);
            }
            cwist_sstring_append(b, "</div></div>");
            cwist_sstring_append(b, "<form action='/admin/attachments/delete' method='post' style='margin:0' data-confirm='");
            cwist_sstring_append(b, strcmp(state, "embedded") == 0
                                        ? "This file is used in a post body; the post will show broken media. Delete it?"
                                        : "Delete this file?");
            cwist_sstring_append(b, "'><input type='hidden' name='view' value='");
            cwist_sstring_append_escaped(b, view);
            cwist_sstring_append(b, "'><input type='hidden' name='f");
            cwist_sstring_append(b, id_buf);
            cwist_sstring_append(b, "' value='1'><button type='submit' class='btn btn-outline' style='color:#c00;border-color:#c00'>Delete</button></form>");
            cwist_sstring_append(b, "</section>");
        }
        cwist_sstring_append(b, "</div>");
    }

    cwist_sstring *page = render_page("Attachments", b->data, dark, "admin", profile_pic, is_mobile);
    cwist_sstring_destroy(b);
    return page;
}
