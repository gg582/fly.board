#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define TAG_SIZE 80
#define OUTPUT_SIZE 8192

typedef struct {
    char root[PATH_MAX];
    char service[128];
    char brew[PATH_MAX];
    char brew_user[128];
    char brew_home[PATH_MAX];
    char release_url[512];
    char health_url[512];
    char state_path[PATH_MAX];
    char status_path[PATH_MAX];
    char lock_path[PATH_MAX];
    int interval;
    int jobs;
    bool once;
    bool enable_cwist;
    bool enable_flyboard;
} autoupdate_config;

typedef struct {
    char last[TAG_SIZE];
    char failed[TAG_SIZE];
} autoupdate_state;

static volatile sig_atomic_t autoupdate_stop;

/* Last message logged in the current cycle, for the status file that the
 * fly.board admin dashboard shows. */
static char autoupdate_cycle_msg[512];

static void autoupdate_log(const char *fmt, ...) {
    va_list ap;
    fprintf(stderr, "[autoupdate] ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    va_start(ap, fmt);
    vsnprintf(autoupdate_cycle_msg, sizeof(autoupdate_cycle_msg), fmt, ap);
    va_end(ap);
    for (char *p = autoupdate_cycle_msg; *p; p++)
        if (*p == '\n' || *p == '\r') *p = ' ';
    fputc('\n', stderr);
    fflush(stderr);
}

static int autoupdate_wait(pid_t pid) {
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

static int autoupdate_run(char *const argv[]) {
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
    if (rc != 0) {
        errno = rc;
        autoupdate_log("cannot run %s: %s", argv[0], strerror(errno));
        return -1;
    }
    return autoupdate_wait(pid);
}

static int autoupdate_capture(char *const argv[], char *out, size_t out_size) {
    int pipefd[2];
    if (out_size == 0 || pipe(pipefd) != 0) return -1;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);
    if (rc != 0) {
        close(pipefd[0]);
        errno = rc;
        return -1;
    }
    size_t used = 0;
    bool overflow = false;
    for (;;) {
        char buf[4096];
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            close(pipefd[0]);
            autoupdate_wait(pid);
            return -1;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (used + 1 < out_size) out[used++] = buf[i];
            else overflow = true;
        }
    }
    close(pipefd[0]);
    out[used] = '\0';
    rc = autoupdate_wait(pid);
    while (used > 0 && isspace((unsigned char)out[used - 1])) out[--used] = '\0';
    return overflow ? -1 : rc;
}

static bool autoupdate_valid_tag(const char *tag) {
    if (!tag[0] || tag[0] == '-' || strlen(tag) >= TAG_SIZE) return false;
    for (const unsigned char *p = (const unsigned char *)tag; *p; p++) {
        if (!isalnum(*p) && *p != '.' && *p != '_' && *p != '-') return false;
    }
    return true;
}

static bool autoupdate_parse_tag(const char *json, char *tag, size_t tag_size) {
    const char *p = strstr(json, "\"tag_name\"");
    if (!p) return false;
    p = strchr(p + 10, ':');
    if (!p) return false;
    p++;
    while (isspace((unsigned char)*p)) p++;
    if (*p++ != '"') return false;
    size_t n = 0;
    while (*p && *p != '"') {
        if (*p == '\\' || n + 1 >= tag_size) return false;
        tag[n++] = *p++;
    }
    if (*p != '"') return false;
    tag[n] = '\0';
    return autoupdate_valid_tag(tag);
}

static int autoupdate_path(char *out, size_t size, const char *root, const char *name) {
    int n = snprintf(out, size, "%s/%s", root, name);
    return n < 0 || (size_t)n >= size ? -1 : 0;
}

static void autoupdate_state_load(const autoupdate_config *cfg, autoupdate_state *state) {
    memset(state, 0, sizeof(*state));
    FILE *f = fopen(cfg->state_path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *value = NULL;
        char *target = NULL;
        if (!strncmp(line, "last=", 5)) {
            value = line + 5;
            target = state->last;
        } else if (!strncmp(line, "failed=", 7)) {
            value = line + 7;
            target = state->failed;
        }
        if (value && (!value[0] || autoupdate_valid_tag(value))) memcpy(target, value, strlen(value) + 1);
    }
    fclose(f);
}

