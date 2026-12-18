#define _POSIX_C_SOURCE 200809L
#include "handlers.h"
#include "handlers_internal.h"
#include "engine/async_route.h"
#include "engine/flywire.h"
#include "../auth/auth.h"
#include "../crypto/fly_crypto.h"
#include "../db/db.h"
#include "../nats/fly_nats.h"
#include "../render/render.h"
#include "../render/theme.h"
#include "../utils/utils.h"
#include "../utils/image_inline.h"
#include "../config/config.h"
#include "../engine/pool.h"
#include <cwist/core/sstring/sstring.h>
#include <unistd.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/log.h>
#include <cwist/net/http/query.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <ctype.h>
#include <stdatomic.h>
#include <sqlite3.h>
#include <malloc.h>
#define CWIST_INTERCEPT_MALLOC
#include <cwist/core/mem/intercept.h>

bool is_dark(cwist_http_request *req) {
    char theme_name[64] = "light";
    /* Visitors who never toggled get the site's default mode. */
    if (!auth_get_cookie(req, "theme", theme_name, sizeof(theme_name)) || !theme_name[0])
        return strcmp(g_layout_settings.default_mode, "dark") == 0;
    return theme_by_name(theme_name)->dark_family;
}

void redirect(cwist_http_response *res, const char *url) {
    res->status_code = (cwist_http_status_t)302;
    cwist_http_header_add(&res->headers, "Location", url);
    cwist_sstring_assign(res->body, "");
    cwist_http_header_add(&res->headers, "Content-Length", "0");
}

/* Extract scheme://host[:port] from root_url (e.g. https://example.com:8443/).
   Returns a pointer to a static buffer; caller must copy if needed.
   Initialization is guarded by a CAS loop so concurrent callers cannot observe
   a partially written buffer or race during the first write. */
static const char *site_origin(void) {
    static char buf[256];
    static _Atomic int init_state = 0; /* 0=uninit, 1=in-progress, 2=done */

    if (atomic_load_explicit(&init_state, memory_order_acquire) == 2)
        return buf;

    int expected = 0;
    if (atomic_compare_exchange_strong_explicit(
            &init_state, &expected, 1,
            memory_order_acquire, memory_order_relaxed)) {
        const char *url = g_config.root_url;
        if (!url || !url[0]) url = "https://localhost";
        const char *p = strstr(url, "://");
        if (!p) {
            snprintf(buf, sizeof(buf), "%s", url);
        } else {
            p += 3;
            const char *end = p;
            while (*end && *end != '/' && *end != '?' && *end != '#') end++;
            size_t len = (size_t)(end - url);
            if (len >= sizeof(buf)) len = sizeof(buf) - 1;
            memcpy(buf, url, len);
            buf[len] = '\0';
        }
        atomic_store_explicit(&init_state, 2, memory_order_release);
    } else {
        /* Another thread is initializing; wait until it finishes. */
        while (atomic_load_explicit(&init_state, memory_order_acquire) != 2) {
            /* spin; initialization is short */
        }
    }
    return buf;
}

static bool origins_match(const char *a, const char *b) {
    if (!a || !b) return false;
    /* scheme://host are case-insensitive; ports must match exactly. */
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb) return false;
    for (size_t i = 0; i < la; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return false;
    }
    return true;
}

static bool local_or_ip_host(const char *host) {
    if (!host || !host[0]) return true;
    char name[256];
    snprintf(name, sizeof(name), "%s", host);
    char *colon = strrchr(name, ':');
    if (colon && !strchr(colon, ']')) *colon = '\0';
    if (strcasecmp(name, "localhost") == 0) return true;
    bool numeric = true;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (!isdigit(*p) && *p != '.' && *p != ':' && *p != '[' && *p != ']' &&
            !((*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))) {
            numeric = false;
            break;
        }
    }
    return numeric;
}

static bool canonical_redirect_needed(const cwist_http_request *req) {
    if (!req || (req->method != CWIST_HTTP_GET && req->method != CWIST_HTTP_HEAD)) return false;
    const char *host = cwist_http_header_get(req->headers, "Host");
    if (local_or_ip_host(host)) return false;
    const char *origin = site_origin();
    const char *root_host = strstr(origin, "://");
    root_host = root_host ? root_host + 3 : origin;
    if (local_or_ip_host(root_host) || strcasecmp(host, root_host) == 0) return false;
    return true;
}

static bool is_asset_or_sw_path(const char *path) {
    if (!path) return false;
    if (strncmp(path, "/assets/", 8) == 0) return true;
    if (strcmp(path, "/sw.js") == 0 || strncmp(path, "/sw.js?", 7) == 0) return true;
    return false;
}

/* Redirect to the Referer URL only when it is same-origin or a local path,
 * and does not point to a static asset or service worker script.
 * Prevents open-redirect attacks via a forged Referer header. */
