#define _POSIX_C_SOURCE 200809L
#include "render.h"
#include "render_internal.h"
#include "theme.h"
#include <limits.h>
#include "config/config.h"
#include "engine/community.h"
#include "engine/bdr.h"
#include "utils/image_inline.h"
#include "utils/image_invert.h"
#include <cwist/core/html/builder.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/sstring/sstring.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <sys/stat.h>
#include <pthread.h>

/* Process-lifetime asset strings stay outside thread-local GC. */
#define malloc cwist_malloc
#include "core/fly_alloc.h"
#define calloc fly_calloc_untracked
#define realloc cwist_realloc
#define free cwist_free

/* The footer logo renders in a ~24x16 CSS slot; request a 64px variant so
 * high-DPI clients do not download the full-resolution original. The theme
 * toggle swaps src to the data-img-* URLs verbatim, so those get the same
 * treatment. */
static const char *footer_logo_sized(const char *url, char *buf, size_t buf_len) {
    if (url && strncmp(url, "/assets/img/", 12) == 0 && !strchr(url, '?'))
        snprintf(buf, buf_len, "%s?w=64&h=64", url);
    else
        snprintf(buf, buf_len, "%s", url ? url : "");
    return buf;
}

/* Inlined static asset cache. Page-critical scripts, the current highlight
 * theme, and the font-face stylesheets are embedded directly so the first
 * render does not block on extra high-RTT round trips. Larger libraries
 * (highlight.js, KaTeX, TASFA) and the actual font files are served as
 * separate cached files so the browser can reuse them across navigations. */
typedef struct {
    char *jwt_js;
    char *svg_invert_js;
    char *layout_js;
    char *font_css;          /* google-fonts.css (large; kept external by default) */
    char *font_css_small;    /* pretendard.css + d2coding.css (small; inlined) */
    /* Optional CDN libraries that can be inlined when FLYBOARD_INLINE_CDN is set */
    char *highlight_light_css;
    char *highlight_dark_css;
    char *highlight_monodraw_light_css;
    char *highlight_monodraw_dark_css;
    char *highlight_js;
    char *highlight_fortran_js;
    char *highlight_prolog_js;
    char *highlight_erlang_js;
    char *highlight_elixir_js;
    char *highlight_elm_js;
    char *highlight_haskell_js;
    char *highlight_ocaml_js;
    char *highlight_scheme_js;
    char *highlight_lisp_js;
    char *highlight_clojure_js;
    char *highlight_vhdl_js;
    char *highlight_verilog_js;
    char *highlight_matlab_js;
    char *highlight_r_js;
    char *highlight_perl_js;
    char *highlight_groovy_js;
    char *highlight_nix_js;
    char *highlight_x86asm_js;
    char *highlight_llvm_js;
    char *highlight_sparql_js;
    char *highlight_brainfuck_js;
    char *highlight_freedesktop_js;
    char *katex_js;
    char *katex_css;
} inline_assets_t;

static inline_assets_t g_inline_assets;
static pthread_once_t g_inline_assets_once = PTHREAD_ONCE_INIT;

static char *read_file_to_string(const char *path);
static char *read_js_asset(const char *path);

static char *concat_two_files(const char *a, const char *b);

static void load_inline_assets(void) {
    g_inline_assets.jwt_js            = read_js_asset("public/js/jwt.js");
    g_inline_assets.svg_invert_js     = read_js_asset("public/js/svg-invert.js");
    g_inline_assets.layout_js         = read_js_asset("public/js/layout.js");
    /* Split font CSS: the Google Fonts file is large and font-heavy, so keep it
     * as a separate cached request.  Only the small local fallback font CSS is
     * inlined into the first payload. */
    g_inline_assets.font_css          = read_file_to_string("public/css/google-fonts.css");
    g_inline_assets.font_css_small    = concat_two_files("public/css/pretendard.css",
                                                           "public/css/d2coding.css");
    g_inline_assets.highlight_light_css = read_file_to_string("public/inline_assets/highlight-light.css");
    g_inline_assets.highlight_dark_css  = read_file_to_string("public/inline_assets/highlight-dark.css");
    g_inline_assets.highlight_monodraw_light_css = read_file_to_string("public/css/hljs-monodraw-light.css");
    g_inline_assets.highlight_monodraw_dark_css  = read_file_to_string("public/css/hljs-monodraw-dark.css");
    g_inline_assets.highlight_js        = read_js_asset("public/inline_assets/highlight.js");
    g_inline_assets.highlight_fortran_js  = read_js_asset("public/inline_assets/highlight-fortran.js");
    g_inline_assets.highlight_prolog_js   = read_js_asset("public/inline_assets/highlight-prolog.js");
    g_inline_assets.highlight_erlang_js   = read_js_asset("public/inline_assets/highlight-erlang.js");
    g_inline_assets.highlight_elixir_js   = read_js_asset("public/inline_assets/highlight-elixir.js");
    g_inline_assets.highlight_elm_js      = read_js_asset("public/inline_assets/highlight-elm.js");
    g_inline_assets.highlight_haskell_js  = read_js_asset("public/inline_assets/highlight-haskell.js");
    g_inline_assets.highlight_ocaml_js    = read_js_asset("public/inline_assets/highlight-ocaml.js");
    g_inline_assets.highlight_scheme_js   = read_js_asset("public/inline_assets/highlight-scheme.js");
    g_inline_assets.highlight_lisp_js     = read_js_asset("public/inline_assets/highlight-lisp.js");
    g_inline_assets.highlight_clojure_js  = read_js_asset("public/inline_assets/highlight-clojure.js");
    g_inline_assets.highlight_vhdl_js     = read_js_asset("public/inline_assets/highlight-vhdl.js");
    g_inline_assets.highlight_verilog_js  = read_js_asset("public/inline_assets/highlight-verilog.js");
    g_inline_assets.highlight_matlab_js   = read_js_asset("public/inline_assets/highlight-matlab.js");
    g_inline_assets.highlight_r_js        = read_js_asset("public/inline_assets/highlight-r.js");
    g_inline_assets.highlight_perl_js     = read_js_asset("public/inline_assets/highlight-perl.js");
    g_inline_assets.highlight_groovy_js   = read_js_asset("public/inline_assets/highlight-groovy.js");
    g_inline_assets.highlight_nix_js      = read_js_asset("public/inline_assets/highlight-nix.js");
    g_inline_assets.highlight_x86asm_js   = read_js_asset("public/inline_assets/highlight-x86asm.js");
    g_inline_assets.highlight_llvm_js     = read_js_asset("public/inline_assets/highlight-llvm.js");
    g_inline_assets.highlight_sparql_js   = read_js_asset("public/inline_assets/highlight-sparql.js");
    g_inline_assets.highlight_brainfuck_js= read_js_asset("public/inline_assets/highlight-brainfuck.js");
    g_inline_assets.highlight_freedesktop_js = read_js_asset("public/inline_assets/highlight-freedesktop.js");
    g_inline_assets.katex_js              = read_js_asset("public/inline_assets/katex.js");
    g_inline_assets.katex_css             = read_file_to_string("public/inline_assets/katex.css");
}

static char *concat_two_files(const char *a, const char *b) {
    char *fa = read_file_to_string(a);
    char *fb = read_file_to_string(b);
    size_t la = fa ? strlen(fa) : 0;
    size_t lb = fb ? strlen(fb) : 0;
    if (la + lb == 0) {
        free(fa); free(fb);
        return NULL;
    }
    char *out = (char *)malloc(la + lb + 1);
    if (!out) { free(fa); free(fb); return NULL; }
    size_t pos = 0;
    if (fa) { memcpy(out + pos, fa, la); pos += la; free(fa); }
    if (fb) { memcpy(out + pos, fb, lb); pos += lb; free(fb); }
    out[pos] = '\0';
    return out;
}

static inline_assets_t *get_inline_assets(void) {
    pthread_once(&g_inline_assets_once, load_inline_assets);
    return &g_inline_assets;
}

static bool env_flag_on(const char *name) {
    const char *env = getenv(name);
    return env && (strcmp(env, "1") == 0 || strcasecmp(env, "true") == 0 || strcasecmp(env, "on") == 0);
}