static int autoupdate_state_save(const autoupdate_config *cfg, const autoupdate_state *state) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", cfg->state_path) >= (int)sizeof(tmp)) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    bool ok = fprintf(f, "last=%s\nfailed=%s\n", state->last, state->failed) >= 0 &&
              fflush(f) == 0 && fsync(fd) == 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, cfg->state_path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* Result of the last cycle, read by fly.board's admin dashboard:
 * at=<epoch> ok=<0|1> message=<last log line of the cycle>. Best effort. */
static void autoupdate_status_save(const autoupdate_config *cfg, bool ok) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", cfg->status_path) >= (int)sizeof(tmp)) return;
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    bool written = fprintf(f, "at=%lld\nok=%d\nmessage=%s\n", (long long)time(NULL), ok ? 1 : 0,
                           autoupdate_cycle_msg) >= 0;
    if (fclose(f) != 0 || !written || rename(tmp, cfg->status_path) != 0) unlink(tmp);
}

static int autoupdate_copy(const char *src, const char *dst) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", dst) >= (int)sizeof(tmp)) return -1;
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    struct stat st;
    if (fstat(in, &st) != 0) {
        close(in);
        return -1;
    }
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
    if (out < 0) {
        close(in);
        return -1;
    }
    bool ok = true;
    char buf[65536];
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        ssize_t done = 0;
        while (done < n) {
            ssize_t written = write(out, buf + done, (size_t)(n - done));
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) {
                ok = false;
                break;
            }
            done += written;
        }
        if (!ok) break;
    }
    if (fsync(out) != 0) ok = false;
    if (close(out) != 0) ok = false;
    close(in);
    if (!ok || rename(tmp, dst) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int autoupdate_replace(const autoupdate_config *cfg, const char *name, const char *backup_name) {
    char live[PATH_MAX], next[PATH_MAX], backup[PATH_MAX], next_name[128];
    if (snprintf(next_name, sizeof(next_name), "%s.new", name) >= (int)sizeof(next_name) ||
        autoupdate_path(live, sizeof(live), cfg->root, name) != 0 ||
        autoupdate_path(next, sizeof(next), cfg->root, next_name) != 0 ||
        autoupdate_path(backup, sizeof(backup), cfg->root, backup_name) != 0) return -1;
    if (autoupdate_copy(live, backup) != 0) return -1;
    return rename(next, live);
}

static int autoupdate_rollback(const autoupdate_config *cfg) {
    char live[PATH_MAX], backup[PATH_MAX], rollback[PATH_MAX];
    if (autoupdate_path(live, sizeof(live), cfg->root, "fly_board") != 0 ||
        autoupdate_path(backup, sizeof(backup), cfg->root, "fly_board.prev") != 0 ||
        autoupdate_path(rollback, sizeof(rollback), cfg->root, "fly_board.rollback") != 0) return -1;
    if (autoupdate_copy(backup, rollback) != 0 || rename(rollback, live) != 0) return -1;
    char *restart[] = {"systemctl", "restart", (char *)cfg->service, NULL};
    return autoupdate_run(restart);
}

static int autoupdate_health(const autoupdate_config *cfg) {
    for (int attempt = 0; attempt < 15; attempt++) {
        char *active[] = {"systemctl", "is-active", "--quiet", (char *)cfg->service, NULL};
        if (autoupdate_run(active) == 0) {
            if (!cfg->health_url[0]) return 0;
            char *http[] = {"curl", "-fsSk", "--max-time", "10", "-o", "/dev/null", (char *)cfg->health_url, NULL};
            if (autoupdate_run(http) == 0) return 0;
        }
        sleep(1);
    }
    return -1;
}

static int autoupdate_latest_release(const autoupdate_config *cfg, char *tag) {
    char json[OUTPUT_SIZE];
    char *curl[] = {"curl", "-fsSL", "--max-time", "30", "--retry", "2", (char *)cfg->release_url, NULL};
    if (autoupdate_capture(curl, json, sizeof(json)) != 0 || !autoupdate_parse_tag(json, tag, TAG_SIZE)) {
        autoupdate_log("cannot read the latest fly.board release");
        return -1;
    }
    return 0;
}

static int autoupdate_git_output(const char *root, char *const args[], char *out, size_t size) {
    char *argv[16] = {"git", "-C", (char *)root};
    size_t n = 3;
    for (size_t i = 0; args[i] && n + 1 < sizeof(argv) / sizeof(argv[0]); i++) argv[n++] = args[i];
    argv[n] = NULL;
    return autoupdate_capture(argv, out, size);
}

static int autoupdate_git(const char *root, char *const args[]) {
    char *argv[16] = {"git", "-C", (char *)root};
    size_t n = 3;
    for (size_t i = 0; args[i] && n + 1 < sizeof(argv) / sizeof(argv[0]); i++) argv[n++] = args[i];
    argv[n] = NULL;
    return autoupdate_run(argv);
}

static bool autoupdate_instance_path(const char *path) {
    static const char *const names[] = {
        "admin.settings", "backup.settings", "blog.settings", "fonts.settings",
        "flywire.settings", "layout.settings", "robots.settings", "s3.settings",
        "server.crt", "server.key", "upload.settings"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!strcmp(path, names[i])) return true;
    }
    return !strncmp(path, "data/.compress/", 15);
}