void redirect_referer_safe(cwist_http_response *res, const char *referer, const char *fallback) {
    if (referer && referer[0]) {
        if (referer[0] == '/' && referer[1] != '/') {
            if (!is_asset_or_sw_path(referer)) {
                redirect(res, referer);
                return;
            }
        }

        const char *origin = site_origin();
        size_t origin_len = strlen(origin);
        if (strncmp(referer, origin, origin_len) == 0 &&
            (referer[origin_len] == '/' || referer[origin_len] == '\0')) {
            const char *path = referer + origin_len;
            const char *target = (path[0] == '/') ? path : "/";
            if (!is_asset_or_sw_path(target)) {
                redirect(res, target);
                return;
            }
        }

        /* Extract pathname if same-host with alternative scheme/port */
        const char *scheme_sep = strstr(referer, "://");
        if (scheme_sep) {
            const char *host_start = scheme_sep + 3;
            const char *path_start = strchr(host_start, '/');
            if (path_start && path_start[0] == '/' && path_start[1] != '/') {
                if (!is_asset_or_sw_path(path_start)) {
                    redirect(res, path_start);
                    return;
                }
            }
        }
    }
    redirect(res, fallback);
}

char *get_admin_logo(void) {
    const char *logo_url = image_inline_logo();
    return strdup(logo_url ? logo_url : "/assets/img/logo.png");
}

char *get_profile_pic(cwist_db *db, int uid, const char *role) {
    cJSON *user = (uid > 0) ? db_user_get_by_id(db, uid) : NULL;
    if (!user) {
        render_set_nav_notifications(0);
        if (role && strcmp(role, "admin") == 0) {
            render_set_nav_profile("Admin", "@admin");
            return get_admin_logo();
        }
        render_set_nav_profile(NULL, NULL);
        return NULL;
    }

    cJSON *username = cJSON_GetObjectItem(user, "username");
    cJSON *nickname = cJSON_GetObjectItem(user, "nickname");
    const char *uname = (username && username->type == cJSON_String && username->valuestring) ? username->valuestring : "";
    const char *nname = (nickname && nickname->type == cJSON_String && nickname->valuestring) ? nickname->valuestring : "";
    char account[140];
    if (uname[0]) snprintf(account, sizeof(account), "@%s", uname);
    else snprintf(account, sizeof(account), "%s", role && role[0] ? role : "@account");
    render_set_nav_profile(nname[0] ? nname : (uname[0] ? uname : "Profile"), account);
    render_set_nav_notifications(db_notification_unread_count(db, uid));

    cJSON *pp = cJSON_GetObjectItem(user, "profile_pic");
    char *res = NULL;
    if (pp && pp->type == cJSON_String && pp->valuestring[0]) {
        res = strdup(pp->valuestring);
    } else if (role && strcmp(role, "admin") == 0) {
        res = get_admin_logo();
    }
    cJSON_Delete(user);
    return res;
}

void send_html_res(cwist_http_response *res, cwist_sstring *html) {
    cwist_http_header_add(&res->headers, "Content-Type", "text/html; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "private, no-cache, no-store, must-revalidate");
    cwist_http_header_add(&res->headers, "Pragma", "no-cache");
    cwist_http_header_add(&res->headers, "Vary", "Cookie, Authorization, Accept-Encoding");
    if (html) {
        cwist_sstring_assign_len(res->body, html->data, strlen(html->data));
        cwist_sstring_destroy(html);
    } else {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "render error");
    }
    char len_buf[32];
    snprintf(len_buf, sizeof(len_buf), "%zu", res->body->size);
    cwist_http_header_add(&res->headers, "Content-Length", len_buf);
}

/* Confirmation interstitial for mutations that used to be GET routes.
 * Deleting via GET is a CSRF hole (a cross-site link/top-level navigation
 * carries the SameSite=Lax session cookie): the GET now renders this page
 * and only the POST form it contains performs the delete. @p pin_placeholder
 * non-NULL adds a delete-PIN input for anonymous flows. */
void send_delete_confirm_page(cwist_http_request *req, cwist_http_response *res,
                              const char *action, const char *what,
                              const char *pin_placeholder) {
    int uid = 0;
    char role[32] = {0};
    auth_is_logged_in(req, &uid, role, sizeof(role));
    char *pp = get_profile_pic(req->db, uid, role);
    cwist_sstring *b = cwist_sstring_create();
    cwist_sstring_append(b, "<div style='max-width:560px;margin:48px auto;padding:0 16px;text-align:center'>");
    cwist_sstring_append(b, "<h1 style='margin-bottom:12px'>Confirm delete</h1><p style='color:var(--muted);margin-bottom:24px'>");
    cwist_sstring_append_escaped(b, what);
    cwist_sstring_append(b, "</p><form method='post' action='");
    cwist_sstring_append(b, action);
    cwist_sstring_append(b, "' data-confirm='Delete? This action cannot be undone.'>");
    if (pin_placeholder) {
        cwist_sstring_append(b, "<input type='text' name='delete_pin' placeholder='");
        cwist_sstring_append(b, pin_placeholder);
        cwist_sstring_append(b, "' required style='margin-bottom:12px'>");
    }
    cwist_sstring_append(b, "<div style='display:flex;gap:8px;justify-content:center'>");
    cwist_sstring_append(b, "<button type='submit' class='btn'>Delete</button>");
    cwist_sstring_append(b, "<a href='#' class='btn btn-outline' onclick='history.back();return false'>Cancel</a>");
    cwist_sstring_append(b, "</div></form></div>");
    cwist_sstring *page = render_page("Confirm delete", b->data, is_dark(req), role, pp, is_mobile_request(req));
    cwist_sstring_destroy(b);
    free(pp);
    send_html_res(res, page);
}

