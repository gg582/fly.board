#include "engine/async_route.h"
#include "engine/bdr.h"
#include "engine/settings.h"
#include "config/config.h"
#include "handlers/handlers.h"
#include "utils/traffic_guard.h"
#include <cwist/core/log.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/http/async.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <cwist/core/mem/alloc.h>

/* Queued jobs stay outside thread-local GC; every release uses CWIST. */
#define malloc cwist_malloc
#include "core/fly_alloc.h"
#define calloc fly_calloc_untracked
#define realloc cwist_realloc
#define free cwist_free

/* Every route handler runs on a request worker instead of the thread that
 * owns the connection. cwist parks a pool thread per TLS connection and one
 * reactor loop per pinned worker, so a handler that renders a page or waits
 * on SQLite there stalls every other connection it multiplexes; deferring
 * frees that thread for the handler's whole run.
 *
 * Hand-off ordering: cwist forbids touching req/res until dispatch has
 * unwound every middleware (the compress middleware still reads res->body
 * after next() returns). The route trampoline therefore only records the
 * job in a thread-local slot; the gate, the outermost middleware, queues it
 * after its own next() returns, when nothing on the dispatch thread will
 * touch the exchange again. */

typedef struct fly_async_route {
    cwist_handler_func handler;
    bool cacheable; /* Anonymous GET replies may be kept in the route BDR. */
    struct fly_async_lane *lane;
} fly_async_route;

struct fly_async_job;

/* A FIFO of deferred jobs and the worker threads draining it. Bulk routes
 * (TASFA chunk stores: a 32MB+ pwrite that blocks on writeback throttling)
 * get their own lane so they cannot occupy every request worker and park
 * light requests, the upload status/renegotiate polls among them, behind a
 * backlog of disk writes. Upstream routes (translation) wait on third-party
 * APIs for seconds to minutes and are kept apart for the same reason. */
typedef struct fly_async_lane {
    const char *name;
    const char *workers_env;
    size_t default_workers;
    size_t max; /* Backlog cap, computed on first use. */
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    struct fly_async_job *head;
    struct fly_async_job *tail;
    size_t len;
    /* cwist_app_listen() forks the serving processes and threads do not
     * survive fork(), so workers are started lazily by the process that
     * serves. */
    pid_t workers_pid;
    bool workers_ok;
} fly_async_lane;

typedef struct fly_async_job {
    cwist_async *a;
    cwist_http_request *req;
    cwist_http_response *res;
    cwist_handler_func handler;
    bool mutating;      /* POST: stale the route BDR once the handler ran. */
    bool store;         /* Seed the route BDR with the finished reply. */
    uint64_t version;   /* BDR content version read before the route ran. */
    char key[ENGINE_BDR_KEY_MAX];
    int64_t created_ms; /* When the deferred job was created (queue wait). */
    int queue_depth;    /* Backlog length when the job was enqueued. */
    fly_async_lane *lane;
    struct fly_async_job *next;
} fly_async_job;

static cwist_middleware_func g_compress = NULL;
static engine_async_hit_func g_hit_hook = NULL;
static cwist_db *g_db = NULL;
static engine_async_finish_func g_finish = NULL;

static fly_async_lane g_lane_main = {
    .name = "main", .workers_env = "FLY_REQUEST_WORKERS", .default_workers = 16,
    .mtx = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER,
};
static fly_async_lane g_lane_bulk = {
    .name = "bulk", .workers_env = "FLY_BULK_WORKERS", .default_workers = 8,
    .mtx = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER,
};
static fly_async_lane g_lane_upstream = {
    .name = "upstream", .workers_env = "FLY_UPSTREAM_WORKERS", .default_workers = 8,
    .mtx = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER,
};

static __thread bool t_in_gate = false;
static __thread fly_async_job *t_pending = NULL;
/* Set by the gate for the current request, read by the trampoline. */
static __thread const char *t_bdr_key = NULL;
static __thread uint64_t t_bdr_version = 0;
static __thread bool t_route_cacheable = false;

static size_t worker_count(const fly_async_lane *lane) {
    const char *value = getenv(lane->workers_env);
    if (value && value[0]) {
        char *end = NULL;
        unsigned long parsed = strtoul(value, &end, 10);
        if (end && *end == '\0' && parsed >= 1 && parsed <= 256) return (size_t)parsed;
        FLY_LOG_ERROR("Ignoring invalid %s value; expected 1..256", lane->workers_env);
    }
    return lane->default_workers;
}