static bool inline_all_enabled(void)     { return env_flag_on("FLYBOARD_INLINE_ALL_ASSETS"); }
static bool inline_shell_enabled(void)   { return inline_all_enabled() || env_flag_on("FLYBOARD_INLINE_SHELL"); }
static bool inline_cdn_enabled(void)     { return inline_all_enabled() || env_flag_on("FLYBOARD_INLINE_CDN"); }

static size_t inline_max_asset_size(void) {
    const char *env = getenv("FLYBOARD_INLINE_MAX_ASSET_SIZE");
    if (env) {
        long val = strtol(env, NULL, 10);
        if (val > 0) return (size_t)val;
    }
    return 64 * 1024; /* keep each inlined script/style chunk under ~64 KiB */
}

static bool inline_asset_fits(const char *asset) {
    if (!asset || !asset[0]) return false;
    return strlen(asset) <= inline_max_asset_size();
}

static __thread char g_nav_profile_name[128];
static __thread char g_nav_profile_account[128];
static __thread int g_nav_notif_count = 0;
static __thread render_page_meta g_page_meta;
static __thread bool g_page_meta_set = false;

void render_set_page_meta(const render_page_meta *meta) {
    if (meta) {
        g_page_meta = *meta;
        g_page_meta_set = true;
    } else {
        memset(&g_page_meta, 0, sizeof(g_page_meta));
        g_page_meta_set = false;
    }
}

/* Absolute URL for @p path under root_url; left root-relative when no
 * root_url is configured. */
static void page_abs_url(char *out, size_t out_size, const char *path) {
    if (!path) { out[0] = '\0'; return; }
    if (strncmp(path, "http://", 7) == 0 || strncmp(path, "https://", 8) == 0) {
        snprintf(out, out_size, "%s", path);
        return;
    }
    size_t rl = strlen(g_config.root_url);
    if (rl > 0 && g_config.root_url[rl - 1] == '/') rl--;
    snprintf(out, out_size, "%.*s%s", (int)rl, g_config.root_url, path);
}

/* "YYYY-MM-DD HH:MM:SS" (UTC) -> "YYYY-MM-DDTHH:MM:SSZ". */
static void page_iso_time(char *out, size_t out_size, const char *t) {
    if (!t || strlen(t) < 19) { out[0] = '\0'; return; }
    snprintf(out, out_size, "%.10sT%.8sZ", t, t + 11);
}

static void head_meta(cwist_html_element_t *head, const char *attr, const char *name, const char *content) {
    if (!content || !content[0]) return;
    cwist_html_element_t *m = cwist_html_element_create("meta");
    cwist_html_element_add_attr(m, attr, name);
    cwist_html_element_add_attr(m, "content", content);
    cwist_html_element_add_child(head, m);
}

static void head_link(cwist_html_element_t *head, const char *rel, const char *type, const char *title, const char *href) {
    cwist_html_element_t *l = cwist_html_element_create("link");
    cwist_html_element_add_attr(l, "rel", rel);
    if (type) cwist_html_element_add_attr(l, "type", type);
    if (title) cwist_html_element_add_attr(l, "title", title);
    cwist_html_element_add_attr(l, "href", href);
    cwist_html_element_add_child(head, l);
}

/* schema.org BlogPosting for article pages. '<' is written as \u003c so the
 * JSON can never close its <script> element. */
static void append_article_jsonld(cwist_sstring *out, const render_page_meta *pm, const char *title) {
    if (!pm->og_type || strcmp(pm->og_type, "article") != 0) return;
    char buf[1024];
    cJSON *ld = cJSON_CreateObject();
    cJSON_AddStringToObject(ld, "@context", "https://schema.org");
    cJSON_AddStringToObject(ld, "@type", "BlogPosting");
    cJSON_AddStringToObject(ld, "headline", title ? title : "");
    if (pm->description && pm->description[0]) cJSON_AddStringToObject(ld, "description", pm->description);
    if (pm->canonical_path) {
        page_abs_url(buf, sizeof(buf), pm->canonical_path);
        cJSON_AddStringToObject(ld, "url", buf);
        cJSON_AddStringToObject(ld, "mainEntityOfPage", buf);
    }
    if (pm->image && pm->image[0]) {
        page_abs_url(buf, sizeof(buf), pm->image);
        cJSON_AddStringToObject(ld, "image", buf);
    }
    page_iso_time(buf, sizeof(buf), pm->published);
    if (buf[0]) cJSON_AddStringToObject(ld, "datePublished", buf);
    page_iso_time(buf, sizeof(buf), pm->modified && pm->modified[0] ? pm->modified : pm->published);
    if (buf[0]) cJSON_AddStringToObject(ld, "dateModified", buf);
    if (pm->author && pm->author[0]) {
        cJSON *a = cJSON_AddObjectToObject(ld, "author");
        cJSON_AddStringToObject(a, "@type", "Person");
        cJSON_AddStringToObject(a, "name", pm->author);
    }
    if (pm->lang && pm->lang[0]) cJSON_AddStringToObject(ld, "inLanguage", pm->lang);
    cJSON *pub = cJSON_AddObjectToObject(ld, "publisher");
    cJSON_AddStringToObject(pub, "@type", "Organization");
    cJSON_AddStringToObject(pub, "name", g_config.title[0] ? g_config.title : "Fly Board");
    if (pm->tags && cJSON_GetArraySize(pm->tags) > 0) {
        cwist_sstring *kw = cwist_sstring_create();
        cJSON *t = NULL;
        cJSON_ArrayForEach(t, pm->tags) {
            if (!cJSON_IsString(t)) continue;
            if (kw->size) cwist_sstring_append(kw, ", ");
            cwist_sstring_append(kw, t->valuestring);
        }
        if (kw->size) cJSON_AddStringToObject(ld, "keywords", kw->data);
        cwist_sstring_destroy(kw);
    }
    char *json = cJSON_PrintUnformatted(ld);
    cJSON_Delete(ld);
    if (!json) return;
    cwist_sstring_append(out, "<script type=\"application/ld+json\">");
    for (const char *p = json; *p; p++) {
        if (*p == '<') cwist_sstring_append(out, "\\u003c");
        else cwist_sstring_append_len(out, p, 1);
    }
    cwist_sstring_append(out, "</script>");
    cwist_free(json);
}

static char *read_file_to_string(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        fclose(f);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)st.st_size + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)st.st_size, f);
    fclose(f);
    if (n != (size_t)st.st_size) { free(buf); return NULL; }
    buf[n] = '\0';
    return buf;
}

/* Read a JavaScript asset, preferring the terser-minified "<name>.min.js"
 * sibling when it exists (checked into the repo; refreshed by
 * tools/prepare_assets.py when a minifier is available).  Falls back to
 * the original file so builds without the .min.js files keep working. */