void send_cached_html_res(cwist_http_response *res, const char *html, size_t len, uint32_t ttl_remaining) {
    (void)ttl_remaining;
    cwist_http_header_add(&res->headers, "Content-Type", "text/html; charset=utf-8");
    cwist_http_header_add(&res->headers, "Cache-Control", "private, no-cache, no-store, must-revalidate");
    cwist_http_header_add(&res->headers, "Pragma", "no-cache");
    cwist_http_header_add(&res->headers, "Vary", "Cookie, Authorization, Accept-Encoding");
    cwist_sstring_assign(res->body, "");
    cwist_sstring_append_len(res->body, html, len);
    char len_buf[32];
    snprintf(len_buf, sizeof(len_buf), "%zu", len);
    cwist_http_header_add(&res->headers, "Content-Length", len_buf);
}

/* Apply the modern security header set consistently. This helper is used both by
   the global middleware (normal routes) and by the 404 error handler (unmatched
   routes), because CWIST may skip middleware when invoking registered error handlers. */
static void apply_security_headers(cwist_http_response *res, bool is_static_asset) {
    cwist_http_header_add(&res->headers, "Strict-Transport-Security", "max-age=31536000; includeSubDomains; preload");
    cwist_http_header_add(&res->headers, "X-Content-Type-Options", "nosniff");
    cwist_http_header_add(&res->headers, "X-Frame-Options", "DENY");
    cwist_http_header_add(&res->headers, "Referrer-Policy", "strict-origin-when-cross-origin");
    cwist_http_header_add(&res->headers, "Cross-Origin-Resource-Policy", is_static_asset ? "cross-origin" : "same-origin");
    cwist_http_header_add(&res->headers, "Cross-Origin-Opener-Policy", "same-origin-allow-popups");
    cwist_http_header_add(&res->headers, "Cross-Origin-Embedder-Policy", "credentialless");
    cwist_http_header_add(&res->headers, "Permissions-Policy",
        "accelerometer=(), camera=(), geolocation=(), gyroscope=(), magnetometer=(), "
        "microphone=(), payment=(), usb=(), interest-cohort=(), browsing-topics=(), "
        "display-capture=(), document-domain=(), encrypted-media=(), fullscreen=(self), "
        "picture-in-picture=(self), publickey-credentials-get=(), screen-wake-lock=(), "
        "web-share=(), xr-spatial-tracking=()");
    cwist_http_header_add(&res->headers, "X-DNS-Prefetch-Control", "off");
    cwist_http_header_add(&res->headers, "Origin-Agent-Cluster", "?1");
    cwist_http_header_add(&res->headers, "X-Permitted-Cross-Domain-Policies", "none");
    cwist_http_header_add(&res->headers, "Accept-CH", "DPR, Width, Viewport-Width");
    cwist_http_header_add(&res->headers, "Critical-CH", "DPR");
    cwist_http_header_add(&res->headers, "Report-To",
        "{\"group\":\"default\",\"max_age\":31536000,\"endpoints\":[{\"url\":\"/api/reports\"}]}");
    cwist_http_header_add(&res->headers, "NEL",
        "{\"report_to\":\"default\",\"max_age\":31536000,\"include_subdomains\":true,\"success_fraction\":0.0,\"failure_fraction\":1.0}");
}