/* Slow-request observability: any stage (queue wait, worker run, inline
 * fallback) exceeding FLY_SLOW_REQUEST_MS (default 2000, <=0 disables) is
 * logged with a per-stage breakdown so a stall can be attributed to
 * backlog pressure, a slow handler/DB, or the inline fallback that runs
 * routes on the reactor thread. */
static int slow_threshold_ms(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("FLY_SLOW_REQUEST_MS");
        long parsed = (v && v[0]) ? strtol(v, NULL, 10) : 2000;
        cached = (parsed > 0 && parsed <= 3600000) ? (int)parsed : (parsed <= 0 ? 0 : 3600000);
    }
    return cached;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *method_name(const cwist_http_request *req) {
    switch (req->method) {
        case CWIST_HTTP_GET: return "GET";
        case CWIST_HTTP_POST: return "POST";
        case CWIST_HTTP_PUT: return "PUT";
        case CWIST_HTTP_DELETE: return "DELETE";
        case CWIST_HTTP_PATCH: return "PATCH";
        case CWIST_HTTP_HEAD: return "HEAD";
        case CWIST_HTTP_OPTIONS: return "OPTIONS";
        default: return "?";
    }
}

static void log_if_slow(int64_t started_ms, cwist_http_request *req, cwist_http_response *res,
                        const char *mode) {
    int threshold = slow_threshold_ms();
    int64_t elapsed = now_ms() - started_ms;
    if (threshold <= 0 || elapsed < threshold || !req) return;
    CWIST_LOG_WARN("slow request (%s): %s %s status=%d total=%lldms",
                   mode, method_name(req), req->path ? req->path->data : "?",
                   res ? res->status_code : 0, (long long)elapsed);
}

/* Backlog cap for the defer queue. Deep queues only delay the inevitable:
 * once the backlog outruns the workers' sustainable rate, latency explodes
 * while the site still looks "up". Beyond the cap (with workers alive) new
 * requests are rejected with 503 + Retry-After instead of falling back to
 * inline execution on the reactor thread, which would stall every
 * connection that thread multiplexes. Called with lane->mtx held. */
static size_t queue_max(fly_async_lane *lane) {
    if (lane->max == 0) {
        size_t want = worker_count(lane) * 16;
        if (want < 64) want = 64;
        if (want > 8192) want = 8192;
        if (lane == &g_lane_main) {
            const char *v = getenv("FLY_ASYNC_QUEUE_MAX");
            long parsed = (v && v[0]) ? strtol(v, NULL, 10) : 0;
            if (parsed >= 64 && parsed <= 65536) want = (size_t)parsed;
        }
        lane->max = want;
    }
    return lane->max;
}


static void noop_next(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
}

static void run_job(fly_async_job *job) {
    if (!job->a) {
        /* BDR hit side effect: the route did not run, replay what it would
         * have recorded (key holds the request path). */
        if (g_hit_hook) g_hit_hook(g_db, job->key);
        free(job);
        return;
    }
    /* The gate queues the job before dispatch has unwound: until the
     * dispatch ack, cwist still reads res (res->deferred above all, which
     * the compress step below clears for a moment) and may send and free
     * it. Touch nothing before the ack. Inline runs (the gate's fallback)
     * are on the dispatch thread and do not wait. */
    int64_t start = now_ms();
    cwist_async_wait_dispatched(job->a);
    int64_t after_wait = now_ms();
    job->handler(job->req, job->res);
    if (g_finish) g_finish(job->req, job->res);
    /* The compress middleware bails on res->deferred (in the middleware
     * chain that guards against a response another thread may be completing).
     * This job owns the exchange exclusively until cwist_async_respond_with()
     * below, so drop the flag for the duration of the compression call -
     * otherwise every deferred response reaches clients uncompressed. */
    bool was_deferred = job->res->deferred;
    job->res->deferred = false;
    if (g_compress) g_compress(job->req, job->res, noop_next);
    job->res->deferred = was_deferred;
    if (job->store) engine_bdr_store(job->req, job->res, job->key, job->version);
    /* cwist may send and free req/res as soon as the response is handed
     * back, so snapshot what the slow-request log needs first. */
    const char *method = method_name(job->req);
    char path[256];
    snprintf(path, sizeof(path), "%s",
             (job->req->path && job->req->path->data) ? job->req->path->data : "?");
    int status = (int)job->res->status_code;
    if (!cwist_async_respond_with(job->a, job->res)) {
        FLY_LOG_ERROR("deferred response lost to another completion");
    }
    int threshold = slow_threshold_ms();
    int64_t total = now_ms();
    if (threshold > 0 && total - job->created_ms >= threshold) {
        CWIST_LOG_WARN("slow request (deferred): %s %s status=%d total=%lldms "
                       "(lane=%s queue=%lldms run=%lldms depth=%d)",
                       method, path, status,
                       (long long)(total - job->created_ms),
                       job->lane ? job->lane->name : "?",
                       (long long)(start - job->created_ms),
                       (long long)(total - after_wait),
                       job->queue_depth);
    }
    /* request_worker threads never exit; sweep this job's tracked leaks now
     * instead of letting them pile up on the thread's pending-sweep list. */
    cwist_gc_scope_flush();
    free(job);
}