static bool autoupdate_source_changes(const autoupdate_config *cfg) {
    char changes[OUTPUT_SIZE];
    char *args[] = {"diff", "--name-only", "HEAD", "--", NULL};
    if (autoupdate_git_output(cfg->root, args, changes, sizeof(changes)) != 0) return true;
    char *save = NULL;
    for (char *line = strtok_r(changes, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!autoupdate_instance_path(line)) {
            autoupdate_log("tracked source change blocks the update: %s", line);
            return true;
        }
    }
    return false;
}

static int autoupdate_release(const autoupdate_config *cfg, autoupdate_state *state,
                              char *release_tag, bool *changed, bool *blocked) {
    *changed = false;
    *blocked = false;
    release_tag[0] = '\0';
    char *fetch_main[] = {"fetch", "--no-tags", "origin", "main", NULL};
    if (autoupdate_git(cfg->root, fetch_main) != 0 || autoupdate_latest_release(cfg, release_tag) != 0) return -1;
    if (!strcmp(state->failed, release_tag)) {
        autoupdate_log("release %s is blocked after a failed health check", release_tag);
        *blocked = true;
        return 0;
    }
    if (!strcmp(state->last, release_tag)) return 0;
    char *fetch_tag[] = {"fetch", "--no-tags", "origin", "tag", release_tag, NULL};
    if (autoupdate_git(cfg->root, fetch_tag) != 0) return -1;
    char tag_ref[TAG_SIZE + 16], head[128], released[128];
    snprintf(tag_ref, sizeof(tag_ref), "%s^{commit}", release_tag);
    char *tag_args[] = {"rev-parse", tag_ref, NULL};
    char *head_args[] = {"rev-parse", "HEAD", NULL};
    if (autoupdate_git_output(cfg->root, tag_args, released, sizeof(released)) != 0 ||
        autoupdate_git_output(cfg->root, head_args, head, sizeof(head)) != 0) return -1;
    char *on_main[] = {"merge-base", "--is-ancestor", released, "origin/main", NULL};
    if (autoupdate_git(cfg->root, on_main) != 0) {
        autoupdate_log("release %s is not on origin/main; refusing it", release_tag);
        *blocked = true;
        return 0;
    }
    if (!strcmp(head, released)) {
        /* The source is there but no build of it was recorded: an earlier
         * cycle was interrupted after the merge, or someone pulled by hand.
         * Build it, or the node would keep running the old binary for good. */
        autoupdate_log("fly.board release %s is checked out but not built yet", release_tag);
        *changed = true;
        return 0;
    }
    char *already[] = {"merge-base", "--is-ancestor", released, head, NULL};
    if (autoupdate_git(cfg->root, already) == 0) {
        snprintf(state->last, TAG_SIZE, "%s", release_tag);
        state->failed[0] = '\0';
        return autoupdate_state_save(cfg, state);
    }
    if (autoupdate_source_changes(cfg)) {
        autoupdate_log("tracked source changes are present; refusing to overwrite them");
        *blocked = true;
        return 0;
    }
    char *linear[] = {"merge-base", "--is-ancestor", head, released, NULL};
    if (autoupdate_git(cfg->root, linear) != 0) {
        autoupdate_log("release %s is not a fast-forward; local history is preserved", release_tag);
        *blocked = true;
        return 0;
    }
    char *merge[] = {"merge", "--ff-only", released, NULL};
    if (autoupdate_git(cfg->root, merge) != 0) {
        autoupdate_log("fast-forward to %s failed; no reset was attempted", release_tag);
        *blocked = true;
        return 0;
    }
    autoupdate_log("fly.board release %s is ready to build", release_tag);
    *changed = true;
    return 0;
}