/* Replace the framework's default CSP (if any) with our own policy. */
static void replace_csp(cwist_http_response *res) {
    cwist_http_header_node **cur = &res->headers;
    while (*cur) {
        if (strcmp((*cur)->key->data, "Content-Security-Policy") == 0) {
            cwist_http_header_node *to_remove = *cur;
            *cur = (*cur)->next;
            cwist_sstring_destroy(to_remove->key);
            cwist_sstring_destroy(to_remove->value);
            if (!to_remove->arena_owned) {
                cwist_free(to_remove);
            }
        } else {
            cur = &(*cur)->next;
        }
    }
    char csp[1024];
    snprintf(csp, sizeof(csp),
        "default-src 'self' 'unsafe-inline' 'unsafe-eval' https://cdnjs.cloudflare.com https://cdn.jsdelivr.net https://cdn.plyr.io https://tikzjax.com data: blob:; "
        "script-src 'self' 'unsafe-inline' 'unsafe-eval' https://cdnjs.cloudflare.com https://cdn.jsdelivr.net https://cdn.plyr.io https://tikzjax.com data: blob:; "
        "style-src 'self' 'unsafe-inline' 'unsafe-eval' https://fonts.googleapis.com https://cdn.jsdelivr.net https://cdnjs.cloudflare.com https://cdn.plyr.io https://tikzjax.com data: blob:; "
        "font-src 'self' https://fonts.gstatic.com https://cdn.jsdelivr.net https://tikzjax.com data:; "
        "img-src 'self' blob: data: https:; "
        "media-src 'self' blob: data: https:; "
        "connect-src 'self' https:; "
        "frame-src 'self' https:; "
        "worker-src 'self' blob:; "
        "manifest-src 'self'; "
        "frame-ancestors 'none'; base-uri 'self'; form-action 'self'; object-src 'self' https://latexonline.cc https://texlive.net%s",
        g_config.use_tls ? "; upgrade-insecure-requests" : "");
    cwist_http_header_add(&res->headers, "Content-Security-Policy", csp);
}

int json_int(cJSON *obj, const char *key, int def) {
    if (!obj) return def;
    cJSON *item = cJSON_GetObjectItem(obj, key);
    if (!item) return def;
    if (cJSON_IsNumber(item)) return item->valueint;
    if (cJSON_IsString(item) && item->valuestring) return atoi(item->valuestring);
    return def;
}

const char *json_string_or_empty(cJSON *obj, const char *key) {
    cJSON *item = obj ? cJSON_GetObjectItem(obj, key) : NULL;
    return (item && item->valuestring) ? item->valuestring : "";
}

bool is_author_or_admin(cJSON *post, int uid, const char *role) {
    if (!post) return false;
    if (role && strcmp(role, "admin") == 0) return true;
    int author_id = json_int(post, "user_id", 0);
    return author_id > 0 && author_id == uid;
}

cJSON *board_by_route_key(cwist_db *db, const char *key) {
    if (!key || !key[0]) return NULL;
    errno = 0;
    char *end;
    long id = strtol(key, &end, 10);
    if (errno == 0 && *end == '\0' && id > 0 && id <= INT_MAX) return db_board_get_by_id(db, (int)id);
    return db_board_get_by_slug(db, key);
}

#include <malloc.h>
#include <time.h>

static _Atomic int g_active_requests = 0;
static _Atomic time_t g_last_trim_time = 0;

/* Some CWIST response paths can leave transient binary bytes before the HTML
 * doctype.  Normalize at the final middleware boundary, after the handler has
 * built its response and immediately before the transport serializes it. */
static void strip_html_binary_prefix(cwist_http_response *res) {
    if (!res || !res->body || !res->body->data) return;
    const char *doctype = strstr(res->body->data, "<!doctype html>");
    if (!doctype || doctype == res->body->data) return;

    size_t len = strlen(doctype);
    memmove(res->body->data, doctype, len + 1);
    res->body->size = len;

    cwist_http_header_remove(&res->headers, "Content-Length");
    char length[32];
    snprintf(length, sizeof(length), "%zu", len);
    cwist_http_header_add(&res->headers, "Content-Length", length);
}

/* Offload malloc_trim to a worker thread so the HTTP-serving thread never
 * stalls on the sbrk syscall.  malloc_trim can take tens of milliseconds on
 * large heaps, long enough to cause an HTTP/1.1 keep-alive connection to time
 * out or appear completely blocked to the client.  The 5-second cooldown and
 * active-request guard are preserved; only the execution context changes. */
static void *trim_heap_worker(void *arg) {
    (void)arg;
    malloc_trim(0);
    return NULL;
}

static void maybe_trim_heap(void) {
    int active = atomic_fetch_sub_explicit(&g_active_requests, 1, memory_order_relaxed) - 1;
    if (active != 0) return;

    time_t now = time(NULL);
    time_t last = atomic_load_explicit(&g_last_trim_time, memory_order_relaxed);
    if (now - last < 5) return;

    if (atomic_compare_exchange_strong_explicit(
            &g_last_trim_time, &last, now,
            memory_order_relaxed, memory_order_relaxed)) {
        /* Fire-and-forget: if the pool is exhausted we skip this trim cycle
         * rather than blocking the response path. */
        engine_pool_schedule(trim_heap_worker, NULL, 0x4D414C4C54524D00ULL,
                             TTAK_TASK_DOMAIN_THREAD, 0);
    }
}

static void replica_proxy_handler(cwist_http_request *req, cwist_http_response *res) {
    if (!flywire_proxy_write(req, res)) {
        res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE;
        cwist_sstring_assign(res->status_text, "Primary unreachable");
        cwist_sstring_assign(res->body, "The FlyWire primary could not be reached; try again shortly.");
    }
}