static void *request_worker(void *arg) {
    fly_async_lane *lane = (fly_async_lane *)arg;
    for (;;) {
        pthread_mutex_lock(&lane->mtx);
        while (!lane->head) pthread_cond_wait(&lane->cond, &lane->mtx);
        fly_async_job *job = lane->head;
        lane->head = job->next;
        if (!lane->head) lane->tail = NULL;
        lane->len--;
        pthread_mutex_unlock(&lane->mtx);
        run_job(job);
    }
    return NULL;
}

/* Called with lane->mtx held. */
static bool ensure_workers_locked(fly_async_lane *lane) {
    pid_t pid = getpid();
    if (lane->workers_pid == pid) return lane->workers_ok;
    /* Inherited queue entries belong to the parent's connections. */
    lane->head = lane->tail = NULL;
    lane->len = 0;
    lane->workers_pid = pid;
    lane->workers_ok = false;
    size_t want = worker_count(lane);
    size_t started = 0;
    for (size_t i = 0; i < want; i++) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, request_worker, lane) != 0) break;
        pthread_detach(thread);
        started++;
    }
    if (started == 0) {
        FLY_LOG_ERROR("Failed to start %s request workers; handlers run inline", lane->name);
        return false;
    }
    lane->workers_ok = true;
    return true;
}

typedef enum { QUEUE_OK, QUEUE_NO_WORKERS, QUEUE_FULL } queue_state_t;

static queue_state_t queue_state(fly_async_lane *lane) {
    pthread_mutex_lock(&lane->mtx);
    queue_state_t st;
    if (!ensure_workers_locked(lane)) st = QUEUE_NO_WORKERS;
    else if (lane->len >= queue_max(lane)) st = QUEUE_FULL;
    else st = QUEUE_OK;
    pthread_mutex_unlock(&lane->mtx);
    return st;
}

/* Reject instead of blocking: a full defer queue means the workers are
 * outrun; running the handler inline here would run it on the reactor
 * thread and stall every connection that thread multiplexes. */
static void respond_busy(cwist_http_request *req, cwist_http_response *res, const char *why) {
    res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE;
    cwist_sstring_assign(res->status_text, "Server busy");
    cwist_http_header_add(&res->headers, "Retry-After", "5");
    cwist_sstring_assign(res->body, "The server is momentarily overloaded; retry in a few seconds.");
    CWIST_LOG_WARN("async defer unavailable (%s): %s %s", why, method_name(req),
                   req->path ? req->path->data : "?");
}

static bool enqueue(fly_async_job *job) {
    fly_async_lane *lane = job->lane ? job->lane : &g_lane_main;
    job->lane = lane;
    pthread_mutex_lock(&lane->mtx);
    bool ok = ensure_workers_locked(lane);
    if (ok) {
        job->next = NULL;
        if (lane->tail) lane->tail->next = job;
        else lane->head = job;
        lane->tail = job;
        lane->len++;
        job->queue_depth = (int)lane->len;
        pthread_cond_signal(&lane->cond);
    }
    pthread_mutex_unlock(&lane->mtx);
    return ok;
}