static char *read_js_asset(const char *path) {
    char min_path[PATH_MAX];
    size_t len = strlen(path);
    if (len > 3 && strcmp(path + len - 3, ".js") == 0 &&
        snprintf(min_path, sizeof(min_path), "%.*s.min.js", (int)(len - 3), path) < (int)sizeof(min_path)) {
        struct stat st;
        if (stat(min_path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            char *min = read_file_to_string(min_path);
            if (min) return min;
        }
    }
    return read_file_to_string(path);
}

static char *read_custom_font_css(const char *path) {
    static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    static char cached_path[320];
    static time_t cached_mtime;
    static off_t cached_size;
    static char *cached_body;

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return NULL;

    pthread_mutex_lock(&mtx);
    if (cached_body && strcmp(cached_path, path) == 0 &&
        cached_mtime == st.st_mtime && cached_size == st.st_size) {
        char *copy = strdup(cached_body);
        pthread_mutex_unlock(&mtx);
        return copy;
    }
    pthread_mutex_unlock(&mtx);

    char *body = read_file_to_string(path);
    if (!body) return NULL;
    pthread_mutex_lock(&mtx);
    char *stored = strdup(body);
    if (stored) {
        snprintf(cached_path, sizeof(cached_path), "%s", path);
        cached_mtime = st.st_mtime;
        cached_size = st.st_size;
        free(cached_body);
        cached_body = stored;
    }
    pthread_mutex_unlock(&mtx);
    return body;
}

static bool body_needs_highlight(const char *html) {
    return html && strstr(html, "<code class=\"language-") != NULL;
}

static bool body_needs_katex(const char *html) {
    return html && (strstr(html, "class=\"math-block\"") != NULL ||
                    strstr(html, "class=\"math-inline\"") != NULL ||
                    strstr(html, "class=\"tikz-block\"") != NULL ||
                    strstr(html, "class=\"language-tikz\"") != NULL);
}

void render_set_nav_profile(const char *display_name, const char *account_name) {
    if (display_name && display_name[0]) {
        snprintf(g_nav_profile_name, sizeof(g_nav_profile_name), "%s", display_name);
    } else {
        g_nav_profile_name[0] = '\0';
    }

    if (account_name && account_name[0]) {
        snprintf(g_nav_profile_account, sizeof(g_nav_profile_account), "%s", account_name);
    } else {
        g_nav_profile_account[0] = '\0';
    }
}

void render_set_nav_notifications(int unread_count) {
    g_nav_notif_count = unread_count > 0 ? unread_count : 0;
}

/* Bell icon link to /notifications with an unread-count badge.  The icon is
 * a flat stroke SVG (currentColor) so it matches the rest of the UI instead
 * of the platform's 3D emoji; the badge only appears when there are unread
 * notifications. */
static cwist_html_element_t *notif_bell_link(int count, const char *extra_class) {
    cwist_html_element_t *bell = cwist_html_element_create("a");
    cwist_html_element_add_attr(bell, "href", "/notifications");
    cwist_html_element_add_attr(bell, "aria-label", "알림");
    cwist_html_element_add_class(bell, "nav-item notif-bell");
    if (extra_class) cwist_html_element_add_class(bell, extra_class);
    cwist_html_element_t *icon = cwist_html_element_create("svg");
    cwist_html_element_add_class(icon, "notif-bell-icon");
    cwist_html_element_add_attr(icon, "width", "18");
    cwist_html_element_add_attr(icon, "height", "18");
    cwist_html_element_add_attr(icon, "viewBox", "0 0 24 24");
    cwist_html_element_add_attr(icon, "fill", "none");
    cwist_html_element_add_attr(icon, "stroke", "currentColor");
    cwist_html_element_add_attr(icon, "stroke-width", "2");
    cwist_html_element_add_attr(icon, "stroke-linecap", "round");
    cwist_html_element_add_attr(icon, "stroke-linejoin", "round");
    cwist_html_element_add_attr(icon, "aria-hidden", "true");
    cwist_html_element_t *p1 = cwist_html_element_create("path");
    cwist_html_element_add_attr(p1, "d", "M18 8A6 6 0 0 0 6 8c0 7-3 9-3 9h18s-3-2-3-9");
    cwist_html_element_add_child(icon, p1);
    cwist_html_element_t *p2 = cwist_html_element_create("path");
    cwist_html_element_add_attr(p2, "d", "M13.73 21a2 2 0 0 1-3.46 0");
    cwist_html_element_add_child(icon, p2);
    cwist_html_element_add_child(bell, icon);
    if (count > 0) {
        cwist_html_element_t *badge = cwist_html_element_create("span");
        cwist_html_element_add_class(badge, "notif-badge");
        char cnt[16];
        if (count > 99) snprintf(cnt, sizeof(cnt), "99+");
        else snprintf(cnt, sizeof(cnt), "%d", count);
        cwist_html_element_set_text(badge, cnt);
        cwist_html_element_add_child(bell, badge);
    }
    return bell;
}

/* The hero background is the LCP element but its URL is only known once the
 * body is rendered; lift the exact src into a head preload so the browser
 * starts the fetch before it parses the body. */
static void append_hero_preload(cwist_sstring *head, const char *body_html) {
    if (!body_html) return;
    const char *hero = strstr(body_html, "class='hero-bg'");
    if (!hero) return;
    const char *src = strstr(hero, "src='");
    if (!src) return;
    src += 5;
    const char *end = strchr(src, '\'');
    if (!end || end == src || (size_t)(end - src) >= 512) return;
    char url[512];
    memcpy(url, src, (size_t)(end - src));
    url[end - src] = '\0';
    if (strncmp(url, "/assets/", 8) != 0 && strncmp(url, "data:", 5) != 0) return;
    cwist_sstring_append(head, "<link rel=\"preload\" as=\"image\" href=\"");
    cwist_sstring_append_escaped(head, url);
    cwist_sstring_append(head, "\" fetchpriority=\"high\">");
}

cwist_sstring *render_page(const char *title, const char *body_html, bool dark, const char *user_role, const char *profile_pic, bool is_mobile) {

    /* Consume and reset the per-request TLS so a count set for this render
     * can never leak into the next request handled on the same thread. */
    int notif_count = g_nav_notif_count;
    g_nav_notif_count = 0;
    render_page_meta pm;
    memset(&pm, 0, sizeof(pm));
    if (g_page_meta_set) pm = g_page_meta;
    render_set_page_meta(NULL);

    cwist_html_element_t *html = cwist_html_element_create("html");
    const char *page_lang = (pm.lang && pm.lang[0]) ? pm.lang : (g_config.language[0] ? g_config.language : "ko");
    cwist_html_element_add_attr(html, "lang", page_lang);
    cwist_html_element_add_attr(html, "data-server-theme", dark ? "dark" : "light");
    cwist_html_element_add_attr(html, "data-theme-base", dark ? "dark" : "light");
    char appearance_version[32];
    snprintf(appearance_version, sizeof(appearance_version), "%llu",
             (unsigned long long)engine_bdr_appearance_version());
    cwist_html_element_add_attr(html, "data-theme-version", appearance_version);
    /* Code highlight stylesheets for both modes; the client theme toggle swaps
     * between them. */
    char hl_href[192];
    code_theme_href(g_layout_settings.code_theme_light, hl_href, sizeof(hl_href));
    cwist_html_element_add_attr(html, "data-hl-light", hl_href);
    code_theme_href(g_layout_settings.code_theme_dark, hl_href, sizeof(hl_href));
    cwist_html_element_add_attr(html, "data-hl-dark", hl_href);
    if (is_mobile) cwist_html_element_add_class(html, "mobile");

    cwist_html_element_t *head = cwist_html_element_create("head");
    cwist_html_element_t *meta = cwist_html_element_create("meta");
    cwist_html_element_add_attr(meta, "charset", "utf-8");
    cwist_html_element_t *vp = cwist_html_element_create("meta");
    cwist_html_element_add_attr(vp, "name", "viewport");
    cwist_html_element_add_attr(vp, "content", "width=device-width, initial-scale=1");
    cwist_html_element_t *title_el = cwist_html_element_create("title");
    cwist_html_element_set_text(title_el, title);
    cwist_html_element_add_child(head, meta);
    cwist_html_element_add_child(head, vp);
    cwist_html_element_add_child(head, title_el);

    /* Search engines want an explicit description: the page's own when it
     * has one (a post's summary or excerpt), else the site subtitle. */
    const char *site_name = g_config.title[0] ? g_config.title : "Fly Board";
    const char *description = (pm.description && pm.description[0]) ? pm.description
                            : (g_config.subtitle[0] ? g_config.subtitle : site_name);
    char url_buf[1024];
    head_meta(head, "name", "description", description);
    if (pm.noindex) head_meta(head, "name", "robots", "noindex,follow");
    if (pm.canonical_path) {
        page_abs_url(url_buf, sizeof(url_buf), pm.canonical_path);
        head_link(head, "canonical", NULL, NULL, url_buf);
        head_meta(head, "property", "og:url", url_buf);
    }
    head_meta(head, "property", "og:title", title);
    head_meta(head, "property", "og:description", description);
    head_meta(head, "property", "og:type", pm.og_type ? pm.og_type : "website");
    head_meta(head, "property", "og:site_name", site_name);
    if (pm.image && pm.image[0]) {
        page_abs_url(url_buf, sizeof(url_buf), pm.image);
        head_meta(head, "property", "og:image", url_buf);
    }
    if (pm.og_type && strcmp(pm.og_type, "article") == 0) {
        page_iso_time(url_buf, sizeof(url_buf), pm.published);
        head_meta(head, "property", "article:published_time", url_buf);
        page_iso_time(url_buf, sizeof(url_buf), pm.modified);
        head_meta(head, "property", "article:modified_time", url_buf);
        cJSON *t = NULL;
        cJSON_ArrayForEach(t, pm.tags) {
            if (cJSON_IsString(t)) head_meta(head, "property", "article:tag", t->valuestring);
        }
    }
    head_meta(head, "name", "twitter:card", (pm.image && pm.image[0]) ? "summary_large_image" : "summary");

    /* Translations: one hreflang link per language version, this page
     * included, as search engines expect the set to be symmetric. */
    cJSON *alt = NULL;
    cJSON_ArrayForEach(alt, pm.alternates) {
        cJSON *al = cJSON_GetObjectItem(alt, "lang");
        cJSON *ap = cJSON_GetObjectItem(alt, "path");
        if (!cJSON_IsString(al) || !al->valuestring[0] || !cJSON_IsString(ap)) continue;
        page_abs_url(url_buf, sizeof(url_buf), ap->valuestring);
        cwist_html_element_t *l = cwist_html_element_create("link");
        cwist_html_element_add_attr(l, "rel", "alternate");
        cwist_html_element_add_attr(l, "hreflang", al->valuestring);
        cwist_html_element_add_attr(l, "href", url_buf);
        cwist_html_element_add_child(head, l);
    }
    if (pm.lang && pm.lang[0]) head_meta(head, "property", "og:locale", pm.lang);

    if (site_section_enabled("rss")) {
        page_abs_url(url_buf, sizeof(url_buf), "/rss.xml");
        head_link(head, "alternate", "application/rss+xml", site_name, url_buf);
    }
    if (pm.feed_path && site_section_enabled("rss")) {
        page_abs_url(url_buf, sizeof(url_buf), pm.feed_path);
        head_link(head, "alternate", "application/rss+xml", pm.feed_title ? pm.feed_title : site_name, url_buf);
    }

    const char *favicon_url = image_inline_favicon();
    if (favicon_url) {
        cwist_html_element_t *favicon_el = cwist_html_element_create("link");
        cwist_html_element_add_attr(favicon_el, "rel", "icon");
        cwist_html_element_add_attr(favicon_el, "href", favicon_url);
        cwist_html_element_add_child(head, favicon_el);
    }

    bool needs_hl = body_needs_highlight(body_html);
    bool needs_katex = body_needs_katex(body_html);

    /* Progressive multi-theme loader: inline critical CSS to prevent FOUC */
    char *critical_css = theme_build_css(dark);
    cwist_html_element_t *dyn_style = cwist_html_element_create("style");
    cwist_html_element_add_attr(dyn_style, "id", "dyn-theme");
    cwist_html_element_set_text(dyn_style, critical_css ? critical_css : "");
    cwist_html_element_add_child(head, dyn_style);
    free(critical_css);
    char *layout_css = layout_build_css();
    cwist_html_element_t *layout_style = cwist_html_element_create("style");
    cwist_html_element_add_attr(layout_style, "id", "layout-overrides");
    cwist_html_element_set_text(layout_style, layout_css ? layout_css : "");
    cwist_html_element_add_child(head, layout_style);
    free(layout_css);
    char light_theme[64], dark_theme[64];
    get_special_themes(light_theme, dark_theme);
    if (strcmp(dark ? dark_theme : light_theme, "custom") == 0) {
        char *font_css = theme_build_font_css();
        cwist_html_element_t *font_style = cwist_html_element_create("style");
        cwist_html_element_add_attr(font_style, "id", "font-overrides");
        cwist_html_element_set_text(font_style, font_css ? font_css : "");
        cwist_html_element_add_child(head, font_style);
        free(font_css);
    }

    /* Placeholder for critical shell assets: font CSS and page scripts.
       These are required for the page chrome and theme to render correctly. */
    cwist_html_element_t *inline_head_shell = cwist_html_element_create("meta");
    cwist_html_element_add_attr(inline_head_shell, "data-inline-head-shell", "1");
    cwist_html_element_add_child(head, inline_head_shell);

    /* Placeholder for optional external CDN assets: highlight theme CSS and
       KaTeX CSS. These are loaded from third-party CDNs by default. */
    cwist_html_element_t *inline_head_cdn = cwist_html_element_create("meta");
    cwist_html_element_add_attr(inline_head_cdn, "data-inline-head-cdn", "1");
    cwist_html_element_add_child(head, inline_head_cdn);

    cwist_html_element_t *body = cwist_html_element_create("body");
    cwist_html_element_add_attr(body, "data-server-theme", dark ? "dark" : "light");
    cwist_html_element_add_attr(body, "data-invert-transparent-formats", g_layout_settings.transparent_image_formats);
    if (dark) cwist_html_element_add_class(body, "dark");
    if (is_mobile) cwist_html_element_add_class(body, "mobile");
    if (g_layout_settings.invert_transparent_images) cwist_html_element_add_class(body, "transparent-image-invert-enabled");
    char body_class[192];
    snprintf(body_class, sizeof(body_class), "nav-%s layout-%s density-%s list-%s width-%s panel-%s panel-side-%s",
             g_layout_settings.navigation, g_layout_settings.content_style, g_layout_settings.density,
             g_layout_settings.list_style, g_layout_settings.content_width, g_layout_settings.panel_style,
             g_layout_settings.panel_side);
    cwist_html_element_add_class(body, body_class);


    /* Nav */
    cwist_html_element_t *nav = cwist_html_element_create("nav");
    cwist_html_element_add_class(nav, "topbar");

    cwist_html_element_t *burger_btn = cwist_html_element_create("button");
    cwist_html_element_add_attr(burger_btn, "type", "button");
    cwist_html_element_add_attr(burger_btn, "class", "burger-btn");
    cwist_html_element_add_attr(burger_btn, "aria-label", "Menu");
    cwist_html_element_add_attr(burger_btn, "aria-expanded", "false");
    cwist_html_element_t *burger_icon = cwist_html_element_create("span");
    cwist_html_element_add_class(burger_icon, "burger-icon");
    cwist_html_element_set_text(burger_icon, "\u2630");
    cwist_html_element_add_child(burger_btn, burger_icon);
    cwist_html_element_add_child(nav, burger_btn);

    cwist_html_element_t *brand = cwist_html_element_create("a");
    cwist_html_element_add_attr(brand, "href", "/");
    cwist_html_element_add_class(brand, "topbar-brand");
    cwist_html_element_t *brand_title = cwist_html_element_create("span");
    cwist_html_element_add_class(brand_title, "topbar-title");
    cwist_html_element_set_text(brand_title, g_config.title);
    cwist_html_element_add_child(brand, brand_title);
    cwist_html_element_add_child(nav, brand);

    cwist_html_element_t *navlinks = cwist_html_element_create("div");
    cwist_html_element_add_class(navlinks, "nav-links");
    cwist_html_element_add_child(navlinks, nav_link("/", "Home"));
    cwist_html_element_t *boards_wrap = cwist_html_element_create("div");
    cwist_html_element_add_class(boards_wrap, "nav-board-dropdown");
    cwist_html_element_t *boards_link = cwist_html_element_create("a");
    cwist_html_element_add_attr(boards_link, "href", "/boards");
    cwist_html_element_add_attr(boards_link, "class", "nav-item nav-board-trigger");
    cwist_html_element_set_text(boards_link, "Boards");
    cwist_html_element_add_child(boards_wrap, boards_link);
    cwist_html_element_t *boards_menu = cwist_html_element_create("div");
    cwist_html_element_add_attr(boards_menu, "id", "boards-dropdown");
    cwist_html_element_add_class(boards_menu, "nav-board-menu");
    cwist_html_element_t *boards_all = cwist_html_element_create("a");
    cwist_html_element_add_attr(boards_all, "href", "/boards");
    cwist_html_element_add_attr(boards_all, "class", "nav-board-subitem nav-board-subitem-all");
    cwist_html_element_set_text(boards_all, "All Boards");
    cwist_html_element_add_child(boards_menu, boards_all);
    cwist_html_element_t *boards_list = cwist_html_element_create("div");
    cwist_html_element_add_attr(boards_list, "id", "boards-dropdown-list");
    cwist_html_element_add_class(boards_list, "nav-board-menu-list");
    cwist_html_element_add_child(boards_menu, boards_list);
    cwist_html_element_add_child(boards_wrap, boards_menu);
    cwist_html_element_add_child(navlinks, boards_wrap);
    if (site_section_enabled("archive"))
        cwist_html_element_add_child(navlinks, nav_link("/archive", "Archive"));
    if (site_section_enabled("files"))
        cwist_html_element_add_child(navlinks, nav_link("/files", "Files"));
    /* Webmail is only meaningful for signed-in accounts. */
    if (user_role && user_role[0] && site_section_enabled("mail")) {
        cwist_html_element_add_child(navlinks, nav_link("/mail", "Mail"));
    }
    if (user_role && strcmp(user_role, "admin") == 0) {
        cwist_html_element_t *admin_wrap = cwist_html_element_create("div");
        cwist_html_element_add_class(admin_wrap, "nav-admin-dropdown");
        cwist_html_element_t *admin_trigger = cwist_html_element_create("a");
        cwist_html_element_add_attr(admin_trigger, "href", "/admin");
        cwist_html_element_add_attr(admin_trigger, "class", "nav-item nav-admin-trigger");
        cwist_html_element_set_text(admin_trigger, "Dashboard");
        cwist_html_element_add_child(admin_wrap, admin_trigger);
        cwist_html_element_t *admin_menu = cwist_html_element_create("div");
        cwist_html_element_add_attr(admin_menu, "class", "nav-admin-menu");
        cwist_html_element_t *admin_users = cwist_html_element_create("a");
        cwist_html_element_add_attr(admin_users, "href", "/admin/users");
        cwist_html_element_add_attr(admin_users, "class", "nav-admin-subitem");
        cwist_html_element_set_text(admin_users, "Users");
        cwist_html_element_add_child(admin_menu, admin_users);
        cwist_html_element_t *admin_boards = cwist_html_element_create("a");
        cwist_html_element_add_attr(admin_boards, "href", "/admin/boards");
        cwist_html_element_add_attr(admin_boards, "class", "nav-admin-subitem");
        cwist_html_element_set_text(admin_boards, "Manage Boards");
        cwist_html_element_add_child(admin_menu, admin_boards);
        cwist_html_element_t *admin_reports = cwist_html_element_create("a");
        cwist_html_element_add_attr(admin_reports, "href", "/admin/reports");
        cwist_html_element_add_attr(admin_reports, "class", "nav-admin-subitem");
        cwist_html_element_set_text(admin_reports, "Reports");
        cwist_html_element_add_child(admin_menu, admin_reports);
        cwist_html_element_t *admin_moderation = cwist_html_element_create("a");
        cwist_html_element_add_attr(admin_moderation, "href", "/admin/moderation");
        cwist_html_element_add_attr(admin_moderation, "class", "nav-admin-subitem");
        cwist_html_element_set_text(admin_moderation, "Approval Queue");
        cwist_html_element_add_child(admin_menu, admin_moderation);
        cwist_html_element_add_child(admin_wrap, admin_menu);
        cwist_html_element_add_child(navlinks, admin_wrap);
    } else if (community_role_can_moderate(user_role)) {
        cwist_html_element_add_child(navlinks, nav_link("/admin/moderation", "Moderation"));
    }
    /* Mobile account header (first in navlinks) */
    cwist_html_element_t *mobile_acct = cwist_html_element_create("div");
    cwist_html_element_add_class(mobile_acct, "mobile-account-header");

    cwist_html_element_t *mobile_pic_link = cwist_html_element_create("a");
    cwist_html_element_add_attr(mobile_pic_link, "href", (user_role && user_role[0]) ? "/profile" : "/login");
    cwist_html_element_add_class(mobile_pic_link, "mobile-profile-link");

    const char *display_pp = profile_pic;
    if (display_pp && display_pp[0]) {
        cwist_html_element_t *img = cwist_html_element_create("img");
        cwist_html_element_add_attr(img, "src", display_pp);
        cwist_html_element_add_attr(img, "alt", "Profile");
        cwist_html_element_add_class(img, "mobile-profile-pic");
        cwist_html_element_add_child(mobile_pic_link, img);
    } else {
        cwist_html_element_t *default_icon = cwist_html_element_create("span");
        cwist_html_element_add_class(default_icon, "mobile-profile-pic mobile-profile-default");
        cwist_html_element_set_text(default_icon, "\u263A");
        cwist_html_element_add_child(mobile_pic_link, default_icon);
    }
    cwist_html_element_add_child(mobile_acct, mobile_pic_link);

    cwist_html_element_t *mobile_auth_wrap = cwist_html_element_create("div");
    cwist_html_element_add_class(mobile_auth_wrap, "mobile-auth-btns");
    if (user_role && user_role[0]) {
        if (notif_count > 0) {
            cwist_html_element_add_child(mobile_auth_wrap, notif_bell_link(notif_count, NULL));
        }
        cwist_html_element_t *logout_btn = nav_link("/logout", "Logout");
        cwist_html_element_add_class(logout_btn, "btn btn-outline");
        cwist_html_element_add_child(mobile_auth_wrap, logout_btn);
    } else {
        cwist_html_element_t *login_btn = nav_link("/login", "Login");
        cwist_html_element_add_class(login_btn, "btn btn-outline");
        cwist_html_element_add_child(mobile_auth_wrap, login_btn);
        cwist_html_element_t *reg_btn = nav_link("/register", "Register");
        cwist_html_element_add_class(reg_btn, "btn btn-outline");
        cwist_html_element_add_child(mobile_auth_wrap, reg_btn);
    }
    cwist_html_element_add_child(mobile_acct, mobile_auth_wrap);
    cwist_html_element_add_child(navlinks, mobile_acct);

    if (user_role && user_role[0]) {
        const char *display_pp2 = profile_pic;

        if (notif_count > 0) {
            cwist_html_element_add_child(navlinks, notif_bell_link(notif_count, "desktop-only"));
        }
        if (display_pp2 && display_pp2[0]) {
            cwist_html_element_t *p_link = cwist_html_element_create("a");
            cwist_html_element_add_attr(p_link, "href", "/profile");
            cwist_html_element_t *img = cwist_html_element_create("img");
            cwist_html_element_add_attr(img, "src", display_pp2);
            cwist_html_element_add_attr(img, "width", "24");
            cwist_html_element_add_attr(img, "height", "24");
            cwist_html_element_add_class(img, "profile-pic-small");
            cwist_html_element_add_child(p_link, img);
            cwist_html_element_add_class(p_link, "nav-item desktop-only");
            cwist_html_element_add_child(navlinks, p_link);
        } else {
            cwist_html_element_t *p_link = nav_link("/profile", "Profile");
            cwist_html_element_add_class(p_link, "desktop-only");
            cwist_html_element_add_child(navlinks, p_link);
        }
        cwist_html_element_t *logout_link = nav_link("/logout", "Logout");
        cwist_html_element_add_class(logout_link, "desktop-only");
        cwist_html_element_add_child(navlinks, logout_link);
    } else {
        cwist_html_element_t *login_link = nav_link("/login", "Login");
        cwist_html_element_add_class(login_link, "desktop-only");
        cwist_html_element_add_child(navlinks, login_link);
        cwist_html_element_t *reg_link = nav_link("/register", "Register");
        cwist_html_element_add_class(reg_link, "desktop-only");
        cwist_html_element_add_child(navlinks, reg_link);
    }

    cwist_html_element_add_child(nav, navlinks);

    /* Theme toggle - simple click-to-toggle button */
    cwist_html_element_t *theme_wrapper = cwist_html_element_create("div");
    cwist_html_element_add_class(theme_wrapper, "theme-switch");

    cwist_html_element_t *theme_btn = cwist_html_element_create("button");
    cwist_html_element_add_attr(theme_btn, "type", "button");
    cwist_html_element_add_attr(theme_btn, "id", "theme-toggle-btn");
    cwist_html_element_add_attr(theme_btn, "class", "btn btn-outline theme-toggle-btn");
    cwist_html_element_set_text(theme_btn, dark ? "\u25CF" : "\u25CB");
    cwist_html_element_add_child(theme_wrapper, theme_btn);

    cwist_html_element_add_child(nav, theme_wrapper);

    cwist_html_element_t *shell = cwist_html_element_create("div");
    if (shell) cwist_html_element_add_class(shell, "shell fade-in");

    cwist_html_element_t *main_el = cwist_html_element_create("main");
    if (main_el) {
        cwist_html_element_add_class(main_el, "content");
        /* Use a placeholder to avoid potential memory/escaping issues in the builder for large body_html */
        cwist_html_element_set_text(main_el, "<!--CWIST_BODY_PLACEHOLDER-->");
        if (shell) cwist_html_element_add_child(shell, main_el);
    }

    cwist_html_element_t *footer = cwist_html_element_create("footer");
    if (footer) cwist_html_element_add_class(footer, "site-footer");

    cwist_html_element_t *footer_content = cwist_html_element_create("div");
    if (footer_content) cwist_html_element_add_class(footer_content, "footer-content");

    cwist_html_element_t *footer_text = cwist_html_element_create("span");
    if (footer_text) {
        cwist_html_element_set_text(footer_text, g_config.brand_footer);
        if (footer_content) cwist_html_element_add_child(footer_content, footer_text);
    }

    cwist_html_element_t *footer_logo = cwist_html_element_create("img");
    if (footer_logo) {
        bool logo_css_l = false, logo_css_d = false;
        const char *logo_l = NULL, *logo_d = NULL;
        image_logo_resolve_modes(&logo_l, &logo_d, &logo_css_l, &logo_css_d);
        const char *footer_logo_url = dark ? logo_d : logo_l;
        if (!footer_logo_url) footer_logo_url = image_inline_logo();
        if (!footer_logo_url) footer_logo_url = "/assets/img/logo.png";
        char sized_cur[384], sized_l[384], sized_d[384];
        cwist_html_element_add_attr(footer_logo, "src",
                                    footer_logo_sized(footer_logo_url, sized_cur, sizeof(sized_cur)));
        cwist_html_element_add_attr(footer_logo, "alt", "Logo");
        if (logo_l && logo_d && strcmp(logo_l, logo_d) != 0) {
            cwist_html_element_add_attr(footer_logo, "data-logo-img", "1");
            cwist_html_element_add_attr(footer_logo, "data-img-light",
                                        footer_logo_sized(logo_l, sized_l, sizeof(sized_l)));
            cwist_html_element_add_attr(footer_logo, "data-img-dark",
                                        footer_logo_sized(logo_d, sized_d, sizeof(sized_d)));
            cwist_html_element_add_attr(footer_logo, "data-filter-light",
                                        logo_css_l ? "invert(1) hue-rotate(180deg) saturate(0.55)" : "");
            cwist_html_element_add_attr(footer_logo, "data-filter-dark",
                                        logo_css_d ? "invert(1) hue-rotate(180deg) saturate(0.55)" : "");
        }
        cwist_html_element_add_attr(footer_logo, "width", "24");
        cwist_html_element_add_attr(footer_logo, "height", "16");
        cwist_html_element_add_attr(footer_logo, "data-tasfa-skip", "1");
        cwist_html_element_add_attr(footer_logo, "fetchpriority", "high");
        cwist_html_element_add_class(footer_logo, "footer-logo");
        if (footer_content) cwist_html_element_add_child(footer_content, footer_logo);
    }

    if (footer && footer_content) cwist_html_element_add_child(footer, footer_content);

    if (body) {
        if (nav) cwist_html_element_add_child(body, nav);

        cwist_html_element_t *overlay = cwist_html_element_create("div");
        if (overlay) {
            cwist_html_element_add_class(overlay, "mobile-overlay");
            cwist_html_element_add_child(body, overlay);
        }

        if (shell) cwist_html_element_add_child(body, shell);
        if (footer) cwist_html_element_add_child(body, footer);

        /* Placeholder for optional CDN scripts (highlight.js, KaTeX). */
        cwist_html_element_t *inline_body_cdn = cwist_html_element_create("meta");
        if (inline_body_cdn) {
            cwist_html_element_add_attr(inline_body_cdn, "data-inline-body-cdn", "1");
            cwist_html_element_add_child(body, inline_body_cdn);
        }

        /* Placeholder for application scripts (TASFA downloader). */
        cwist_html_element_t *inline_body_app = cwist_html_element_create("meta");
        if (inline_body_app) {
            cwist_html_element_add_attr(inline_body_app, "data-inline-body-app", "1");
            cwist_html_element_add_child(body, inline_body_app);
        }
    }

    if (head) cwist_html_element_add_child(html, head);
    if (body) cwist_html_element_add_child(html, body);

    cwist_sstring *out = cwist_html_render(html);
    cwist_html_element_destroy(html);

    if (out) {
        cwist_sstring *doc = cwist_sstring_create();
        cwist_sstring_assign(doc, "<!doctype html>");
        
        /* Inject the actual body_html by replacing the placeholder */
        const char *placeholder = "<!--CWIST_BODY_PLACEHOLDER-->";
        const char *escaped_placeholder = "&lt;!--CWIST_BODY_PLACEHOLDER--&gt;";
        char *pos = strstr(out->data, placeholder);
        const char *matched = placeholder;
        if (!pos) {
            /* The CWIST HTML builder escapes element text, so the marker
             * may appear in escaped form in the rendered output. */
            pos = strstr(out->data, escaped_placeholder);
            matched = escaped_placeholder;
        }
        if (pos) {
            size_t head_len = (size_t)(pos - out->data);
            cwist_sstring_append_len(doc, out->data, head_len);
            cwist_sstring_append(doc, body_html ? body_html : "");
            cwist_sstring_append(doc, pos + strlen(matched));
        } else {
            cwist_sstring_append_sstring(doc, out);
        }

        /* Replace the critical-shell head marker with font CSS and the
         * jwt.js + layout.js bundle. These are required for the page chrome. */
        const char *head_shell_marker = "<meta data-inline-head-shell=\"1\">";
        char *pos_head_shell = strstr(doc->data, head_shell_marker);
        if (pos_head_shell) {
            inline_assets_t *a = get_inline_assets();
            cwist_sstring *head_shell = cwist_sstring_create();
            if (head_shell) {
                append_hero_preload(head_shell, body_html);
                append_article_jsonld(head_shell, &pm, title);
                /* Fonts are split: the large Google Fonts sheet is always
                 * loaded separately so it does not bloat the first payload.
                 * The small local fallbacks are inlined when shell inlining is
                 * enabled and they fit under the per-asset budget. */
                /* Fonts only restyle text, so they must not block first
                 * paint: preload the sheets and swap rel to stylesheet once
                 * loaded, with a plain link for no-JS clients.  The inline
                 * critical theme CSS above already covers the page chrome. */
                cwist_sstring_append(head_shell, "<link rel=\"preload\" as=\"style\" href=\"/assets/css/google-fonts.css?v=2\" onload=\"this.onload=null;this.rel='stylesheet'\">");
                cwist_sstring_append(head_shell, "<noscript><link rel=\"stylesheet\" href=\"/assets/css/google-fonts.css?v=2\"></noscript>");
                /* Admin-configured font CSS (fonts.settings font_import_url /
                 * font_face_*) replaces the built-in Pretendard sheet, so a
                 * lightweight or subset stack can be used instead of the full
                 * variable font. */
                const bool custom_font_css = g_font_settings.import_url[0] != '\0' ||
                                             g_font_settings.face_src[0] != '\0';
                if (g_font_settings.import_url[0]) {
                    /* A local @import still costs a render-blocking round
                     * trip; inline the file body when it points at one of
                     * our own sheets (e.g. the Pretendard subset). */
                    const char *import_body = g_font_settings.import_url;
                    char *owned_import_body = NULL;
                    char import_buf[256];
                    const char *p = strstr(g_font_settings.import_url, "url(\"");
                    if (p) {
                        p += 5;
                        const char *end = strchr(p, '"');
                        if (end && (size_t)(end - p) < sizeof(import_buf) &&
                            p[0] == '/' && strncmp(p, "//", 2) != 0) {
                            memcpy(import_buf, p, (size_t)(end - p));
                            import_buf[end - p] = '\0';
                            /* /assets/<scope>/... is served from
                             * public/<scope>/... (see routes.c static mounts). */
                            const char *fs_rel = import_buf;
                            char fs_mapped[320];
                            if (strncmp(import_buf, "/assets/", 8) == 0) {
                                snprintf(fs_mapped, sizeof(fs_mapped), "public/%s", import_buf + 8);
                                fs_rel = fs_mapped;
                            }
                            char fs_path[320];
                            snprintf(fs_path, sizeof(fs_path), "%s", fs_rel);
                            owned_import_body = read_custom_font_css(fs_path);
                            if (owned_import_body) import_body = owned_import_body;
                        }
                    }
                    cwist_sstring_append(head_shell, "<style>");
                    cwist_sstring_append(head_shell, import_body);
                    cwist_sstring_append(head_shell, "</style>");
                    free(owned_import_body);
                }
                if (g_font_settings.face_src[0]) {
                    cwist_sstring_append(head_shell, "<style>@font-face{font-family:'");
                    cwist_sstring_append(head_shell, g_font_settings.face_family);
                    cwist_sstring_append(head_shell, "';font-display:swap;src:");
                    cwist_sstring_append(head_shell, g_font_settings.face_src);
                    cwist_sstring_append(head_shell, ";}</style>");
                }
                for (int role = 0; role < FONT_ROLE_COUNT; role++) {
                    if (!g_font_settings.role_src[role][0]) continue;
                    cwist_sstring_append(head_shell, "<style>@font-face{font-family:'");
                    cwist_sstring_append(head_shell, g_font_settings.role_family[role]);
                    cwist_sstring_append(head_shell, "';font-display:swap;src:");
                    cwist_sstring_append(head_shell, g_font_settings.role_src[role]);
                    cwist_sstring_append(head_shell, ";}</style>");
                }
                if (g_font_settings.script_url[0]) {
                    cwist_sstring_append(head_shell, "<script src=\"");
                    cwist_sstring_append(head_shell, g_font_settings.script_url);
                    cwist_sstring_append(head_shell, "\"></script>");
                }
                if (inline_shell_enabled() && inline_asset_fits(a->font_css_small)) {
                    cwist_sstring_append(head_shell, "<style>");
                    cwist_sstring_append(head_shell, a->font_css_small);
                    cwist_sstring_append(head_shell, "</style>");
                } else {
                    if (!custom_font_css) {
                        cwist_sstring_append(head_shell, "<link rel=\"preload\" as=\"style\" href=\"/assets/css/pretendard.css\" onload=\"this.onload=null;this.rel='stylesheet'\">");
                    }
                    cwist_sstring_append(head_shell, "<link rel=\"preload\" as=\"style\" href=\"/assets/css/d2coding.css\" onload=\"this.onload=null;this.rel='stylesheet'\">");
                    cwist_sstring_append(head_shell, "<noscript>");
                    if (!custom_font_css) {
                        cwist_sstring_append(head_shell, "<link rel=\"stylesheet\" href=\"/assets/css/pretendard.css\">");
                    }
                    cwist_sstring_append(head_shell, "<link rel=\"stylesheet\" href=\"/assets/css/d2coding.css\"></noscript>");
                }

                if (inline_shell_enabled()) {
                    cwist_sstring_append(head_shell, "<script>");
                    if (a->jwt_js) cwist_sstring_append(head_shell, a->jwt_js);
                    if (a->jwt_js && (a->svg_invert_js || a->layout_js)) cwist_sstring_append(head_shell, "\n");
                    if (a->svg_invert_js) cwist_sstring_append(head_shell, a->svg_invert_js);
                    if (a->svg_invert_js && a->layout_js) cwist_sstring_append(head_shell, "\n");
                    if (a->layout_js) cwist_sstring_append(head_shell, a->layout_js);
                    cwist_sstring_append(head_shell, "</script>");

                    if (!a->jwt_js) {
                        cwist_sstring_append(head_shell, "<script src=\"/assets/js/jwt.js?v=3\" defer></script>");
                    }
                    if (!a->svg_invert_js) {
                        cwist_sstring_append(head_shell, "<script src=\"/assets/js/svg-invert.js?v=3\" defer></script>");
                    }
                    if (!a->layout_js) {
                        cwist_sstring_append(head_shell, "<script src=\"/assets/js/layout.js?v=5\" defer></script>");
                    }
                } else {
                    cwist_sstring_append(head_shell, "<script src=\"/assets/js/jwt.js?v=3\" defer></script>");
                    cwist_sstring_append(head_shell, "<script src=\"/assets/js/svg-invert.js?v=3\" defer></script>");
                    cwist_sstring_append(head_shell, "<script src=\"/assets/js/layout.js?v=5\" defer></script>");
                }
                /* Progressive enhancement only: WebGPU Lanczos-3 upscaling
                 * for high-DPI displays.  Deferred and fully fail-safe, so it
                 * ships regardless of shell inlining. */
                cwist_sstring_append(head_shell, "<script src=\"/assets/js/webgpu-upscale.js?v=1\" defer></script>");

                cwist_sstring *doc2 = cwist_sstring_create();
                if (doc2) {
                    size_t before = (size_t)(pos_head_shell - doc->data);
                    cwist_sstring_append_len(doc2, doc->data, before);
                    cwist_sstring_append(doc2, head_shell->data);
                    cwist_sstring_append(doc2, pos_head_shell + strlen(head_shell_marker));
                    cwist_sstring_assign(doc, doc2->data);
                    cwist_sstring_destroy(doc2);
                }
                cwist_sstring_destroy(head_shell);
            }
        }

        /* Replace the CDN head marker with highlight theme CSS and KaTeX CSS.
         * By default these come from external CDNs; FLYBOARD_INLINE_CDN swaps
         * them for locally cached inlined copies. */
        const char *head_cdn_marker = "<meta data-inline-head-cdn=\"1\">";
        char *pos_head_cdn = strstr(doc->data, head_cdn_marker);
        if (pos_head_cdn) {
            inline_assets_t *a = get_inline_assets();
            cwist_sstring *head_cdn = cwist_sstring_create();
            if (head_cdn) {
                /* Load the current highlight theme. The client-side toggle
                 * switches the link href when the user changes theme.
                 * Even with inlining enabled, oversized CSS is kept external. */
                const char *hl_id = dark ? g_layout_settings.code_theme_dark : g_layout_settings.code_theme_light;
                const char *hl_css = NULL;
                if (strcmp(hl_id, "github") == 0) hl_css = a->highlight_light_css;
                else if (strcmp(hl_id, "github-dark") == 0) hl_css = a->highlight_dark_css;
                else if (strcmp(hl_id, "monodraw-light") == 0) hl_css = a->highlight_monodraw_light_css;
                else if (strcmp(hl_id, "monodraw-dark") == 0) hl_css = a->highlight_monodraw_dark_css;
                if (hl_css && inline_cdn_enabled() && inline_asset_fits(hl_css)) {
                    cwist_sstring_append(head_cdn, "<style id=\"hl-theme\" data-active=\"");
                    cwist_sstring_append(head_cdn, dark ? "dark" : "light");
                    cwist_sstring_append(head_cdn, "\">");
                    cwist_sstring_append(head_cdn, hl_css);
                    cwist_sstring_append(head_cdn, "</style>");
                } else {
                    /* Code-highlight theme is only needed once a code block
                     * scrolls into view; keep it off the critical path. */
                    char hl_href[192];
                    code_theme_href(hl_id, hl_href, sizeof(hl_href));
                    cwist_sstring_append(head_cdn, "<link rel=\"preload\" as=\"style\" href=\"");
                    cwist_sstring_append(head_cdn, hl_href);
                    cwist_sstring_append(head_cdn, "\" id=\"hl-theme\" data-active=\"");
                    cwist_sstring_append(head_cdn, dark ? "dark" : "light");
                    cwist_sstring_append(head_cdn, "\" onload=\"this.onload=null;this.rel='stylesheet'\">");
                }

                if (needs_katex) {
                    if (inline_cdn_enabled() && inline_asset_fits(a->katex_css)) {
                        cwist_sstring_append(head_cdn, "<style>");
                        cwist_sstring_append(head_cdn, a->katex_css);
                        cwist_sstring_append(head_cdn, "</style>");
                    } else {
                        cwist_sstring_append(head_cdn, "<link rel=\"preload\" as=\"style\" href=\"https://cdn.jsdelivr.net/npm/katex@0.16.9/dist/katex.min.css\" onload=\"this.onload=null;this.rel='stylesheet'\">");
                    }
                }

                cwist_sstring *doc2 = cwist_sstring_create();
                if (doc2) {
                    size_t before = (size_t)(pos_head_cdn - doc->data);
                    cwist_sstring_append_len(doc2, doc->data, before);
                    cwist_sstring_append(doc2, head_cdn->data);
                    cwist_sstring_append(doc2, pos_head_cdn + strlen(head_cdn_marker));
                    cwist_sstring_assign(doc, doc2->data);
                    cwist_sstring_destroy(doc2);
                }
                cwist_sstring_destroy(head_cdn);
            }
        }

        /* Replace the CDN body marker with highlight.js and KaTeX scripts.
         * These are optional page-content libraries loaded from CDN unless
         * FLYBOARD_INLINE_CDN is enabled. */
        const char *body_cdn_marker = "<meta data-inline-body-cdn=\"1\">";
        char *pos_body_cdn = strstr(doc->data, body_cdn_marker);
        if (pos_body_cdn) {
            inline_assets_t *a = get_inline_assets();
            cwist_sstring *body_cdn = cwist_sstring_create();
            if (body_cdn) {
                if (needs_hl) {
                    if (inline_cdn_enabled() &&
                        inline_asset_fits(a->highlight_js) &&
                        inline_asset_fits(a->highlight_fortran_js)) {
                        /* Inline highlight.js core + all language extensions */
                        cwist_sstring_append(body_cdn, "<script>");
                        cwist_sstring_append(body_cdn, a->highlight_js);
#define APPEND_HL_LANG(field) do { if (a->field) { cwist_sstring_append(body_cdn, "\n"); cwist_sstring_append(body_cdn, a->field); } } while(0)
                        APPEND_HL_LANG(highlight_fortran_js);
                        APPEND_HL_LANG(highlight_prolog_js);
                        APPEND_HL_LANG(highlight_erlang_js);
                        APPEND_HL_LANG(highlight_elixir_js);
                        APPEND_HL_LANG(highlight_elm_js);
                        APPEND_HL_LANG(highlight_haskell_js);
                        APPEND_HL_LANG(highlight_ocaml_js);
                        APPEND_HL_LANG(highlight_scheme_js);
                        APPEND_HL_LANG(highlight_lisp_js);
                        APPEND_HL_LANG(highlight_clojure_js);
                        APPEND_HL_LANG(highlight_vhdl_js);
                        APPEND_HL_LANG(highlight_verilog_js);
                        APPEND_HL_LANG(highlight_matlab_js);
                        APPEND_HL_LANG(highlight_r_js);
                        APPEND_HL_LANG(highlight_perl_js);
                        APPEND_HL_LANG(highlight_groovy_js);
                        APPEND_HL_LANG(highlight_nix_js);
                        APPEND_HL_LANG(highlight_x86asm_js);
                        APPEND_HL_LANG(highlight_llvm_js);
                        APPEND_HL_LANG(highlight_sparql_js);
                        APPEND_HL_LANG(highlight_brainfuck_js);
                        APPEND_HL_LANG(highlight_freedesktop_js);
#undef APPEND_HL_LANG
                        cwist_sstring_append(body_cdn, "\nhljs.highlightAll();</script>");
                    } else {
                        /* CDN fallback: core + all language extensions */
                        cwist_sstring_append(body_cdn,
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/highlight.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/fortran.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/prolog.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/erlang.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/elixir.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/elm.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/haskell.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/ocaml.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/scheme.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/lisp.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/clojure.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/vhdl.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/verilog.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/matlab.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/r.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/perl.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/groovy.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/nix.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/x86asm.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/llvm.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/brainfuck.min.js\"></script>"
                            "<script src=\"https://cdnjs.cloudflare.com/ajax/libs/highlight.js/11.12.0/languages/freedesktop.min.js\"></script>"
                            "<script>hljs.highlightAll();</script>");
                    }
                }
                if (needs_katex) {
                    if (inline_cdn_enabled() && inline_asset_fits(a->katex_js)) {
                        cwist_sstring_append(body_cdn, "<script>");
                        cwist_sstring_append(body_cdn, a->katex_js);
                        cwist_sstring_append(body_cdn, "</script>");
                    } else {
                        cwist_sstring_append(body_cdn,
                            "<script src=\"https://cdn.jsdelivr.net/npm/katex@0.16.9/dist/katex.min.js\"></script>");
                    }
                    /* TikZJax's runtime URL changed; version this local loader
                     * so service-worker/static caches cannot retain the old
                     * renderer that pointed at the unpublished npm package. */
                    cwist_sstring_append(body_cdn, "<script src=\"/assets/js/katex-render.js?v=11\"></script>");
                }

                cwist_sstring *doc2 = cwist_sstring_create();
                if (doc2) {
                    size_t before = (size_t)(pos_body_cdn - doc->data);
                    cwist_sstring_append_len(doc2, doc->data, before);
                    cwist_sstring_append(doc2, body_cdn->data);
                    cwist_sstring_append(doc2, pos_body_cdn + strlen(body_cdn_marker));
                    cwist_sstring_assign(doc, doc2->data);
                    cwist_sstring_destroy(doc2);
                }
                cwist_sstring_destroy(body_cdn);
            }
        }

        /* Replace the application-script body marker with deferred app scripts
         * such as the TASFA downloader. These are part of the page shell but are
         * not required for first paint. */
        const char *body_app_marker = "<meta data-inline-body-app=\"1\">";
        char *pos_body_app = strstr(doc->data, body_app_marker);
        if (pos_body_app) {
            cwist_sstring *body_app = cwist_sstring_create();
            if (body_app) {
                /* The TASFA downloader is ~80 KB and only acts on pages that
                 * actually render downloadable media/links (or the markdown
                 * editor, which calls into it for previews).  Skip the fetch
                 * entirely on pages without any TASFA hooks. */
                if (g_config.use_tasfa && body_html &&
                    (strstr(body_html, "data-tasfa") || strstr(body_html, "editor.js"))) {
                    cwist_sstring_append(body_app,
                        "<script src=\"/assets/js/tasfa-download.js?v=stream-replay-v1\" defer></script>");
                }

                cwist_sstring *doc2 = cwist_sstring_create();
                if (doc2) {
                    size_t before = (size_t)(pos_body_app - doc->data);
                    cwist_sstring_append_len(doc2, doc->data, before);
                    cwist_sstring_append(doc2, body_app->data);
                    cwist_sstring_append(doc2, pos_body_app + strlen(body_app_marker));
                    cwist_sstring_assign(doc, doc2->data);
                    cwist_sstring_destroy(doc2);
                }
                cwist_sstring_destroy(body_app);
            }
        }

        /* cwist_sstring can retain an uninitialised prefix after the series of
         * document rewrites above.  A browser then receives binary bytes before
         * the HTML document despite a plain Content-Type.  The doctype is the
         * canonical start of every page produced here, so discard any prefix
         * before returning or caching the document. */
        const char *doctype = strstr(doc->data, "<!doctype html>");
        if (doctype && doctype != doc->data) {
            cwist_sstring *clean = cwist_sstring_create();
            if (clean) {
                cwist_sstring_assign(clean, (char *)doctype);
                cwist_sstring_destroy(doc);
                doc = clean;
            }
        }

        cwist_sstring_destroy(out);
        return doc;
    }
    return NULL;
}