void global_middleware(cwist_http_request *req, cwist_http_response *res, cwist_handler_func next) {
    if (canonical_redirect_needed(req)) {
        char target[2048];
        snprintf(target, sizeof(target), "%s%s%s%s", site_origin(),
                 req->path ? req->path->data : "/",
                 (req->query && req->query->data && req->query->data[0]) ? "?" : "",
                 (req->query && req->query->data) ? req->query->data : "");
        res->status_code = CWIST_HTTP_MOVED_PERMANENTLY;
        cwist_http_header_add(&res->headers, "Location", target);
        cwist_sstring_assign(res->body, "");
        return;
    }
    atomic_fetch_add_explicit(&g_active_requests, 1, memory_order_relaxed);
    /* Start this process's NATS connection on its first request (post-fork). */
    fly_nats_ensure(req->db);
    /* Keep-alive is enabled. The CWIST framework patch fixes the bug that
     * stripped Cookie headers on reused connections, so sessions stay valid
     * across connection reuse. */


    const char *path = (req->path && req->path->data) ? req->path->data : "";
    bool is_static_asset = (strncmp(path, "/assets/", 8) == 0) || strcmp(path, "/sw.js") == 0;

    const char *origin = cwist_http_header_get(req->headers, "Origin");
    const char *site = site_origin();
    if (origin && origin[0]) {
        /* Only echo the Origin back when it matches the configured site origin.
           This avoids leaking credentialed responses to arbitrary third-party sites
           while still allowing same-origin and approved cross-origin requests. */
        if (origins_match(origin, site)) {
            cwist_http_header_add(&res->headers, "Access-Control-Allow-Origin", origin);
            cwist_http_header_add(&res->headers, "Vary", "Origin");
            cwist_http_header_add(&res->headers, "Access-Control-Allow-Credentials", "true");
        } else {
            /* Untrusted origin: allow anonymous read-only access for public assets
               but never allow credentials. Static assets may be hot-linked safely. */
            cwist_http_header_add(&res->headers, "Access-Control-Allow-Origin", "*");
        }
    } else {
        /* No Origin header usually means a same-origin request or non-CORS fetch.
           Advertise the site origin explicitly instead of wildcard so that credentialed
           same-origin requests are unambiguous. */
        cwist_http_header_add(&res->headers, "Access-Control-Allow-Origin", site);
    }
    cwist_http_header_add(&res->headers, "Access-Control-Allow-Methods", "GET, POST, PUT, PATCH, DELETE, OPTIONS, HEAD");
    cwist_http_header_add(&res->headers, "Access-Control-Allow-Headers", "*");
    cwist_http_header_add(&res->headers, "Access-Control-Expose-Headers", "Content-Length, Content-Type, X-Request-Id, X-TASFA-Chunk-Index, X-TASFA-Chunk-Count, X-TASFA-Predicted-Remaining-Ms");
    cwist_http_header_add(&res->headers, "Access-Control-Max-Age", "86400");


    /* Remove any existing Content-Security-Policy header added by the framework
       so that our policy (which allows blob: URLs for img/media) is the only one sent. */
    cwist_http_header_node **cur = &res->headers;
    while (*cur) {
        if (strcmp((*cur)->key->data, "Content-Security-Policy") == 0) {
            cwist_http_header_node *to_remove = *cur;
            *cur = (*cur)->next;
            cwist_sstring_destroy(to_remove->key);
            cwist_sstring_destroy(to_remove->value);
            if (!to_remove->arena_owned) {
                cwist_free(to_remove);
            }
        } else {
            cur = &(*cur)->next;
        }
    }

    /* Static assets (images, js, css, media) do not need a CSP. Adding one can
       confuse Firefox when it evaluates img-src for cached/subresource loads. */
    if (!is_static_asset) {
        replace_csp(res);
    }

    apply_security_headers(res, is_static_asset);

    /* Resource Timing: allow external origins to measure static asset loads without
       exposing sensitive path-level data. Applied only to public static assets. */
    if (is_static_asset) {
        cwist_http_header_add(&res->headers, "Timing-Allow-Origin", "*");
    }

    /* Resource hints for the critical rendering path. Preconnect removes the
     * TCP+TLS handshake latency for third-party fonts and scripts on high-RTT
     * links; dns-prefetch acts as a fallback for older browsers. Fonts are
     * hosted locally now, so the googleapis/jsdelivr hints are gone; gstatic
     * stays because google-fonts.css still pulls Inter/Outfit files from it.
     * Preloading the site logo lets the browser start the image fetch before
     * the HTML parser reaches the footer. */
    if (!is_static_asset) {
        cwist_http_header_add(&res->headers, "Link", "<https://fonts.gstatic.com>; rel=preconnect; crossorigin");
        cwist_http_header_add(&res->headers, "Link", "<https://fonts.gstatic.com>; rel=dns-prefetch; crossorigin");
        cwist_http_header_add(&res->headers, "Link", "<https://cdnjs.cloudflare.com>; rel=preconnect");
        cwist_http_header_add(&res->headers, "Link", "<https://cdnjs.cloudflare.com>; rel=dns-prefetch");
        /* The footer logo renders at 16-24px; preloading the full-res
         * variant ships hundreds of KB on every page and competes with the
         * LCP image on slow links.  Resize the original PNG on demand
         * (the pipeline cannot re-encode its own webp output, so the
         * request must target the source file, not an opt* variant). */
        if (g_config.blog_logo[0] && strncmp(g_config.blog_logo, "data:", 5) != 0) {
            char logo_link[448];
            snprintf(logo_link, sizeof(logo_link), "</assets/img/%s?w=128&h=128>; rel=preload; as=image; fetchpriority=low",
                     g_config.blog_logo);
            cwist_http_header_add(&res->headers, "Link", logo_link);
        }
        if (g_config.use_rss) {
            char rss_link[320];
            snprintf(rss_link, sizeof(rss_link), "</rss.xml>; rel=alternate; type=\"application/rss+xml\"; title=\"%s RSS\"",
                     g_config.title[0] ? g_config.title : "Fly Board");
            cwist_http_header_add(&res->headers, "Link", rss_link);
        }
    }

    if (req->method == CWIST_HTTP_OPTIONS) {
        res->status_code = CWIST_HTTP_NO_CONTENT;
        cwist_sstring_assign(res->body, "");
        maybe_trim_heap();
        return;
    }

    /* FlyWire replica mode: writes are transparently forwarded to the
     * primary (write-through proxy) so the replica behaves like the main
     * site behind a shared hostname. Local flywire endpoints stay on the
     * replica. When the primary cannot be reached, fall back to 503.
     *
     * A few legacy mutations are GET routes (/post/delete/:id and friends):
     * they must be proxied too, otherwise the delete lands on the replica's
     * copy, never reaches the primary, and the next sync re-applies the row
     * from the primary's journal - the deletion silently "does not work". */
    bool mutating_get = (strncmp(path, "/post/delete/", 13) == 0 ||
                         strncmp(path, "/board/", 7) == 0) && strstr(path, "/delete") != NULL;
    if (!mutating_get && strncmp(path, "/comment/", 9) == 0 && strstr(path, "/delete") != NULL)
        mutating_get = true;
    if (flywire_write_fenced() &&
        (req->method != CWIST_HTTP_GET || mutating_get) &&
        req->method != CWIST_HTTP_HEAD &&
        strncmp(path, "/flywire/", 9) != 0) {
        /* Primary without a confirmed majority, or handing the role back:
         * refuse writes rather than accept ones the cluster may drop. */
        res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE;
        cwist_sstring_assign(res->status_text, "Read-only during failover");
        cwist_http_header_add(&res->headers, "Retry-After", "10");
        cwist_sstring_assign(res->body, "The site is briefly read-only while FlyWire confirms or moves the primary role; try again shortly.");
        maybe_trim_heap();
        return;
    }
    if (flywire_is_replica() &&
        (req->method != CWIST_HTTP_GET || mutating_get) &&
        req->method != CWIST_HTTP_HEAD &&
        strncmp(path, "/flywire/", 9) != 0) {
        /* The proxy blocks for a full round trip to the primary (seconds
         * for a TASFA chunk), so run it on a request worker, never on the
         * reactor thread that multiplexes every other connection. Chunk
         * POSTs take the bulk lane like they do on the primary. */
        engine_async_run(req, res, replica_proxy_handler, strcmp(path, "/file/upload") == 0);
        maybe_trim_heap();
        return;
    }

    const char *m = cwist_http_method_to_string(req->method);
    const char *p = (req->path && req->path->data) ? req->path->data : "?";
    CWIST_LOG_DEBUG("%s %s", m ? m : "?", p ? p : "?");

    /* The router only registers GET routes, so a bare HEAD (crawlers, health
     * checks, PageSpeed probes) used to 404.  Route it as GET, then restore
     * the method afterwards so the HEAD post-processing below still strips
     * the body.  The marker header lets handlers skip GET side effects such
     * as view counting. */
    bool head_rewrite = (req->method == CWIST_HTTP_HEAD);
    if (head_rewrite) {
        req->method = CWIST_HTTP_GET;
        cwist_http_header_add(&req->headers, "X-Fly-Head-Rewrite", "1");
    }

    next(req, res);

    /* A deferred response has no body yet; the request worker runs the
     * post-processing below once the handler has filled it in. */
    if (res->deferred) return;
    global_middleware_finish(req, res);
}