static bool is_http3(const cwist_http_request *req) {
    return req->version && req->version->data && strcmp(req->version->data, "HTTP/3") == 0;
}

/* Only a cwist that brackets HTTP/3 handlers with cwist_async_h3_begin() can
 * complete a deferred HTTP/3 stream; an older one answers an empty 200 at
 * once and frees req/res under the worker. cwist has no version macro and
 * nodes link whatever cwist is installed, so look for the symbol itself: the
 * weak reference stays NULL when the linked library lacks it. */
#ifdef __ELF__
extern void cwist_async_h3_begin(void) __attribute__((weak));
static bool http3_can_defer(void) { return cwist_async_h3_begin != NULL; }
#else
static bool http3_can_defer(void) { return false; }
#endif

/* cwist completes deferred exchanges on the HTTP/1.x reactor and pool paths,
 * TLS, HTTP/2 and (see above) HTTP/3; in-memory dispatch has no completion
 * path. */
static bool can_defer(cwist_http_request *req) {
    /* handler_not_found re-dispatches HEAD as GET from inside cwist's error
     * path and touches res after the nested dispatch returns. */
    if (cwist_http_header_get(req->headers, "X-Fly-Head-Redispatch")) return false;
    if (is_http3(req)) return http3_can_defer();
    return req->h2_queue || req->https_conn || req->async_conn || req->client_fd >= 0;
}

static void run_inline(const fly_async_route *route, cwist_http_request *req,
                       cwist_http_response *res) {
    int64_t t0 = now_ms();
    route->handler(req, res);
    log_if_slow(t0, req, res, "inline");
}

static void dispatch(const fly_async_route *route, cwist_http_request *req,
                     cwist_http_response *res) {
    t_route_cacheable = route->cacheable;
    /* Without a deferred completion path the handler can only run on this
     * thread (the slow-request log flags it when such a run blocks). */
    if (!t_in_gate || t_pending || !can_defer(req)) {
        run_inline(route, req, res);
        return;
    }
    fly_async_lane *lane = route->lane;
    queue_state_t qs = queue_state(lane);
    if (qs == QUEUE_NO_WORKERS) {
        /* Worker threads could not start at all: keep serving inline
         * (degraded) rather than hard-down every route. */
        run_inline(route, req, res);
        return;
    }
    if (qs == QUEUE_FULL) {
        respond_busy(req, res, "queue full");
        return;
    }
    fly_async_job *job = calloc(1, sizeof(*job));
    if (!job) {
        respond_busy(req, res, "allocation failed");
        return;
    }
    job->a = cwist_async_defer(req, res);
    if (!job->a) {
        free(job);
        /* cwist refuses to defer an HTTP/3 stream when its event loop has no
         * completion queue; that loop has to answer inline. */
        if (is_http3(req)) run_inline(route, req, res);
        else respond_busy(req, res, "defer failed");
        return;
    }
    job->req = req;
    job->res = res;
    job->handler = route->handler;
    job->lane = lane;
    job->created_ms = now_ms();
    job->mutating = req->method == CWIST_HTTP_POST;
    if (route->cacheable && t_bdr_key) {
        job->store = true;
        job->version = t_bdr_version;
        snprintf(job->key, sizeof(job->key), "%s", t_bdr_key);
    }
    t_pending = job;
}

static void async_trampoline(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    dispatch((const fly_async_route *)ctx, req, res);
}

void engine_async_run(cwist_http_request *req, cwist_http_response *res,
                      cwist_handler_func handler, bool bulk) {
    fly_async_route route = { .handler = handler, .cacheable = false,
                              .lane = bulk ? &g_lane_bulk : &g_lane_main };
    dispatch(&route, req, res);
}