static int autoupdate_brew_command(const autoupdate_config *cfg, char *const args[], char *out, size_t out_size) {
    char *argv[24];
    size_t n = 0;
    char home_env[PATH_MAX + 6], user_env[136], logname_env[144];
    if (cfg->brew_user[0]) {
        snprintf(home_env, sizeof(home_env), "HOME=%s", cfg->brew_home);
        snprintf(user_env, sizeof(user_env), "USER=%s", cfg->brew_user);
        snprintf(logname_env, sizeof(logname_env), "LOGNAME=%s", cfg->brew_user);
        argv[n++] = "runuser";
        argv[n++] = "-u";
        argv[n++] = (char *)cfg->brew_user;
        argv[n++] = "--";
        argv[n++] = "env";
        argv[n++] = home_env;
        argv[n++] = user_env;
        argv[n++] = logname_env;
    }
    argv[n++] = (char *)cfg->brew;
    for (size_t i = 0; args[i] && n + 1 < sizeof(argv) / sizeof(argv[0]); i++) argv[n++] = args[i];
    argv[n] = NULL;
    if (cfg->brew_user[0] && chdir("/") != 0) return -1;
    int rc = out ? autoupdate_capture(argv, out, out_size) : autoupdate_run(argv);
    if (cfg->brew_user[0] && chdir(cfg->root) != 0) {
        autoupdate_log("cannot restore the site directory after brew: %s", strerror(errno));
        return -1;
    }
    return rc;
}

static int autoupdate_cwist(const autoupdate_config *cfg, bool *changed) {
    *changed = false;
    if (!cfg->enable_cwist) return 0;
    char *update[] = {"update", NULL};
    if (autoupdate_brew_command(cfg, update, NULL, 0) != 0) {
        autoupdate_log("brew update failed; keeping the installed CWIST");
        return 0;
    }
    char outdated[OUTPUT_SIZE];
    char *check[] = {"outdated", "--formula", "c4punks/cwist/cwist", NULL};
    int check_rc = autoupdate_brew_command(cfg, check, outdated, sizeof(outdated));
    if ((check_rc != 0 && check_rc != 1) || (check_rc == 1 && !outdated[0])) {
        autoupdate_log("cannot check the Homebrew CWIST version");
        return -1;
    }
    if (!outdated[0]) return 0;
    autoupdate_log("Homebrew CWIST update: %s", outdated);
    char *upgrade[] = {"upgrade", "c4punks/cwist/cwist", NULL};
    if (autoupdate_brew_command(cfg, upgrade, NULL, 0) != 0) {
        autoupdate_log("CWIST upgrade failed; keeping the current fly.board binary");
        return -1;
    }
    char installed[OUTPUT_SIZE];
    char *list[] = {"list", "--versions", "cwist", NULL};
    if (autoupdate_brew_command(cfg, list, installed, sizeof(installed)) == 0) autoupdate_log("installed %s", installed);
    *changed = true;
    return 0;
}

static int autoupdate_build_restart(const autoupdate_config *cfg, bool build_daemon, bool *self_updated) {
    *self_updated = false;
    char prefix[PATH_MAX], prefix_arg[PATH_MAX + 32], jobs[32];
    char *prefix_args[] = {"--prefix", NULL};
    if (autoupdate_brew_command(cfg, prefix_args, prefix, sizeof(prefix)) != 0 ||
        snprintf(prefix_arg, sizeof(prefix_arg), "CWIST_PREFIX=%s/opt/cwist", prefix) >= (int)sizeof(prefix_arg)) return -1;
    snprintf(jobs, sizeof(jobs), "-j%d", cfg->jobs);
    char *make[] = {"make", jobs, "TARGET=fly_board.new",
                    "CWIST_ROOT=/tmp/flyboard-no-cwist-source", prefix_arg,
                    "fly_board.new", "mail-tools", build_daemon ? "fly-autoupdate.new" : NULL, NULL};
    autoupdate_log("building replacement executables");
    if (autoupdate_run(make) != 0) return -1;
    if (autoupdate_replace(cfg, "fly_board", "fly_board.prev") != 0) {
        autoupdate_log("cannot install the new fly.board binary; the old binary is untouched");
        return -1;
    }
    char *restart[] = {"systemctl", "restart", (char *)cfg->service, NULL};
    if (autoupdate_run(restart) != 0 || autoupdate_health(cfg) != 0) {
        autoupdate_log("health check failed; restoring fly_board.prev");
        if (autoupdate_rollback(cfg) == 0) autoupdate_health(cfg);
        return -1;
    }
    char next_daemon[PATH_MAX];
    if (autoupdate_path(next_daemon, sizeof(next_daemon), cfg->root, "fly-autoupdate.new") == 0 &&
        access(next_daemon, F_OK) == 0) {
        if (autoupdate_replace(cfg, "fly-autoupdate", "fly-autoupdate.prev") == 0) *self_updated = true;
        else autoupdate_log("fly.board is healthy, but the updater binary could not be replaced");
    }
    autoupdate_log("update is active and healthy");
    return 0;
}