void global_middleware_finish(cwist_http_request *req, cwist_http_response *res) {
    const char *path = (req->path && req->path->data) ? req->path->data : "";
    bool is_static_asset = (strncmp(path, "/assets/", 8) == 0) || strcmp(path, "/sw.js") == 0;

    if (cwist_http_header_get(req->headers, "X-Fly-Head-Rewrite")) req->method = CWIST_HTTP_HEAD;

    strip_html_binary_prefix(res);

    /* CWIST advertises HTTP/3 on the listening port and leaves an Alt-Svc
     * the app already set alone; a NAT'd node advertises its public port. */
    if (g_config.use_http3 && g_config.h3_advertise_port > 0 &&
        !cwist_http_header_get(res->headers, "Alt-Svc")) {
        char alt_svc[48];
        snprintf(alt_svc, sizeof(alt_svc), "h3=\":%d\"; ma=86400", g_config.h3_advertise_port);
        cwist_http_header_add(&res->headers, "Alt-Svc", alt_svc);
    }

    /* Post-processing: ensure HEAD responses never carry a body. Keep the
       Content-Length header so the client knows the GET representation size. */
    if (req->method == CWIST_HTTP_HEAD) {
        cwist_sstring_assign(res->body, "");
        if (res->use_file_stream) {
            if (res->file_stream_fd >= 0) close(res->file_stream_fd);
            res->file_stream_fd = -1;
            res->use_file_stream = false;
            res->file_stream_auto_close = false;
        }
    }

    /* For missing image assets, return a valid 1x1 transparent PNG body
       instead of a text/plain 404. This avoids Firefox MIME/decoding mismatch
       logs and lets the page render a clean broken-image placeholder. */
    if (res->status_code == CWIST_HTTP_NOT_FOUND && req->method == CWIST_HTTP_GET) {
        const char *path2 = (req->path && req->path->data) ? req->path->data : "";
        bool is_image_path = (strncmp(path2, "/assets/img/", 12) == 0) ||
                             (strncmp(path2, "/assets/uploads/", 16) == 0) ||
                             (strncmp(path2, "/assets/profile/", 16) == 0);
        if (!is_image_path) {
            /* Only treat the request as an image fetch when an image is the
               preferred response type. Browser page navigations send Accept
               headers that list image/avif,image/webp after text/html; a 404
               on such a navigation must stay a normal HTML error page, not
               silently become a 1x1 transparent PNG (a white dot in the tab). */
            const char *accept = cwist_http_header_get(req->headers, "Accept");
            if (accept) {
                while (*accept == ' ' || *accept == '\t') accept++;
                is_image_path = strncmp(accept, "image/", 6) == 0;
            }
        }
        if (is_image_path) {
            static const unsigned char empty_png[67] = {
                0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A,0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
                0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x08,0x06,0x00,0x00,0x00,0x1F,0x15,0xC4,
                0x89,0x00,0x00,0x00,0x0A,0x49,0x44,0x41,0x54,0x78,0x9C,0x63,0x60,0x00,0x00,0x00,
                0x02,0x00,0x01,0x73,0x75,0x01,0x18,0x00,0x00,0x00,0x00,0x49,0x45,0x4E,0x44,0xAE,
                0x42,0x60,0x82
            };
            cwist_http_header_remove(&res->headers, "Content-Type");
            cwist_http_header_remove(&res->headers, "Content-Length");
            cwist_http_header_remove(&res->headers, "Cache-Control");
            cwist_http_header_add(&res->headers, "Content-Type", "image/png");
            cwist_http_header_add(&res->headers, "Cache-Control", "no-store, no-cache, must-revalidate");
            char len_buf[8];
            snprintf(len_buf, sizeof(len_buf), "%zu", sizeof(empty_png));
            cwist_http_header_add(&res->headers, "Content-Length", len_buf);
            cwist_sstring_assign(res->body, "");
            cwist_sstring_append_len(res->body, (const char *)empty_png, sizeof(empty_png));
        }
    }

    /* Static assets may be served with compression; tell caches to vary on Accept-Encoding. */
    if (is_static_asset) {
        cwist_http_header_add(&res->headers, "Vary", "Accept-Encoding");
    }

    /* SEO / crawler directives: index normal pages and static assets, noindex errors. */
    if (res->status_code >= 400) {
        cwist_http_header_add(&res->headers, "X-Robots-Tag", "noindex, nofollow");
    } else {
        cwist_http_header_add(&res->headers, "X-Robots-Tag", "all");
    }

    maybe_trim_heap();
}

