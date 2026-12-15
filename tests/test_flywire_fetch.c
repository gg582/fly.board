/* Missing-file repair in a failover cluster, against two fake peers:
 *   node 1 answers 404 to every download (it lacks the bytes too);
 *   node 2 holds one video and drops the connection every PIECE bytes, as a
 *   transfer that outlives the time limit does.
 * The video sits behind more unfetchable files than the pending queue holds.
 * It must still arrive, resumed rather than restarted. */
#include "config/config.h"
#include "engine/flywire.h"
#include "engine/flywire_cluster.h"
#include "utils/utils.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEAD 70
#define VIDEO_ID (DEAD + 1)
#define VIDEO_SIZE 300000
#define PIECE 100000
#define VIDEO_PATH "public/uploads/clip.mp4"

static int failures;
#define CHECK(c, name) do { \
    if (c) printf("PASS: %s\n", name); \
    else { printf("FAIL: %s (line %d)\n", name, __LINE__); failures++; } \
} while (0)

static char byte_at(long i) { return (char)(i * 31 + i / 251); }

static int listen_local(int *port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 16) != 0 ||
        getsockname(s, (struct sockaddr *)&a, &al) != 0) exit(2);
    *port = ntohs(a.sin_port);
    return s;
}

static void send_all(int fd, const char *p, size_t n) {
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        p += w;
        n -= (size_t)w;
    }
}

static void serve(int ls, bool has_video) {
    char want[64];
    snprintf(want, sizeof(want), "GET /file/download/%d ", VIDEO_ID);
    for (;;) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) continue;
        char req[4096];
        size_t n = 0;
        while (n + 1 < sizeof(req)) {
            ssize_t r = recv(c, req + n, sizeof(req) - 1 - n, 0);
            if (r <= 0) break;
            n += (size_t)r;
            req[n] = '\0';
            if (strstr(req, "\r\n\r\n")) break;
        }
        req[n] = '\0';
        if (has_video && strncmp(req, want, strlen(want)) == 0) {
            const char *rh = strstr(req, "Range: bytes=");
            long start = rh ? atol(rh + 13) : 0;
            char head[256];
            int hl = snprintf(head, sizeof(head),
                              "HTTP/1.1 %s\r\nContent-Length: %ld\r\nConnection: close\r\n\r\n",
                              rh ? "206 Partial Content" : "200 OK", VIDEO_SIZE - start);
            send_all(c, head, (size_t)hl);
            static char body[PIECE];
            long len = VIDEO_SIZE - start < PIECE ? VIDEO_SIZE - start : PIECE;
            for (long i = 0; i < len; i++) body[i] = byte_at(start + i);
            send_all(c, body, (size_t)len);
        } else {
            static const char nf[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nNot found";
            send_all(c, nf, sizeof(nf) - 1);
        }
        shutdown(c, SHUT_WR);
        close(c);
    }
}

static pid_t spawn_peer(bool has_video, int *port) {
    int ls = listen_local(port);
    pid_t pid = fork();
    if (pid == 0) { serve(ls, has_video); _exit(0); }
    close(ls);
    return pid;
}

int main(void) {
    dir_ensure("data");
    setenv("FLY_DB_LOCATION", "data/fetch_test.db", 1);
    int p1 = 0, p2 = 0;
    fflush(stdout);
    pid_t peer1 = spawn_peer(false, &p1);
    pid_t peer2 = spawn_peer(true, &p2);

    sqlite3 *conn = NULL;
    CHECK(sqlite3_open("data/fetch_test.db", &conn) == SQLITE_OK &&
          sqlite3_exec(conn, "CREATE TABLE files(id INTEGER PRIMARY KEY, file_path TEXT, size INTEGER);"
                             "CREATE TABLE users(id INTEGER PRIMARY KEY, profile_pic TEXT);"
                             "CREATE TABLE sync_journal(seq INTEGER PRIMARY KEY AUTOINCREMENT);",
                       NULL, NULL, NULL) == SQLITE_OK, "create database");

    snprintf(g_flywire.token, sizeof(g_flywire.token), "cluster-token");
    g_flywire.n_nodes = 3;
    g_flywire.self_idx = 0;
    g_flywire.poll_seconds = 1;
    snprintf(g_flywire.nodes[0], sizeof(g_flywire.nodes[0]), "http://127.0.0.1:1");
    snprintf(g_flywire.nodes[1], sizeof(g_flywire.nodes[1]), "http://127.0.0.1:%d", p1);
    snprintf(g_flywire.nodes[2], sizeof(g_flywire.nodes[2]), "http://127.0.0.1:%d", p2);

    for (int i = 1; i <= VIDEO_ID; i++) {
        char sql[200];
        if (i < VIDEO_ID) snprintf(sql, sizeof(sql), "INSERT INTO files VALUES(%d,'public/uploads/dead%d',10)", i, i);
        else snprintf(sql, sizeof(sql), "INSERT INTO files VALUES(%d,'" VIDEO_PATH "',%d)", i, VIDEO_SIZE);
        if (sqlite3_exec(conn, sql, NULL, NULL, NULL) != SQLITE_OK) failures++;
    }
    sqlite3_close(conn);

    /* Started for the shared role state; once its thread has stopped, the
     * rounds below run inline instead of one per poll interval. */
    CHECK(flywire_cluster_start(), "start cluster");
    flywire_cluster_stop();
    sleep(3);

    struct stat st;
    int rounds = 0;
    while (rounds < 2 * VIDEO_ID && stat(VIDEO_PATH, &st) != 0) {
        flywire_primary_file_repair_iteration();
        rounds++;
    }
    CHECK(stat(VIDEO_PATH, &st) == 0 && st.st_size == VIDEO_SIZE,
          "video behind a full queue of dead files arrives over several dropped transfers");
    FILE *f = fopen(VIDEO_PATH, "rb");
    bool same = f != NULL;
    for (long i = 0; f && i < VIDEO_SIZE; i++)
        if ((char)fgetc(f) != byte_at(i)) { same = false; break; }
    if (f) fclose(f);
    CHECK(same, "resumed pieces join into the original bytes");
    CHECK(access(VIDEO_PATH ".part", F_OK) != 0, "no part file is left");
    CHECK(access("public/uploads/dead1", F_OK) != 0 && access("public/uploads/dead1.part", F_OK) != 0,
          "a 404 leaves no file behind");

    kill(peer1, SIGKILL);
    kill(peer2, SIGKILL);
    waitpid(peer1, NULL, 0);
    waitpid(peer2, NULL, 0);
    printf(failures ? "\n%d failure(s)\n" : "\nall passed\n", failures);
    return failures ? 1 : 0;
}