static bool autoupdate_env_bool(const char *name, bool fallback) {
    const char *value = getenv(name);
    if (!value || !value[0]) return fallback;
    return !(!strcmp(value, "0") || !strcmp(value, "false") || !strcmp(value, "off"));
}

static void autoupdate_env_path(char *out, size_t size, const char *name, const char *fallback) {
    const char *value = getenv(name);
    snprintf(out, size, "%s", value && value[0] ? value : fallback);
}

static void autoupdate_signal(int sig) {
    (void)sig;
    autoupdate_stop = 1;
}

static int autoupdate_lock(const autoupdate_config *cfg) {
    int fd = open(cfg->lock_path, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        errno = EALREADY;
        return -1;
    }
    return fd;
}

#ifndef AUTOUPDATE_TEST
int main(int argc, char **argv) {
    autoupdate_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    autoupdate_env_path(cfg.root, sizeof(cfg.root), "FLY_AUTOUPDATE_ROOT", "/root/fly.board");
    autoupdate_env_path(cfg.service, sizeof(cfg.service), "FLY_AUTOUPDATE_SERVICE", "flyboard.service");
    autoupdate_env_path(cfg.brew, sizeof(cfg.brew), "FLY_AUTOUPDATE_BREW", "/home/linuxbrew/.linuxbrew/bin/brew");
    autoupdate_env_path(cfg.brew_user, sizeof(cfg.brew_user), "FLY_AUTOUPDATE_BREW_USER", "");
    autoupdate_env_path(cfg.brew_home, sizeof(cfg.brew_home), "FLY_AUTOUPDATE_BREW_HOME", "");
    if (cfg.brew_user[0] && !cfg.brew_home[0]) snprintf(cfg.brew_home, sizeof(cfg.brew_home), "/home/%s", cfg.brew_user);
    autoupdate_env_path(cfg.release_url, sizeof(cfg.release_url), "FLY_AUTOUPDATE_RELEASE_URL",
                        "https://api.github.com/repos/gg582/fly.board/releases/latest");
    const char *health_env = getenv("FLY_AUTOUPDATE_HEALTH_URL");
    snprintf(cfg.health_url, sizeof(cfg.health_url), "%s", health_env ? health_env : "https://127.0.0.1/");
    const char *state_env = getenv("FLY_AUTOUPDATE_STATE");
    if (state_env && state_env[0]) snprintf(cfg.state_path, sizeof(cfg.state_path), "%s", state_env);
    else autoupdate_path(cfg.state_path, sizeof(cfg.state_path), cfg.root, "data/.autoupdate.state");
    {
        /* Cycle status lives next to the state file: <x>.state -> <x>.status. */
        size_t sl = strlen(cfg.state_path);
        if (sl > 6 && !strcmp(cfg.state_path + sl - 6, ".state"))
            snprintf(cfg.status_path, sizeof(cfg.status_path), "%.*s.status", (int)(sl - 6), cfg.state_path);
        else
            snprintf(cfg.status_path, sizeof(cfg.status_path), "%.*s.status", (int)(sizeof(cfg.status_path) - 8), cfg.state_path);
    }
    const char *lock = getenv("FLY_AUTOUPDATE_LOCK");
    if (lock && lock[0]) snprintf(cfg.lock_path, sizeof(cfg.lock_path), "%s", lock);
    else autoupdate_path(cfg.lock_path, sizeof(cfg.lock_path), cfg.root, "data/.autoupdate.lock");
    cfg.interval = getenv("FLY_AUTOUPDATE_INTERVAL") ? atoi(getenv("FLY_AUTOUPDATE_INTERVAL")) : 300;
    cfg.jobs = getenv("FLY_AUTOUPDATE_MAKE_JOBS") ? atoi(getenv("FLY_AUTOUPDATE_MAKE_JOBS")) : 2;
    cfg.enable_cwist = autoupdate_env_bool("FLY_AUTOUPDATE_CWIST", true);
    cfg.enable_flyboard = autoupdate_env_bool("FLY_AUTOUPDATE_FLYBOARD", true);
    cfg.once = argc == 2 && !strcmp(argv[1], "--once");
    if ((argc == 2 && !cfg.once) || argc > 2 || cfg.root[0] != '/' || cfg.interval < 30 || cfg.jobs < 1 || cfg.jobs > 64) {
        fprintf(stderr, "usage: fly-autoupdate [--once]\n");
        return 2;
    }
    if (chdir(cfg.root) != 0) {
        autoupdate_log("cannot enter %s: %s", cfg.root, strerror(errno));
        return 1;
    }
    int lock_fd = autoupdate_lock(&cfg);
    if (lock_fd < 0) {
        autoupdate_log("another updater is running or the lock is unavailable");
        return 1;
    }
    setenv("HOMEBREW_NO_AUTO_UPDATE", "1", 0);
    setenv("HOMEBREW_NO_INSTALL_CLEANUP", "1", 0);
    struct sigaction sa = {0};
    sa.sa_handler = autoupdate_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    autoupdate_state state;
    autoupdate_state_load(&cfg, &state);
    autoupdate_log("started (release-only fly.board, Homebrew CWIST)");
    do {
        bool cwist_changed = false, release_changed = false, blocked = false;
        bool cycle_ok = true;
        char release_tag[TAG_SIZE] = {0};
        autoupdate_cycle_msg[0] = '\0';
        /* A broken Homebrew must not hold back fly.board releases: they
         * build against whatever CWIST is installed. */
        if (autoupdate_cwist(&cfg, &cwist_changed) != 0) cycle_ok = false;
        /* A release that failed with the old CWIST may work with the new one. */
        if (cwist_changed) state.failed[0] = '\0';
        if (cfg.enable_flyboard) {
            if (autoupdate_release(&cfg, &state, release_tag, &release_changed, &blocked) != 0) {
                autoupdate_log("release check failed; local files were not reset");
                cycle_ok = false;
            }
        }
        if (blocked) cycle_ok = false;
        if (!blocked && (cwist_changed || release_changed)) {
            bool self_updated = false;
            if (autoupdate_build_restart(&cfg, release_changed, &self_updated) == 0) {
                if (release_changed) {
                    snprintf(state.last, TAG_SIZE, "%s", release_tag);
                    state.failed[0] = '\0';
                    if (autoupdate_state_save(&cfg, &state) != 0) autoupdate_log("cannot persist the updater state");
                }
                if (self_updated && !cfg.once) {
                    char daemon[PATH_MAX];
                    if (autoupdate_path(daemon, sizeof(daemon), cfg.root, "fly-autoupdate") == 0) {
                        char *next_argv[] = {daemon, NULL};
                        autoupdate_log("restarting with the updated updater");
                        autoupdate_status_save(&cfg, true);
                        close(lock_fd);
                        execv(daemon, next_argv);
                        autoupdate_log("cannot restart the updater: %s", strerror(errno));
                        return 1;
                    }
                }
            } else {
                cycle_ok = false;
                if (release_changed) {
                    snprintf(state.failed, TAG_SIZE, "%s", release_tag);
                    if (autoupdate_state_save(&cfg, &state) != 0) autoupdate_log("cannot record the failed release");
                }
            }
        }
        autoupdate_status_save(&cfg, cycle_ok);
        if (!cfg.once) {
            time_t deadline = time(NULL) + cfg.interval;
            while (!autoupdate_stop) {
                time_t left = deadline - time(NULL);
                if (left <= 0) break;
                sleep((unsigned int)left > 5 ? 5 : (unsigned int)left);
            }
        }
    } while (!cfg.once && !autoupdate_stop);
    close(lock_fd);
    autoupdate_log("stopped");
    return 0;
}
#endif