void handler_sw_js(cwist_http_request *req, cwist_http_response *res) {
    if (!send_cached_file_response(req, res, "public/sw.js",
                                   "application/javascript; charset=utf-8",
                                   "no-cache", NULL)) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
    }
}

/* Serve static JS/CSS through send_cached_file_response so high-RTT clients
 * get pre-compressed (zstd/br/gzip) immutable assets over HTTP/2 and HTTP/3.
 * CWIST's built-in static directory helper bypasses the compression cache. */
static bool safe_static_filename(const char *name) {
    return is_safe_filename_segment(name);
}

void handler_static_js(cwist_http_request *req, cwist_http_response *res) {
    const char *filename = cwist_query_map_get(req->path_params, "filename");
    if (!safe_static_filename(filename)) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        return;
    }
    char path[PATH_MAX];
    /* Serve the terser-minified sibling when present (committed to the
     * repo); the URL stays the same so existing ?v= cache-busting and
     * immutable caching keep working - old cached copies are the same
     * code, just unminified. */
    size_t fn_len = strlen(filename);
    bool served = false;
    if (fn_len > 3 && strcmp(filename + fn_len - 3, ".js") == 0) {
        char min_path[PATH_MAX];
        if (snprintf(min_path, sizeof(min_path), "public/js/%.*s.min.js", (int)(fn_len - 3), filename) < (int)sizeof(min_path) &&
            path_is_within_dir("public/js", min_path) &&
            access(min_path, R_OK) == 0) {
            served = send_cached_file_response(req, res, min_path,
                                               "application/javascript; charset=utf-8",
                                               "public, max-age=31536000, immutable", NULL);
        }
    }
    if (!served) {
        int n = snprintf(path, sizeof(path), "public/js/%s", filename);
        if (n < 0 || (size_t)n >= sizeof(path) || !path_is_within_dir("public/js", path)) {
            res->status_code = CWIST_HTTP_NOT_FOUND;
            return;
        }
        const char *mime = (fn_len > 5 && strcmp(filename + fn_len - 5, ".wasm") == 0)
                           ? "application/wasm"
                           : "application/javascript; charset=utf-8";
        served = send_cached_file_response(req, res, path, mime,
                                           "public, max-age=31536000, immutable", NULL);
    }
    if (!served) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
    }
}