static void async_gate(cwist_http_request *req, cwist_http_response *res, cwist_handler_func next) {
    if (t_in_gate) {
        next(req, res);
        return;
    }
    engine_settings_appearance_refresh();
    /* Sections the admin switched off answer 404 for everyone, before the
     * BDR so no page stored while the section was on can leak out. */
    if (req->path && req->path->data && site_section_path_disabled(req->path->data)) {
        handler_not_found(req, res, CWIST_HTTP_NOT_FOUND);
        return;
    }
    char key[ENGINE_BDR_KEY_MAX];
    bool keyed = engine_bdr_key(req, key, sizeof(key));
    unsigned retry_after = 1;
    if (!traffic_guard_check(req, &retry_after)) {
        bool served = traffic_guard_action() == TRAFFIC_ACTION_CACHED && keyed &&
                      engine_bdr_serve(req, res, key);
        if (!served) {
            if (traffic_guard_action() == TRAFFIC_ACTION_TARPIT) {
                /* The operator fixes the cost, never the client. The table lock
                 * is released before this short, hard-capped delay. */
                struct timespec delay = {
                    .tv_sec = 0,
                    .tv_nsec = (long)traffic_guard_tarpit_ms() * 1000000L
                };
                while (nanosleep(&delay, &delay) != 0 && errno == EINTR) {}
            }
            traffic_guard_reject(res, retry_after);
        }
        return;
    }
    /* BDR hit: the stored reply already carries the final headers and the
     * encoded body, so neither the middleware nor the route runs. */
    if (keyed && engine_bdr_serve(req, res, key)) {
        if (g_hit_hook && req->method == CWIST_HTTP_GET &&
            !cwist_http_header_get(req->headers, "X-Fly-Head-Rewrite")) {
            fly_async_job *hit = calloc(1, sizeof(*hit));
            if (hit) {
                snprintf(hit->key, sizeof(hit->key), "%s", req->path->data);
                if (!enqueue(hit)) free(hit);
            }
        }
        return;
    }

    t_in_gate = true;
    t_bdr_key = keyed ? key : NULL;
    t_bdr_version = keyed ? engine_bdr_version_for_key(key) : 0;
    t_route_cacheable = false;
    int64_t gate_start = now_ms();
    next(req, res);
    t_in_gate = false;
    t_bdr_key = NULL;
    fly_async_job *job = t_pending;
    t_pending = NULL;
    if (!job) {
        /* The route ran inline. */
        log_if_slow(gate_start, req, res, "inline");
        if (keyed && t_route_cacheable && res->status_code < 500)
            engine_bdr_store(req, res, key, t_bdr_version);
        return;
    }
    /* Workers vanished between the room check and now: finish inline.
     * cwist holds an inline completion until dispatch acknowledges. */
    if (job && !enqueue(job)) run_job(job);
}

void engine_async_init(cwist_app *app, cwist_middleware_func compress,
                       engine_async_finish_func finish) {
    g_compress = compress;
    g_finish = finish;
    g_db = app ? app->db : NULL;
    cwist_app_use(app, async_gate);
}

static void *route_ctx(cwist_handler_func handler, bool cacheable, fly_async_lane *lane) {
    fly_async_route *route = malloc(sizeof(*route));
    if (!route) return NULL;
    route->handler = handler;
    route->cacheable = cacheable;
    route->lane = lane;
    return route;
}

static void register_get(cwist_app *app, const char *path, cwist_handler_func handler,
                         bool cacheable) {
    void *ctx = route_ctx(handler, cacheable, &g_lane_main);
    if (!ctx) {
        cwist_app_get(app, path, handler);
        return;
    }
    cwist_app_get_ex(app, path, async_trampoline, ctx, free);
}

void engine_async_get(cwist_app *app, const char *path, cwist_handler_func handler) {
    register_get(app, path, handler, false);
}

void engine_async_get_cached(cwist_app *app, const char *path, cwist_handler_func handler) {
    register_get(app, path, handler, true);
}

static void register_post(cwist_app *app, const char *path, cwist_handler_func handler,
                          fly_async_lane *lane) {
    void *ctx = route_ctx(handler, false, lane);
    if (!ctx) {
        cwist_app_post(app, path, handler);
        return;
    }
    cwist_app_post_ex(app, path, async_trampoline, ctx, free);
}

void engine_async_post(cwist_app *app, const char *path, cwist_handler_func handler) {
    register_post(app, path, handler, &g_lane_main);
}

void engine_async_post_bulk(cwist_app *app, const char *path, cwist_handler_func handler) {
    register_post(app, path, handler, &g_lane_bulk);
}

void engine_async_post_upstream(cwist_app *app, const char *path, cwist_handler_func handler) {
    register_post(app, path, handler, &g_lane_upstream);
}

void engine_async_set_hit_hook(engine_async_hit_func hook) {
    g_hit_hook = hook;
}