void handler_static_font(cwist_http_request *req, cwist_http_response *res) {
    const char *filename = cwist_query_map_get(req->path_params, "filename");
    if (!safe_static_filename(filename)) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        return;
    }
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "public/fonts/%s", filename);
    if (n < 0 || (size_t)n >= sizeof(path) || !path_is_within_dir("public/fonts", path) ||
        !send_cached_file_response(req, res, path,
                                   "font/woff2",
                                   "public, max-age=31536000, immutable", NULL)) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
    }
}

void handler_static_css(cwist_http_request *req, cwist_http_response *res) {
    const char *filename = cwist_query_map_get(req->path_params, "filename");
    if (!safe_static_filename(filename)) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        return;
    }
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "public/css/%s", filename);
    if (n < 0 || (size_t)n >= sizeof(path) || !path_is_within_dir("public/css", path) ||
        !send_cached_file_response(req, res, path,
                                   "text/css; charset=utf-8",
                                   "public, max-age=31536000, immutable", NULL)) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
    }
}

void handler_tasfa_stream_placeholder(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_NO_CONTENT;
    cwist_http_header_add(&res->headers, "Cache-Control", "no-store");
    cwist_http_header_add(&res->headers, "Content-Type", "application/octet-stream");
    cwist_sstring_assign(res->body, "");
}

/* CWIST does not route HEAD to GET handlers, so static asset HEAD requests
   (used by some caches and Firefox pre-checks) would otherwise return 404.
   Dispatch them to the matching GET handler and strip the body below. */
void handler_not_found(cwist_http_request *req, cwist_http_response *res, cwist_http_status_t status) {
    (void)status;
    /* cwist matches routes by exact method and only runs the middleware chain
     * after a match, so HEAD on any GET route lands here.  Re-dispatch once
     * as GET through the normal router (the marker headers guard against
     * recursion and let handlers skip GET side effects like view counting),
     * then strip the body per HEAD semantics.  This replaces the previous
     * hardcoded list of asset paths that needed individual HEAD shims. */
    if (req->method == CWIST_HTTP_HEAD &&
        !cwist_http_header_get(req->headers, "X-Fly-Head-Redispatch")) {
        cwist_http_header_add(&req->headers, "X-Fly-Head-Redispatch", "1");
        cwist_http_header_add(&req->headers, "X-Fly-Head-Rewrite", "1");
        req->method = CWIST_HTTP_GET;
        cwist_app_dispatch(req->app, req, res);
        req->method = CWIST_HTTP_HEAD;
        cwist_sstring_assign(res->body, "");
        if (res->use_file_stream) {
            if (res->file_stream_fd >= 0) close(res->file_stream_fd);
            res->file_stream_fd = -1;
            res->use_file_stream = false;
            res->file_stream_auto_close = false;
        }
        return;
    }

    res->status_code = CWIST_HTTP_NOT_FOUND;
    cwist_sstring_assign(res->status_text, "Not Found");
    cwist_http_header_add(&res->headers, "Cache-Control", "no-store, no-cache, must-revalidate");
    /* Error handlers may run outside the global middleware, so ensure the full
       security header set and CSP are applied to HTML 404 responses as well. */
    replace_csp(res);
    apply_security_headers(res, false);
    cwist_sstring_assign(res->body, "Not found");
}

/* render_file_detail declared in render.h */
