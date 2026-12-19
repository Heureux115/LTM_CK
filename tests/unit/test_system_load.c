#define _POSIX_C_SOURCE 200809L

#include "server/db/db.h"
#include "shared/buffer.h"
#include "shared/frame.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/prctl.h>
#endif

#if defined(__SANITIZE_ADDRESS__)
#define SYSLOAD_IS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SYSLOAD_IS_ASAN 1
#endif
#endif
#ifndef SYSLOAD_IS_ASAN
#define SYSLOAD_IS_ASAN 0
#endif

#define CHECK_OR_FAIL(cond, msg)                                                \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fail_with_context(__FILE__, __LINE__, (msg));                       \
        }                                                                       \
    } while (0)

#define MAX_PENDING_REQS_PER_CLIENT 64u
#define MAX_PENDING_ACKS_PER_CLIENT 512u
#define CLIENT_OUTBUF_CAPACITY (256u * 1024u)
#define TRACKER_BUCKETS 65536u

/* ========================================================================= */
/* Global emergency cleanup state (tránh orphan chat-server khi test fail)   */
/* ========================================================================= */

static pid_t g_active_server_pid = -1;
static char g_active_tmpdir[256] = {0};

static void unlink_if_exists(const char *path)
{
    if (path != NULL && path[0] != '\0') {
        unlink(path);
    }
}

static void cleanup_tmpdir_files(const char *tmpdir)
{
    if (tmpdir == NULL || tmpdir[0] == '\0') {
        return;
    }
    const char *files[] = {
        "chat.db",
        "chat.db-wal",
        "chat.db-shm",
        "server.log",
        "server.log.1",
        "server.log.2",
        "server.log.3",
        "server.stdout.log"
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", tmpdir, files[i]);
        unlink_if_exists(path);
    }
    rmdir(tmpdir);
}

static void dump_server_tail_for_debug(const char *tmpdir)
{
    if (tmpdir == NULL || tmpdir[0] == '\0') {
        return;
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/server.stdout.log", tmpdir);
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        return;
    }
    if (fseek(f, 0, SEEK_END) == 0) {
        long sz = ftell(f);
        long start = (sz > 2048) ? (sz - 2048) : 0;
        if (fseek(f, start, SEEK_SET) == 0) {
            char buf[2049];
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            buf[n] = '\0';
            fprintf(stderr, "--- Tail of %s ---\n%s\n--- End tail ---\n", path, buf);
        }
    }
    fclose(f);
}

static void emergency_cleanup(void)
{
    if (g_active_server_pid > 0) {
        kill(g_active_server_pid, SIGTERM);
        for (int i = 0; i < 20; ++i) {
            int st = 0;
            pid_t r = waitpid(g_active_server_pid, &st, WNOHANG);
            if (r == g_active_server_pid || (r == -1 && errno == ECHILD)) {
                g_active_server_pid = -1;
                break;
            }
            struct timespec ts = {0, 20000000L}; /* 20ms */
            nanosleep(&ts, NULL);
        }
        if (g_active_server_pid > 0) {
            kill(g_active_server_pid, SIGKILL);
            waitpid(g_active_server_pid, NULL, 0);
            g_active_server_pid = -1;
        }
    }
    if (g_active_tmpdir[0] != '\0') {
        cleanup_tmpdir_files(g_active_tmpdir);
        g_active_tmpdir[0] = '\0';
    }
}

static void fail_with_context(const char *file, int line, const char *msg)
{
    fprintf(stderr, "\n[FAIL] %s:%d: %s\n", file, line, msg);
    if (g_active_tmpdir[0] != '\0') {
        dump_server_tail_for_debug(g_active_tmpdir);
    }
    exit(EXIT_FAILURE);
}

/* ========================================================================= */
/* Time, sleep & percentile helpers                                          */
/* ========================================================================= */

static int64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int64_t monotonic_ms(void)
{
    return monotonic_ns() / 1000000LL;
}

static void sleep_ms(int ms)
{
    if (ms <= 0) {
        return;
    }
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {
    }
}

typedef struct {
    double *samples;
    size_t count;
    size_t capacity;
} LatencyVec;

static void latency_vec_init(LatencyVec *v, size_t initial_cap)
{
    v->capacity = initial_cap > 0 ? initial_cap : 64;
    v->samples = malloc(v->capacity * sizeof(double));
    CHECK_OR_FAIL(v->samples != NULL, "malloc LatencyVec");
    v->count = 0;
}

static void latency_vec_push(LatencyVec *v, double val_ms)
{
    if (v->count == v->capacity) {
        size_t next_cap = v->capacity * 2u;
        double *next = realloc(v->samples, next_cap * sizeof(double));
        CHECK_OR_FAIL(next != NULL, "realloc LatencyVec");
        v->samples = next;
        v->capacity = next_cap;
    }
    v->samples[v->count++] = val_ms;
}

static void latency_vec_destroy(LatencyVec *v)
{
    free(v->samples);
    v->samples = NULL;
    v->count = 0;
    v->capacity = 0;
}

static int cmp_double(const void *a, const void *b)
{
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

typedef struct {
    double p50;
    double p95;
    double p99;
    double max;
    double avg;
} LatencySummary;

static LatencySummary latency_vec_summarize(const LatencyVec *v)
{
    LatencySummary s = {0};
    if (v == NULL || v->count == 0) {
        return s;
    }
    double *copy = malloc(v->count * sizeof(double));
    CHECK_OR_FAIL(copy != NULL, "malloc sort copy");
    double sum = 0.0;
    for (size_t i = 0; i < v->count; ++i) {
        copy[i] = v->samples[i];
        sum += copy[i];
    }
    qsort(copy, v->count, sizeof(double), cmp_double);

    size_t idx50 = (size_t)((double)(v->count - 1) * 0.50);
    size_t idx95 = (size_t)((double)(v->count - 1) * 0.95);
    size_t idx99 = (size_t)((double)(v->count - 1) * 0.99);
    s.p50 = copy[idx50];
    s.p95 = copy[idx95];
    s.p99 = copy[idx99];
    s.max = copy[v->count - 1];
    s.avg = sum / (double)v->count;
    free(copy);
    return s;
}

/* ========================================================================= */
/* Process metrics (/proc/<pid>/fd, /proc/<pid>/statm)                       */
/* ========================================================================= */

static size_t get_pid_open_fd_count(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
    DIR *d = opendir(path);
    if (d == NULL) {
        return 0;
    }
    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] != '.') {
            ++count;
        }
    }
    closedir(d);
    return count;
}

static long get_pid_rss_kb(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/statm", (int)pid);
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        return 0;
    }
    long total_pages = 0;
    long resident_pages = 0;
    long rss_kb = 0;
    if (fscanf(f, "%ld %ld", &total_pages, &resident_pages) == 2) {
        long page_size = sysconf(_SC_PAGESIZE);
        if (page_size > 0) {
            rss_kb = (resident_pages * page_size) / 1024L;
        }
    }
    fclose(f);
    return rss_kb;
}

/* ========================================================================= */
/* Server Supervisor (spawns real bin/chat-server on ephemeral port)         */
/* ========================================================================= */

typedef struct {
    pid_t pid;
    uint16_t port;
    char server_bin[256];
    char tmpdir[256];
    char db_path[512];
    char log_path[512];
    char stdout_path[512];
} ServerProcess;

static void resolve_server_binary(char *out_path, size_t out_size)
{
    const char *env_bin = getenv("CHAT_SERVER_BIN");
    if (env_bin != NULL && env_bin[0] != '\0') {
        snprintf(out_path, out_size, "%s", env_bin);
        CHECK_OR_FAIL(access(out_path, X_OK) == 0, "CHAT_SERVER_BIN is not executable");
        return;
    }
#if SYSLOAD_IS_ASAN
    if (access("./bin/chat-server-sanitize", X_OK) == 0) {
        snprintf(out_path, out_size, "./bin/chat-server-sanitize");
        return;
    }
#endif
    if (access("./bin/chat-server", X_OK) == 0) {
        snprintf(out_path, out_size, "./bin/chat-server");
        return;
    }
    CHECK_OR_FAIL(false, "Cannot find executable ./bin/chat-server");
}

static long get_file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0) {
        return (long)st.st_size;
    }
    return 0;
}

static void server_init_env(ServerProcess *srv)
{
    memset(srv, 0, sizeof(*srv));
    srv->pid = -1;
    resolve_server_binary(srv->server_bin, sizeof(srv->server_bin));

    char tmpl[] = "/tmp/tcp_chat_sysload_XXXXXX";
    char *created = mkdtemp(tmpl);
    CHECK_OR_FAIL(created != NULL, "mkdtemp failed");
    snprintf(srv->tmpdir, sizeof(srv->tmpdir), "%s", created);
    snprintf(g_active_tmpdir, sizeof(g_active_tmpdir), "%s", created);

    snprintf(srv->db_path, sizeof(srv->db_path), "%s/chat.db", srv->tmpdir);
    snprintf(srv->log_path, sizeof(srv->log_path), "%s/server.log", srv->tmpdir);
    snprintf(srv->stdout_path, sizeof(srv->stdout_path), "%s/server.stdout.log", srv->tmpdir);
}

static void server_start(ServerProcess *srv)
{
    CHECK_OR_FAIL(srv->pid == -1, "server already running");
    long start_offset = get_file_size(srv->stdout_path);

    fflush(NULL);
    pid_t pid = fork();
    CHECK_OR_FAIL(pid >= 0, "fork failed");

    if (pid == 0) {
#ifdef __linux__
        prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        int logfd = open(srv->stdout_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            if (logfd > STDERR_FILENO) {
                close(logfd);
            }
        }
        setenv("CHAT_HOST", "127.0.0.1", 1);
        setenv("CHAT_PORT", "0", 1);
        setenv("CHAT_DB_PATH", srv->db_path, 1);
        setenv("CHAT_LOG_PATH", srv->log_path, 1);
        setenv("CHAT_DISABLE_RATE_LIMIT", "1", 1);

        char *const argv[] = {srv->server_bin, NULL};
        execv(srv->server_bin, argv);
        _exit(127);
    }

    srv->pid = pid;
    g_active_server_pid = pid;
    srv->port = 0;

    int64_t deadline = monotonic_ms() + 8000;
    while (monotonic_ms() < deadline) {
        int st = 0;
        pid_t dead = waitpid(srv->pid, &st, WNOHANG);
        if (dead == srv->pid) {
            srv->pid = -1;
            g_active_server_pid = -1;
            CHECK_OR_FAIL(false, "chat-server exited prematurely during startup");
        }

        FILE *f = fopen(srv->stdout_path, "r");
        if (f != NULL) {
            if (fseek(f, start_offset, SEEK_SET) == 0) {
                char buf[4096];
                size_t n = fread(buf, 1, sizeof(buf) - 1, f);
                buf[n] = '\0';
                const char *marker = "Listening on 127.0.0.1:";
                char *pos = strstr(buf, marker);
                if (pos != NULL) {
                    char *num_start = pos + strlen(marker);
                    char *nl = strchr(num_start, '\n');
                    if (nl != NULL) {
                        unsigned parsed_port = 0;
                        if (sscanf(num_start, "%u", &parsed_port) == 1 &&
                            parsed_port > 0 && parsed_port <= 65535) {
                            srv->port = (uint16_t)parsed_port;
                            fclose(f);
                            return;
                        }
                    }
                }
            }
            fclose(f);
        }
        sleep_ms(5);
    }

    CHECK_OR_FAIL(false, "Timed out waiting for chat-server Listening line");
}

static void server_stop(ServerProcess *srv)
{
    if (srv == NULL || srv->pid <= 0) {
        return;
    }
    CHECK_OR_FAIL(kill(srv->pid, SIGTERM) == 0, "SIGTERM server failed");

    int64_t deadline = monotonic_ms() + (SYSLOAD_IS_ASAN ? 12000 : 6000);
    int status = 0;
    bool exited = false;
    while (monotonic_ms() < deadline) {
        pid_t r = waitpid(srv->pid, &status, WNOHANG);
        if (r == srv->pid) {
            exited = true;
            break;
        }
        sleep_ms(10);
    }
    if (!exited) {
        kill(srv->pid, SIGKILL);
        waitpid(srv->pid, &status, 0);
        srv->pid = -1;
        g_active_server_pid = -1;
        CHECK_OR_FAIL(false, "chat-server did not exit cleanly within SIGTERM timeout");
    }

    srv->pid = -1;
    g_active_server_pid = -1;
    CHECK_OR_FAIL(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                  "chat-server exited with non-zero status (or ASan/LSan error)");
}

static void server_cleanup(ServerProcess *srv)
{
    if (srv == NULL) {
        return;
    }
    if (srv->pid > 0) {
        server_stop(srv);
    }
    cleanup_tmpdir_files(srv->tmpdir);
    if (strcmp(g_active_tmpdir, srv->tmpdir) == 0) {
        g_active_tmpdir[0] = '\0';
    }
}

/* ========================================================================= */
/* Global Message Integrity & E2E Latency Tracker                            */
/* ========================================================================= */

typedef struct {
    bool used;
    char client_msg_id[33];
    bool is_group;
    uint32_t tag;
    uint64_t seq;
    size_t text_len;
    int64_t sent_ns;
    int64_t server_message_id;
    int64_t sender_user_id;
    int64_t expected_recip_user_id; /* Direct only */
    int64_t expected_group_id;      /* Group only */
    bool send_acked_by_server;
    uint64_t delivered_bitmap;      /* Bits indexed by LoadClient index */
    size_t unique_deliveries;
    size_t duplicate_deliveries;
} TrackedMsg;

typedef struct {
    TrackedMsg *buckets;
    size_t bucket_count;
} MsgTracker;

static uint64_t hash_client_msg_id(const char *s)
{
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void msg_tracker_init(MsgTracker *mt)
{
    mt->bucket_count = TRACKER_BUCKETS;
    mt->buckets = calloc(mt->bucket_count, sizeof(TrackedMsg));
    CHECK_OR_FAIL(mt->buckets != NULL, "calloc MsgTracker");
}

static void msg_tracker_reset(MsgTracker *mt)
{
    memset(mt->buckets, 0, mt->bucket_count * sizeof(TrackedMsg));
}

static void msg_tracker_destroy(MsgTracker *mt)
{
    free(mt->buckets);
    mt->buckets = NULL;
    mt->bucket_count = 0;
}

static TrackedMsg *msg_tracker_insert(MsgTracker *mt, const char *client_msg_id)
{
    uint64_t idx = hash_client_msg_id(client_msg_id) % mt->bucket_count;
    for (size_t step = 0; step < mt->bucket_count; ++step) {
        size_t pos = (size_t)((idx + step) % mt->bucket_count);
        TrackedMsg *m = &mt->buckets[pos];
        if (!m->used) {
            memset(m, 0, sizeof(*m));
            m->used = true;
            snprintf(m->client_msg_id, sizeof(m->client_msg_id), "%s", client_msg_id);
            return m;
        }
        if (strcmp(m->client_msg_id, client_msg_id) == 0) {
            return m;
        }
    }
    CHECK_OR_FAIL(false, "MsgTracker table full");
    return NULL;
}

static TrackedMsg *msg_tracker_find(MsgTracker *mt, const char *client_msg_id)
{
    uint64_t idx = hash_client_msg_id(client_msg_id) % mt->bucket_count;
    for (size_t step = 0; step < mt->bucket_count; ++step) {
        size_t pos = (size_t)((idx + step) % mt->bucket_count);
        TrackedMsg *m = &mt->buckets[pos];
        if (!m->used) {
            return NULL;
        }
        if (strcmp(m->client_msg_id, client_msg_id) == 0) {
            return m;
        }
    }
    return NULL;
}

static void format_client_msg_id(uint32_t tag, uint64_t seq, char out[33])
{
    snprintf(out, 33, "a1b2c3d4%08x%016" PRIx64, tag, seq);
}

static void build_payload_text(uint32_t tag, uint64_t seq, size_t target_len,
                               char *out, size_t out_cap)
{
    CHECK_OR_FAIL(target_len + 1 <= out_cap, "target_len exceeds out_cap");
    int header_len = snprintf(out, out_cap, "LOAD_%04x_%" PRIu64 "_", tag, seq);
    CHECK_OR_FAIL(header_len > 0 && (size_t)header_len < target_len,
                  "payload header exceeds target_len");
    static const char alpha[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (size_t i = (size_t)header_len; i < target_len; ++i) {
        out[i] = alpha[(seq + i) % (sizeof(alpha) - 1)];
    }
    out[target_len] = '\0';
}

/* ========================================================================= */
/* Asynchronous Non-Blocking LoadClient & Poll Engine                        */
/* ========================================================================= */

typedef enum {
    REQ_NONE = 0,
    REQ_PING,
    REQ_AUTH_REGISTER,
    REQ_AUTH_LOGIN,
    REQ_FRIEND_SEND,
    REQ_FRIEND_ACCEPT,
    REQ_GROUP_CREATE,
    REQ_GROUP_INVITE_SEND,
    REQ_GROUP_INVITE_ACCEPT,
    REQ_DIRECT_SEND,
    REQ_GROUP_SEND,
    REQ_DELIVERY_ACK,
    REQ_CONN_CLOSE
} ReqKind;

typedef struct {
    bool active;
    uint64_t req_id;
    ReqKind kind;
    int64_t sent_ns;
    char client_msg_id[33];
} PendingReq;

typedef struct {
    char scope[16];
    int64_t message_id;
} PendingAckItem;

typedef struct LoadClient {
    int fd;
    size_t client_idx;
    bool connected;
    bool ready_received;
    bool authenticated;
    bool closed_by_peer;
    bool io_error;
    bool pause_recv;
    bool auto_ack;
    bool ack_blocked_check_enabled;

    ByteBuffer in;
    ByteBuffer out;
    size_t out_offset;

    uint64_t next_req_id;
    int64_t user_id;
    char username[64];

    PendingReq pending_reqs[MAX_PENDING_REQS_PER_CLIENT];
    size_t active_req_count;

    PendingAckItem pending_acks[MAX_PENDING_ACKS_PER_CLIENT];
    size_t pending_ack_count;
    size_t outstanding_ack_reqs;

    /* Kết quả response cuối cho các RPC setup */
    bool last_resp_ok;
    int64_t last_created_id;
    int32_t last_member_count;
    size_t error_responses;
    size_t ack_error_responses;
    size_t pings_ok;
    size_t sends_ok;
    size_t direct_events_received;
    size_t group_events_received;
    size_t total_backlog_events;
    bool first_group_seen;
    size_t events_before_first_group;
} LoadClient;

typedef struct {
    MsgTracker *tracker;
    LatencyVec *ping_rtt;
    LatencyVec *auth_rtt;
    LatencyVec *write_rtt;
    LatencyVec *e2e_lat;
} PumpTelemetry;

static void load_client_init(LoadClient *c, size_t client_idx)
{
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->client_idx = client_idx;
    c->next_req_id = 1;
    CHECK_OR_FAIL(buffer_init(&c->in, CHAT_INPUT_BUFFER_CAPACITY) == BUFFER_OK,
                  "init client in buf");
    CHECK_OR_FAIL(buffer_init(&c->out, CLIENT_OUTBUF_CAPACITY) == BUFFER_OK,
                  "init client out buf");
}

static void load_client_close_socket(LoadClient *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    c->connected = false;
}

static void load_client_destroy(LoadClient *c)
{
    load_client_close_socket(c);
    buffer_destroy(&c->in);
    buffer_destroy(&c->out);
}

static void load_client_connect(LoadClient *c, const char *host, uint16_t port,
                                int rcvbuf_bytes)
{
    CHECK_OR_FAIL(c->fd == -1, "client already has fd");
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK_OR_FAIL(fd >= 0, "socket() failed");

    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    if (rcvbuf_bytes > 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf_bytes, sizeof(rcvbuf_bytes));
    }

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    CHECK_OR_FAIL(inet_pton(AF_INET, host, &addr.sin_addr) == 1, "inet_pton failed");
    CHECK_OR_FAIL(connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0,
                  "connect() failed");

    int flags = fcntl(fd, F_GETFL, 0);
    CHECK_OR_FAIL(flags != -1 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0,
                  "fcntl O_NONBLOCK failed");

    c->fd = fd;
    c->connected = true;
    c->ready_received = false;
    c->authenticated = false;
    c->closed_by_peer = false;
    c->io_error = false;
    c->next_req_id = 1;
    c->active_req_count = 0;
    c->pending_ack_count = 0;
    c->outstanding_ack_reqs = 0;
    c->out_offset = 0;
    c->pings_ok = 0;
    buffer_consume(&c->in, c->in.length);
    buffer_consume(&c->out, c->out.length);
    memset(c->pending_reqs, 0, sizeof(c->pending_reqs));
}

static void try_flush_client(LoadClient *c)
{
    if (c->fd < 0 || c->closed_by_peer) {
        return;
    }
    while (c->out_offset < c->out.length) {
        size_t rem = c->out.length - c->out_offset;
        ssize_t n = send(c->fd, c->out.data + c->out_offset, rem, MSG_NOSIGNAL);
        if (n > 0) {
            c->out_offset += (size_t)n;
            continue;
        }
        if (n == -1 && errno == EINTR) {
            continue;
        }
        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        c->closed_by_peer = true;
        c->io_error = true;
        return;
    }
    if (c->out_offset == c->out.length && c->out.length > 0) {
        buffer_consume(&c->out, c->out.length);
        c->out_offset = 0;
    }
}

static uint64_t enqueue_request(LoadClient *c, ReqKind kind, const char *type,
                                cJSON *data_obj, const char *client_msg_id)
{
    uint64_t req_id = c->next_req_id++;
    char req_id_str[32];
    snprintf(req_id_str, sizeof(req_id_str), "%" PRIu64, req_id);

    cJSON *root = cJSON_CreateObject();
    CHECK_OR_FAIL(root != NULL, "cJSON root alloc");
    CHECK_OR_FAIL(cJSON_AddNumberToObject(root, "v", 1) != NULL &&
                  cJSON_AddStringToObject(root, "kind", "request") != NULL &&
                  cJSON_AddStringToObject(root, "type", type) != NULL &&
                  cJSON_AddStringToObject(root, "request_id", req_id_str) != NULL &&
                  cJSON_AddItemToObject(root, "data", data_obj) != 0,
                  "populate request JSON");

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    CHECK_OR_FAIL(json != NULL, "cJSON_PrintUnformatted failed");

    if (c->out_offset > 0) {
        CHECK_OR_FAIL(buffer_consume(&c->out, c->out_offset) == BUFFER_OK,
                      "compact client outbuf");
        c->out_offset = 0;
    }
    CHECK_OR_FAIL(frame_encode(&c->out, json, strlen(json)) == FRAME_OK,
                  "frame_encode client request");
    cJSON_free(json);

    if (kind == REQ_DELIVERY_ACK) {
        c->outstanding_ack_reqs++;
    } else {
        PendingReq *slot = NULL;
        for (size_t i = 0; i < MAX_PENDING_REQS_PER_CLIENT; ++i) {
            if (!c->pending_reqs[i].active) {
                slot = &c->pending_reqs[i];
                break;
            }
        }
        CHECK_OR_FAIL(slot != NULL, "client pending_reqs table exhausted");
        slot->active = true;
        slot->req_id = req_id;
        slot->kind = kind;
        slot->sent_ns = monotonic_ns();
        if (client_msg_id != NULL) {
            snprintf(slot->client_msg_id, sizeof(slot->client_msg_id), "%s", client_msg_id);
        } else {
            slot->client_msg_id[0] = '\0';
        }
        c->active_req_count++;
    }

    try_flush_client(c);
    return req_id;
}

static void queue_ack_item(LoadClient *c, const char *scope, int64_t message_id)
{
    for (size_t i = 0; i < c->pending_ack_count; ++i) {
        if (c->pending_acks[i].message_id == message_id &&
            strcmp(c->pending_acks[i].scope, scope) == 0) {
            return;
        }
    }
    CHECK_OR_FAIL(c->pending_ack_count < MAX_PENDING_ACKS_PER_CLIENT,
                  "client pending_acks overflow");
    snprintf(c->pending_acks[c->pending_ack_count].scope,
             sizeof(c->pending_acks[c->pending_ack_count].scope), "%s", scope);
    c->pending_acks[c->pending_ack_count].message_id = message_id;
    c->pending_ack_count++;
}

static void flush_client_acks(LoadClient *c)
{
    if (!c->auto_ack || !c->authenticated || c->pending_ack_count == 0) {
        return;
    }
    while (c->pending_ack_count > 0) {
        size_t batch = c->pending_ack_count < CHAT_DELIVERY_ACK_MAX_ITEMS ?
                       c->pending_ack_count : CHAT_DELIVERY_ACK_MAX_ITEMS;

        cJSON *data = cJSON_CreateObject();
        cJSON *arr = cJSON_CreateArray();
        CHECK_OR_FAIL(data != NULL && arr != NULL, "alloc delivery.ack json");

        for (size_t i = 0; i < batch; ++i) {
            cJSON *item = cJSON_CreateObject();
            char id_str[32];
            snprintf(id_str, sizeof(id_str), "%lld", (long long)c->pending_acks[i].message_id);
            CHECK_OR_FAIL(item != NULL &&
                          cJSON_AddStringToObject(item, "scope", c->pending_acks[i].scope) != NULL &&
                          cJSON_AddStringToObject(item, "message_id", id_str) != NULL,
                          "populate ack item");
            cJSON_AddItemToArray(arr, item);
        }
        CHECK_OR_FAIL(cJSON_AddItemToObject(data, "messages", arr) != 0, "add messages array");
        enqueue_request(c, REQ_DELIVERY_ACK, "delivery.ack", data, NULL);

        size_t remaining = c->pending_ack_count - batch;
        if (remaining > 0) {
            memmove(&c->pending_acks[0], &c->pending_acks[batch],
                    remaining * sizeof(c->pending_acks[0]));
        }
        c->pending_ack_count = remaining;
    }
}

static int64_t parse_id_json(const cJSON *item)
{
    if (item == NULL) {
        return 0;
    }
    if (cJSON_IsString(item) && item->valuestring != NULL) {
        return strtoll(item->valuestring, NULL, 10);
    }
    if (cJSON_IsNumber(item)) {
        return (int64_t)item->valuedouble;
    }
    return 0;
}

static void handle_message_event(LoadClient *c, const cJSON *data, bool is_group,
                                 PumpTelemetry *tel, int64_t now_ns)
{
    int64_t mid = parse_id_json(cJSON_GetObjectItemCaseSensitive(data, "message_id"));
    const cJSON *cid_item = cJSON_GetObjectItemCaseSensitive(data, "client_msg_id");
    const cJSON *text_item = cJSON_GetObjectItemCaseSensitive(data, "text");
    const cJSON *sender_obj = cJSON_GetObjectItemCaseSensitive(data, "sender");
    int64_t sender_id = parse_id_json(sender_obj ? cJSON_GetObjectItemCaseSensitive(sender_obj, "user_id") : NULL);

    CHECK_OR_FAIL(mid > 0 && cJSON_IsString(cid_item) && cid_item->valuestring != NULL &&
                  cJSON_IsString(text_item) && text_item->valuestring != NULL,
                  "valid message push event fields");

    c->total_backlog_events++;
    if (is_group) {
        c->group_events_received++;
        if (!c->first_group_seen) {
            c->first_group_seen = true;
            c->events_before_first_group = c->total_backlog_events - 1;
        }
    } else {
        c->direct_events_received++;
    }

    if (tel != NULL && tel->tracker != NULL) {
        TrackedMsg *tm = msg_tracker_find(tel->tracker, cid_item->valuestring);
        CHECK_OR_FAIL(tm != NULL, "received tracked client_msg_id must exist in tracker");
        CHECK_OR_FAIL(tm->is_group == is_group, "scope mismatch in received push");
        if (tm->sender_user_id > 0) {
            CHECK_OR_FAIL(sender_id == tm->sender_user_id, "sender_id mismatch in push");
        }
        if (is_group) {
            int64_t gid = parse_id_json(cJSON_GetObjectItemCaseSensitive(data, "group_id"));
            CHECK_OR_FAIL(tm->expected_group_id == 0 || gid == tm->expected_group_id,
                          "group_id mismatch in group.message push");
            CHECK_OR_FAIL(sender_id != c->user_id, "sender must not receive own group fanout");
        } else {
            CHECK_OR_FAIL(tm->expected_recip_user_id == c->user_id,
                          "direct.message delivered to wrong recipient");
        }
        if (tm->server_message_id > 0) {
            CHECK_OR_FAIL(tm->server_message_id == mid, "message_id mismatch vs send response");
        } else {
            tm->server_message_id = mid;
        }

        if (tm->text_len > 0) {
            char expected[CHAT_MESSAGE_BODY_MAX_BYTES + 1];
            build_payload_text(tm->tag, tm->seq, tm->text_len, expected, sizeof(expected));
            CHECK_OR_FAIL(strcmp(text_item->valuestring, expected) == 0,
                          "payload corruption detected in delivered message");
        }

        CHECK_OR_FAIL(c->client_idx < 64, "client_idx out of bitmap bounds");
        uint64_t bit = (uint64_t)1 << c->client_idx;
        if (tm->delivered_bitmap & bit) {
            tm->duplicate_deliveries++;
        } else {
            tm->delivered_bitmap |= bit;
            tm->unique_deliveries++;
        }

        if (tel->e2e_lat != NULL && tm->sent_ns > 0) {
            double e2e_ms = (double)(now_ns - tm->sent_ns) / 1000000.0;
            latency_vec_push(tel->e2e_lat, e2e_ms);
        }
    }

    if (c->auto_ack) {
        queue_ack_item(c, is_group ? "group" : "direct", mid);
    }
}

static void process_incoming_frames(LoadClient *c, PumpTelemetry *tel)
{
    FrameView view = {0};
    while (frame_peek(&c->in, &view) == FRAME_OK) {
        int64_t now_ns = monotonic_ns();
        char ping_nonce[CHAT_HEARTBEAT_NONCE_HEX_LEN + 1];
        if (protocol_parse_heartbeat_ping(view.body, view.length, ping_nonce) == PROTOCOL_OK) {
            ByteBuffer pong = {0};
            CHECK_OR_FAIL(buffer_init(&pong, 256) == BUFFER_OK &&
                          protocol_encode_heartbeat_pong(ping_nonce, &pong) == PROTOCOL_OK,
                          "encode heartbeat.pong");
            if (c->out_offset > 0) {
                CHECK_OR_FAIL(buffer_consume(&c->out, c->out_offset) == BUFFER_OK,
                              "compact client outbuf for pong");
                c->out_offset = 0;
            }
            CHECK_OR_FAIL(buffer_append(&c->out, pong.data, pong.length) == BUFFER_OK,
                          "append heartbeat.pong");
            buffer_destroy(&pong);
            try_flush_client(c);
            CHECK_OR_FAIL(frame_consume(&c->in) == FRAME_OK, "consume ping");
            continue;
        }

        cJSON *doc = cJSON_ParseWithLength((const char *)view.body, view.length);
        CHECK_OR_FAIL(doc != NULL, "invalid JSON frame from server");

        const cJSON *kind_item = cJSON_GetObjectItemCaseSensitive(doc, "kind");
        const cJSON *type_item = cJSON_GetObjectItemCaseSensitive(doc, "type");
        const char *kind_str = cJSON_IsString(kind_item) ? kind_item->valuestring : "";
        const char *type_str = cJSON_IsString(type_item) ? type_item->valuestring : "";
        const cJSON *data = cJSON_GetObjectItemCaseSensitive(doc, "data");

        if (strcmp(kind_str, "event") == 0) {
            if (strcmp(type_str, "connection.ready") == 0) {
                CHECK_OR_FAIL(protocol_validate_ready_event(view.body, view.length) == PROTOCOL_OK,
                              "connection.ready failed validation");
                c->ready_received = true;
            } else if (strcmp(type_str, "direct.message") == 0) {
                handle_message_event(c, data, false, tel, now_ns);
            } else if (strcmp(type_str, "group.message") == 0) {
                handle_message_event(c, data, true, tel, now_ns);
            }
        } else if (strcmp(kind_str, "response") == 0) {
            bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(doc, "ok"));
            const cJSON *req_id_item = cJSON_GetObjectItemCaseSensitive(doc, "request_id");
            uint64_t req_id = 0;
            if (cJSON_IsString(req_id_item) && req_id_item->valuestring != NULL) {
                req_id = strtoull(req_id_item->valuestring, NULL, 10);
            }

            if (strcmp(type_str, "delivery.ack") == 0) {
                CHECK_OR_FAIL(c->outstanding_ack_reqs > 0, "unexpected delivery.ack response");
                c->outstanding_ack_reqs--;
                if (!ok) {
                    c->ack_error_responses++;
                }
            } else {
                PendingReq *matched = NULL;
                for (size_t i = 0; i < MAX_PENDING_REQS_PER_CLIENT; ++i) {
                    if (c->pending_reqs[i].active && c->pending_reqs[i].req_id == req_id) {
                        matched = &c->pending_reqs[i];
                        break;
                    }
                }
                CHECK_OR_FAIL(matched != NULL, "received response for unknown request_id");

                double rtt_ms = (double)(now_ns - matched->sent_ns) / 1000000.0;
                c->last_resp_ok = ok;
                if (!ok) {
                    c->error_responses++;
                } else {
                    if (matched->kind == REQ_PING) {
                        c->pings_ok++;
                        if (tel != NULL && tel->ping_rtt != NULL) {
                            latency_vec_push(tel->ping_rtt, rtt_ms);
                        }
                    } else if (matched->kind == REQ_AUTH_REGISTER) {
                        const cJSON *user = data ? cJSON_GetObjectItemCaseSensitive(data, "user") : NULL;
                        c->user_id = parse_id_json(user ? cJSON_GetObjectItemCaseSensitive(user, "user_id") : NULL);
                    } else if (matched->kind == REQ_AUTH_LOGIN) {
                        const cJSON *user = data ? cJSON_GetObjectItemCaseSensitive(data, "user") : NULL;
                        c->user_id = parse_id_json(user ? cJSON_GetObjectItemCaseSensitive(user, "user_id") : NULL);
                        c->authenticated = true;
                        if (tel != NULL && tel->auth_rtt != NULL) {
                            latency_vec_push(tel->auth_rtt, rtt_ms);
                        }
                    } else if (matched->kind == REQ_FRIEND_SEND) {
                        const cJSON *req = data ? cJSON_GetObjectItemCaseSensitive(data, "request") : NULL;
                        c->last_created_id = parse_id_json(req ? cJSON_GetObjectItemCaseSensitive(req, "friend_request_id") : NULL);
                    } else if (matched->kind == REQ_GROUP_CREATE) {
                        const cJSON *grp = data ? cJSON_GetObjectItemCaseSensitive(data, "group") : NULL;
                        c->last_created_id = parse_id_json(grp ? cJSON_GetObjectItemCaseSensitive(grp, "group_id") : NULL);
                        const cJSON *mc = grp ? cJSON_GetObjectItemCaseSensitive(grp, "member_count") : NULL;
                        c->last_member_count = cJSON_IsNumber(mc) ? (int32_t)mc->valuedouble : 0;
                    } else if (matched->kind == REQ_GROUP_INVITE_SEND) {
                        const cJSON *inv = data ? cJSON_GetObjectItemCaseSensitive(data, "invitation") : NULL;
                        c->last_created_id = parse_id_json(inv ? cJSON_GetObjectItemCaseSensitive(inv, "invitation_id") : NULL);
                    } else if (matched->kind == REQ_GROUP_INVITE_ACCEPT) {
                        const cJSON *grp = data ? cJSON_GetObjectItemCaseSensitive(data, "group") : NULL;
                        const cJSON *mc = grp ? cJSON_GetObjectItemCaseSensitive(grp, "member_count") : NULL;
                        c->last_member_count = cJSON_IsNumber(mc) ? (int32_t)mc->valuedouble : 0;
                    } else if (matched->kind == REQ_DIRECT_SEND || matched->kind == REQ_GROUP_SEND) {
                        const cJSON *status_item = data ? cJSON_GetObjectItemCaseSensitive(data, "status") : NULL;
                        CHECK_OR_FAIL(cJSON_IsString(status_item) &&
                                      strcmp(status_item->valuestring, "stored") == 0,
                                      "send response status must be stored");
                        int64_t mid = parse_id_json(data ? cJSON_GetObjectItemCaseSensitive(data, "message_id") : NULL);
                        c->last_created_id = mid;
                        c->sends_ok++;
                        if (tel != NULL && tel->write_rtt != NULL) {
                            latency_vec_push(tel->write_rtt, rtt_ms);
                        }
                        if (tel != NULL && tel->tracker != NULL && matched->client_msg_id[0] != '\0') {
                            TrackedMsg *tm = msg_tracker_find(tel->tracker, matched->client_msg_id);
                            if (tm != NULL) {
                                tm->send_acked_by_server = true;
                                if (tm->server_message_id == 0) {
                                    tm->server_message_id = mid;
                                } else {
                                    CHECK_OR_FAIL(tm->server_message_id == mid,
                                                  "message_id mismatch between send resp and event");
                                }
                            }
                        }
                    }
                }

                matched->active = false;
                if (c->active_req_count > 0) {
                    c->active_req_count--;
                }
            }
        }

        cJSON_Delete(doc);
        CHECK_OR_FAIL(frame_consume(&c->in) == FRAME_OK, "frame_consume");
    }

    flush_client_acks(c);
}

static void pump_clients_once(LoadClient *clients, size_t count, int timeout_ms,
                              PumpTelemetry *tel)
{
    struct pollfd pfds[CHAT_MAX_CONNECTIONS];
    size_t map_idx[CHAT_MAX_CONNECTIONS];
    CHECK_OR_FAIL(count <= CHAT_MAX_CONNECTIONS, "pump count > CHAT_MAX_CONNECTIONS");

    size_t nfds = 0;
    for (size_t i = 0; i < count; ++i) {
        LoadClient *c = &clients[i];
        if (!c->connected || c->fd < 0 || c->closed_by_peer) {
            continue;
        }
        if (!c->pause_recv) {
            flush_client_acks(c);
        }
        short ev = 0;
        if (!c->pause_recv) {
            ev |= POLLIN;
        }
        if (c->out_offset < c->out.length) {
            ev |= POLLOUT;
        }
        if (ev != 0) {
            pfds[nfds].fd = c->fd;
            pfds[nfds].events = ev;
            pfds[nfds].revents = 0;
            map_idx[nfds] = i;
            nfds++;
        }
    }

    if (nfds == 0) {
        sleep_ms(timeout_ms > 0 ? timeout_ms : 1);
        return;
    }

    int rc = poll(pfds, (nfds_t)nfds, timeout_ms);
    if (rc < 0) {
        if (errno == EINTR) {
            return;
        }
        CHECK_OR_FAIL(false, "poll() failed in pump_clients_once");
    }
    if (rc == 0) {
        return;
    }

    for (size_t p = 0; p < nfds; ++p) {
        short rev = pfds[p].revents;
        if (rev == 0) {
            continue;
        }
        LoadClient *c = &clients[map_idx[p]];

        if (rev & POLLOUT) {
            try_flush_client(c);
        }

        if (!c->pause_recv && (rev & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                size_t avail = c->in.capacity - c->in.length;
                if (avail == 0) {
                    break;
                }
                unsigned char tmp[16384];
                size_t want = avail < sizeof(tmp) ? avail : sizeof(tmp);
                ssize_t n = recv(c->fd, tmp, want, 0);
                if (n > 0) {
                    CHECK_OR_FAIL(buffer_append(&c->in, tmp, (size_t)n) == BUFFER_OK,
                                  "append client inbuf");
                    process_incoming_frames(c, tel);
                    continue;
                }
                if (n == 0) {
                    c->closed_by_peer = true;
                    break;
                }
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                c->closed_by_peer = true;
                c->io_error = true;
                break;
            }
        }
    }
}

/* ========================================================================= */
/* High-level Setup Helpers (multi-client pump keeps all sockets drained)    */
/* ========================================================================= */

static void wait_all_ready(LoadClient *clients, size_t count, int timeout_ms)
{
    int64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        bool all = true;
        for (size_t i = 0; i < count; ++i) {
            CHECK_OR_FAIL(!clients[i].closed_by_peer && !clients[i].io_error,
                          "client unexpectedly closed during ready handshake");
            if (!clients[i].ready_received) {
                all = false;
            }
        }
        if (all) {
            return;
        }
        pump_clients_once(clients, count, 10, NULL);
    }
    CHECK_OR_FAIL(false, "Timed out waiting for connection.ready across clients");
}

static void wait_client_idle_on_pool(LoadClient *pool, size_t pool_count,
                                     size_t target_idx, int timeout_ms,
                                     PumpTelemetry *tel)
{
    int64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        LoadClient *c = &pool[target_idx];
        CHECK_OR_FAIL(!c->closed_by_peer && !c->io_error,
                      "target client closed unexpectedly");
        if (c->active_req_count == 0 && c->out_offset == c->out.length) {
            return;
        }
        pump_clients_once(pool, pool_count, 10, tel);
    }
    CHECK_OR_FAIL(false, "Timed out waiting for client RPC completion");
}

static void register_user(LoadClient *pool, size_t pool_count, size_t idx,
                          const char *username, const char *password)
{
    LoadClient *c = &pool[idx];
    snprintf(c->username, sizeof(c->username), "%s", username);
    cJSON *d = cJSON_CreateObject();
    CHECK_OR_FAIL(d != NULL &&
                  cJSON_AddStringToObject(d, "username", username) != NULL &&
                  cJSON_AddStringToObject(d, "password", password) != NULL,
                  "build auth.register");
    enqueue_request(c, REQ_AUTH_REGISTER, "auth.register", d, NULL);
    wait_client_idle_on_pool(pool, pool_count, idx, 10000, NULL);
    CHECK_OR_FAIL(c->last_resp_ok && c->user_id > 0, "auth.register must succeed");
}

static void login_user(LoadClient *pool, size_t pool_count, size_t idx,
                       const char *username, const char *password,
                       PumpTelemetry *tel)
{
    LoadClient *c = &pool[idx];
    snprintf(c->username, sizeof(c->username), "%s", username);
    cJSON *d = cJSON_CreateObject();
    CHECK_OR_FAIL(d != NULL &&
                  cJSON_AddStringToObject(d, "username", username) != NULL &&
                  cJSON_AddStringToObject(d, "password", password) != NULL,
                  "build auth.login");
    enqueue_request(c, REQ_AUTH_LOGIN, "auth.login", d, NULL);
    wait_client_idle_on_pool(pool, pool_count, idx, 10000, tel);
    CHECK_OR_FAIL(c->last_resp_ok && c->authenticated && c->user_id > 0,
                  "auth.login must succeed");
}

static void make_friends(LoadClient *pool, size_t pool_count, size_t a_idx, size_t b_idx)
{
    cJSON *d1 = cJSON_CreateObject();
    CHECK_OR_FAIL(d1 != NULL &&
                  cJSON_AddStringToObject(d1, "username", pool[b_idx].username) != NULL,
                  "build friend.request.send");
    enqueue_request(&pool[a_idx], REQ_FRIEND_SEND, "friend.request.send", d1, NULL);
    wait_client_idle_on_pool(pool, pool_count, a_idx, 5000, NULL);
    CHECK_OR_FAIL(pool[a_idx].last_resp_ok && pool[a_idx].last_created_id > 0,
                  "friend.request.send failed");

    char req_id_str[32];
    snprintf(req_id_str, sizeof(req_id_str), "%lld",
             (long long)pool[a_idx].last_created_id);
    cJSON *d2 = cJSON_CreateObject();
    CHECK_OR_FAIL(d2 != NULL &&
                  cJSON_AddStringToObject(d2, "friend_request_id", req_id_str) != NULL,
                  "build friend.request.accept");
    enqueue_request(&pool[b_idx], REQ_FRIEND_ACCEPT, "friend.request.accept", d2, NULL);
    wait_client_idle_on_pool(pool, pool_count, b_idx, 5000, NULL);
    CHECK_OR_FAIL(pool[b_idx].last_resp_ok, "friend.request.accept failed");
}

static void send_direct_async(LoadClient *sender, int64_t recip_uid,
                              MsgTracker *tracker, uint32_t tag, uint64_t seq,
                              size_t text_len)
{
    char cid[33];
    format_client_msg_id(tag, seq, cid);
    char text[CHAT_MESSAGE_BODY_MAX_BYTES + 1];
    build_payload_text(tag, seq, text_len, text, sizeof(text));

    TrackedMsg *tm = msg_tracker_insert(tracker, cid);
    tm->is_group = false;
    tm->tag = tag;
    tm->seq = seq;
    tm->text_len = text_len;
    tm->sender_user_id = sender->user_id;
    tm->expected_recip_user_id = recip_uid;
    tm->sent_ns = monotonic_ns();

    char recip_str[32];
    snprintf(recip_str, sizeof(recip_str), "%lld", (long long)recip_uid);

    cJSON *d = cJSON_CreateObject();
    CHECK_OR_FAIL(d != NULL &&
                  cJSON_AddStringToObject(d, "recipient_user_id", recip_str) != NULL &&
                  cJSON_AddStringToObject(d, "client_msg_id", cid) != NULL &&
                  cJSON_AddStringToObject(d, "text", text) != NULL,
                  "build direct.send json");
    enqueue_request(sender, REQ_DIRECT_SEND, "direct.send", d, cid);
}

static void send_group_async(LoadClient *sender, int64_t group_id,
                             MsgTracker *tracker, uint32_t tag, uint64_t seq,
                             size_t text_len)
{
    char cid[33];
    format_client_msg_id(tag, seq, cid);
    char text[CHAT_MESSAGE_BODY_MAX_BYTES + 1];
    build_payload_text(tag, seq, text_len, text, sizeof(text));

    TrackedMsg *tm = msg_tracker_insert(tracker, cid);
    tm->is_group = true;
    tm->tag = tag;
    tm->seq = seq;
    tm->text_len = text_len;
    tm->sender_user_id = sender->user_id;
    tm->expected_group_id = group_id;
    tm->sent_ns = monotonic_ns();

    char gid_str[32];
    snprintf(gid_str, sizeof(gid_str), "%lld", (long long)group_id);

    cJSON *d = cJSON_CreateObject();
    CHECK_OR_FAIL(d != NULL &&
                  cJSON_AddStringToObject(d, "group_id", gid_str) != NULL &&
                  cJSON_AddStringToObject(d, "client_msg_id", cid) != NULL &&
                  cJSON_AddStringToObject(d, "text", text) != NULL,
                  "build group.send json");
    enqueue_request(sender, REQ_GROUP_SEND, "group.send", d, cid);
}

static void verify_db_integrity_and_zero_pending(const char *db_path)
{
    Database db = {0};
    CHECK_OR_FAIL(db_open(db_path, &db) == DB_OK, "reopen load DB for integrity audit");
    CHECK_OR_FAIL(db_check_integrity(&db), "SQLite integrity_check / foreign_key_check failed");

    sqlite3_stmt *stmt = NULL;
    int64_t direct_pending = -1;
    CHECK_OR_FAIL(sqlite3_prepare_v2(
                      db.handle,
                      "SELECT COUNT(*) FROM direct_messages WHERE delivered_at IS NULL;",
                      -1, &stmt, NULL) == SQLITE_OK,
                  "prepare direct pending count");
    CHECK_OR_FAIL(sqlite3_step(stmt) == SQLITE_ROW, "step direct pending count");
    direct_pending = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    CHECK_OR_FAIL(direct_pending == 0, "direct_messages pending count must be 0");

    int64_t group_pending = -1;
    CHECK_OR_FAIL(sqlite3_prepare_v2(
                      db.handle,
                      "SELECT COUNT(*) FROM group_message_recipients WHERE delivered_at IS NULL;",
                      -1, &stmt, NULL) == SQLITE_OK,
                  "prepare group pending count");
    CHECK_OR_FAIL(sqlite3_step(stmt) == SQLITE_ROW, "step group pending count");
    group_pending = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    CHECK_OR_FAIL(group_pending == 0, "group_message_recipients pending count must be 0");

    db_close(&db);
}

/* ========================================================================= */
/* Scenario 1: Connection Limit (100), Burst Accept (>16/turn) & Recovery    */
/* ========================================================================= */

static void test_load_1_connection_cap_and_churn(void)
{
    puts("1. [Load 1 - T07] Connection Cap (100 active), Burst >16/turn, Overflow Reject & Churn Recovery...");

    ServerProcess srv;
    server_init_env(&srv);
    server_start(&srv);

    LoadClient *clients = calloc(CHAT_MAX_CONNECTIONS, sizeof(LoadClient));
    CHECK_OR_FAIL(clients != NULL, "alloc 100 clients");
    for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
        load_client_init(&clients[i], i);
    }

    int64_t t_connect_start = monotonic_ms();
    for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
        load_client_connect(&clients[i], "127.0.0.1", srv.port, 0);
    }
    wait_all_ready(clients, CHAT_MAX_CONNECTIONS, 8000);
    int64_t t_connect_ms = monotonic_ms() - t_connect_start;

    size_t fds_at_cap = get_pid_open_fd_count(srv.pid);
    long rss_at_cap = get_pid_rss_kb(srv.pid);

    /* Mở 16 kết nối vượt trần (#101..#116) và kiểm chứng server đóng toàn bộ overflow */
    int overflow_fds[16];
    for (size_t i = 0; i < 16; ++i) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        CHECK_OR_FAIL(fd >= 0, "overflow socket");
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(srv.port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        int cr = connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
        CHECK_OR_FAIL(cr == 0 || errno == EINPROGRESS, "overflow connect");
        overflow_fds[i] = fd;
    }

    bool overflow_closed[16] = {false};
    int64_t ov_deadline = monotonic_ms() + 4000;
    while (monotonic_ms() < ov_deadline) {
        pump_clients_once(clients, CHAT_MAX_CONNECTIONS, 5, NULL);
        size_t closed_cnt = 0;
        for (size_t i = 0; i < 16; ++i) {
            if (overflow_closed[i]) {
                closed_cnt++;
                continue;
            }
            unsigned char b[64];
            ssize_t r = recv(overflow_fds[i], b, sizeof(b), 0);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                overflow_closed[i] = true;
                closed_cnt++;
            } else if (r > 0) {
                CHECK_OR_FAIL(false, "overflow socket must be closed without connection.ready");
            }
        }
        if (closed_cnt == 16) {
            break;
        }
    }
    for (size_t i = 0; i < 16; ++i) {
        CHECK_OR_FAIL(overflow_closed[i], "server did not reject all overflow sockets");
        close(overflow_fds[i]);
    }

    /* Ping đồng thời trên toàn bộ 100 kết nối */
    LatencyVec ping_lat;
    latency_vec_init(&ping_lat, CHAT_MAX_CONNECTIONS * 2);
    PumpTelemetry tel = {.ping_rtt = &ping_lat};

    for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
        cJSON *d = cJSON_CreateObject();
        enqueue_request(&clients[i], REQ_PING, "system.ping", d, NULL);
    }
    int64_t ping_deadline = monotonic_ms() + 5000;
    while (monotonic_ms() < ping_deadline) {
        size_t done = 0;
        for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
            CHECK_OR_FAIL(!clients[i].closed_by_peer, "active client dropped at cap");
            if (clients[i].pings_ok == 1) {
                done++;
            }
        }
        if (done == CHAT_MAX_CONNECTIONS) {
            break;
        }
        pump_clients_once(clients, CHAT_MAX_CONNECTIONS, 5, &tel);
    }
    for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
        CHECK_OR_FAIL(clients[i].pings_ok == 1, "not all 100 clients received ping response");
    }

    /* Đóng 50 kết nối đầu và kết nối lại 50 kết nối mới (churn recovery) */
    for (size_t i = 0; i < 50; ++i) {
        load_client_close_socket(&clients[i]);
    }
    sleep_ms(60);
    for (size_t i = 0; i < 50; ++i) {
        load_client_connect(&clients[i], "127.0.0.1", srv.port, 0);
    }
    wait_all_ready(clients, CHAT_MAX_CONNECTIONS, 8000);

    for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
        cJSON *d = cJSON_CreateObject();
        enqueue_request(&clients[i], REQ_PING, "system.ping", d, NULL);
    }
    ping_deadline = monotonic_ms() + 5000;
    size_t expected_pings[CHAT_MAX_CONNECTIONS];
    for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
        expected_pings[i] = (i < 50) ? 1 : 2;
    }
    while (monotonic_ms() < ping_deadline) {
        size_t done = 0;
        for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
            CHECK_OR_FAIL(!clients[i].closed_by_peer, "client dropped after churn");
            if (clients[i].pings_ok == expected_pings[i]) {
                done++;
            }
        }
        if (done == CHAT_MAX_CONNECTIONS) {
            break;
        }
        pump_clients_once(clients, CHAT_MAX_CONNECTIONS, 5, &tel);
    }
    for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
        CHECK_OR_FAIL(clients[i].pings_ok == expected_pings[i],
                      "churn recovery ping count mismatch");
    }

    LatencySummary ls = latency_vec_summarize(&ping_lat);
    CHECK_OR_FAIL(ls.p95 < 500.0, "100-conn ping p95 >= 500ms");
    printf("   -> 100 conn burst handshake: %lld ms | Server FDs@100: %zu | RSS@100: %ld KiB\n",
           (long long)t_connect_ms, fds_at_cap, rss_at_cap);
    printf("   -> 16 overflow rejected | 200 concurrent pings RTT: p50=%.3f ms p95=%.3f ms max=%.3f ms\n",
           ls.p50, ls.p95, ls.max);

    latency_vec_destroy(&ping_lat);
    for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
        load_client_destroy(&clients[i]);
    }
    free(clients);
    server_cleanup(&srv);
    puts("   => Load 1: PASS");
}

/* ========================================================================= */
/* Scenarios 2, 3, 4 on Shared 50-Client Live Server 2                       */
/* ========================================================================= */

static void test_load_2_3_4_live_50_client_suite(bool heavy)
{
    const size_t N = 50;
    const size_t DM_TOTAL = heavy ? 2500u : 500u;
    const size_t GRP_TOTAL = heavy ? 60u : 20u;
    const size_t SLOW_BURST = heavy ? 80u : 50u;

    ServerProcess srv;
    server_init_env(&srv);
    server_start(&srv);
    size_t fd_idle_baseline = get_pid_open_fd_count(srv.pid);

    LoadClient *clients = calloc(N, sizeof(LoadClient));
    CHECK_OR_FAIL(clients != NULL, "alloc 50 clients");
    for (size_t i = 0; i < N; ++i) {
        load_client_init(&clients[i], i);
        /* Socket u01 dùng SO_RCVBUF nhỏ để ép Kernel TCP flow control trong Load 4 */
        int rcvbuf = (i == 1) ? 4096 : 0;
        load_client_connect(&clients[i], "127.0.0.1", srv.port, rcvbuf);
    }
    wait_all_ready(clients, N, 8000);

    puts("   [Setup Server 2] Đăng ký, đăng nhập 50 users và kết bạn 25 cặp qua TCP...");
    int64_t setup_start = monotonic_ms();
    for (size_t i = 0; i < N; ++i) {
        char uname[32];
        snprintf(uname, sizeof(uname), "load_u%02zu", i);
        register_user(clients, N, i, uname, "Password123!");
    }
    for (size_t i = 0; i < N; ++i) {
        char uname[32];
        snprintf(uname, sizeof(uname), "load_u%02zu", i);
        login_user(clients, N, i, uname, "Password123!", NULL);
        clients[i].auto_ack = true;
    }
    for (size_t i = 0; i < N; i += 2) {
        make_friends(clients, N, i, i + 1);
    }
    int64_t setup_ms = monotonic_ms() - setup_start;

    size_t fd_baseline = get_pid_open_fd_count(srv.pid);
    long rss_baseline = get_pid_rss_kb(srv.pid);
    printf("   [Setup Done] 50 users logged in (%lld ms) | Server Baseline FDs: %zu | RSS: %ld KiB\n",
           (long long)setup_ms, fd_baseline, rss_baseline);

    MsgTracker tracker;
    msg_tracker_init(&tracker);

    /* --------------------------------------------------------------------- */
    /* Load 2: 50 Concurrent Clients Bidirectional Direct Messaging           */
    /* --------------------------------------------------------------------- */
    printf("2. [Load 2 - T59 Real TCP] 50 Clients đồng thời gửi/nhận/ACK %zu Direct Messages...\n",
           DM_TOTAL);
    LatencyVec write_rtt, e2e_lat;
    latency_vec_init(&write_rtt, DM_TOTAL);
    latency_vec_init(&e2e_lat, DM_TOTAL);
    PumpTelemetry tel2 = {.tracker = &tracker, .write_rtt = &write_rtt, .e2e_lat = &e2e_lat};

    size_t dm_sent = 0;
    size_t rr_sender = 0;
    int64_t load2_start = monotonic_ms();
    int64_t load2_deadline = load2_start + 30000;

    while (monotonic_ms() < load2_deadline) {
        /* Giữ tối đa 1 request in-flight mỗi kết nối gửi -> lên đến 50 luồng đồng thời */
        size_t dispatched_round = 0;
        for (size_t step = 0; step < N && dm_sent < DM_TOTAL; ++step) {
            size_t s_idx = (rr_sender + step) % N;
            if (clients[s_idx].active_req_count == 0 &&
                clients[s_idx].out.length == clients[s_idx].out_offset) {
                size_t r_idx = (s_idx % 2 == 0) ? (s_idx + 1) : (s_idx - 1);
                uint64_t seq = (uint64_t)dm_sent + 1;
                send_direct_async(&clients[s_idx], clients[r_idx].user_id,
                                  &tracker, 0x0002u, seq, 128 + (seq % 256));
                dm_sent++;
                dispatched_round++;
                if (dispatched_round >= 25) {
                    break;
                }
            }
        }
        rr_sender = (rr_sender + 7) % N;

        bool all_done = (dm_sent == DM_TOTAL);
        if (all_done) {
            for (size_t i = 0; i < N; ++i) {
                if (clients[i].active_req_count > 0 ||
                    clients[i].pending_ack_count > 0 ||
                    clients[i].outstanding_ack_reqs > 0) {
                    all_done = false;
                    break;
                }
            }
            if (all_done && e2e_lat.count < DM_TOTAL) {
                all_done = false;
            }
        }
        if (all_done) {
            break;
        }
        pump_clients_once(clients, N, 5, &tel2);
    }

    int64_t load2_elapsed = monotonic_ms() - load2_start;
    CHECK_OR_FAIL(dm_sent == DM_TOTAL, "Load 2 did not finish dispatching all DMs");

    size_t l2_delivered = 0;
    size_t l2_dups = 0;
    for (size_t i = 0; i < DM_TOTAL; ++i) {
        char cid[33];
        format_client_msg_id(0x0002u, (uint64_t)i + 1, cid);
        TrackedMsg *tm = msg_tracker_find(&tracker, cid);
        CHECK_OR_FAIL(tm != NULL && tm->send_acked_by_server, "DM not stored by server");
        CHECK_OR_FAIL(tm->unique_deliveries == 1, "DM not delivered to intended recipient");
        l2_dups += tm->duplicate_deliveries;
        l2_delivered += tm->unique_deliveries;
    }
    for (size_t i = 0; i < N; ++i) {
        CHECK_OR_FAIL(clients[i].error_responses == 0 && clients[i].ack_error_responses == 0,
                      "error responses encountered during Load 2");
        CHECK_OR_FAIL(!clients[i].closed_by_peer && !clients[i].io_error,
                      "client disconnected during Load 2");
    }
    CHECK_OR_FAIL(l2_delivered == DM_TOTAL && l2_dups == 0, "Load 2 delivery integrity check");

    LatencySummary ws2 = latency_vec_summarize(&write_rtt);
    LatencySummary es2 = latency_vec_summarize(&e2e_lat);
    double tp2 = (double)DM_TOTAL / ((double)(load2_elapsed > 0 ? load2_elapsed : 1) / 1000.0);
    CHECK_OR_FAIL(ws2.p95 < 1000.0 && es2.p95 < 1000.0, "Load 2 p95 exceeded 1000ms SLA");

    printf("   -> DM Delivered: %zu/%zu (dups=%zu) trong %lld ms => %.1f msg/s\n",
           l2_delivered, DM_TOTAL, l2_dups, (long long)load2_elapsed, tp2);
    printf("   -> Write RTT: p50=%.3f ms p95=%.3f ms p99=%.3f ms max=%.3f ms\n",
           ws2.p50, ws2.p95, ws2.p99, ws2.max);
    printf("   -> E2E Push : p50=%.3f ms p95=%.3f ms p99=%.3f ms max=%.3f ms\n",
           es2.p50, es2.p95, es2.p99, es2.max);
    puts("   => Load 2: PASS");

    latency_vec_destroy(&write_rtt);
    latency_vec_destroy(&e2e_lat);

    /* --------------------------------------------------------------------- */
    /* Load 3: Max-Cap 50-Member Group Fanout Storm                          */
    /* --------------------------------------------------------------------- */
    printf("3. [Load 3 - Group Cap 50 Fanout] Nhóm 50 thành viên, %zu messages => %zu fanout pushes & ACKs...\n",
           GRP_TOTAL, GRP_TOTAL * (N - 1));

    cJSON *gc = cJSON_CreateObject();
    CHECK_OR_FAIL(gc != NULL &&
                  cJSON_AddStringToObject(gc, "name", "SysLoadGroup50") != NULL &&
                  cJSON_AddStringToObject(gc, "visibility", "public") != NULL,
                  "build group.create");
    enqueue_request(&clients[0], REQ_GROUP_CREATE, "group.create", gc, NULL);
    wait_client_idle_on_pool(clients, N, 0, 5000, NULL);
    CHECK_OR_FAIL(clients[0].last_resp_ok && clients[0].last_created_id > 0, "group.create failed");
    int64_t group_id = clients[0].last_created_id;
    char gid_str[32];
    snprintf(gid_str, sizeof(gid_str), "%lld", (long long)group_id);

    for (size_t i = 1; i < N; ++i) {
        cJSON *gi = cJSON_CreateObject();
        CHECK_OR_FAIL(gi != NULL &&
                      cJSON_AddStringToObject(gi, "group_id", gid_str) != NULL &&
                      cJSON_AddStringToObject(gi, "username", clients[i].username) != NULL,
                      "build group.invite.send");
        enqueue_request(&clients[0], REQ_GROUP_INVITE_SEND, "group.invite.send", gi, NULL);
        wait_client_idle_on_pool(clients, N, 0, 5000, NULL);
        CHECK_OR_FAIL(clients[0].last_resp_ok && clients[0].last_created_id > 0,
                      "group.invite.send failed");

        char inv_str[32];
        snprintf(inv_str, sizeof(inv_str), "%lld", (long long)clients[0].last_created_id);
        cJSON *ga = cJSON_CreateObject();
        CHECK_OR_FAIL(ga != NULL &&
                      cJSON_AddStringToObject(ga, "invitation_id", inv_str) != NULL,
                      "build group.invite.accept");
        enqueue_request(&clients[i], REQ_GROUP_INVITE_ACCEPT, "group.invite.accept", ga, NULL);
        wait_client_idle_on_pool(clients, N, i, 5000, NULL);
        CHECK_OR_FAIL(clients[i].last_resp_ok, "group.invite.accept failed");
        if (i == N - 1) {
            CHECK_OR_FAIL(clients[i].last_member_count == (int32_t)CHAT_GROUP_MAX_MEMBERS,
                          "group must reach CHAT_GROUP_MAX_MEMBERS (50)");
        }
    }

    msg_tracker_reset(&tracker);
    LatencyVec grp_write_rtt, grp_e2e_lat;
    latency_vec_init(&grp_write_rtt, GRP_TOTAL);
    latency_vec_init(&grp_e2e_lat, GRP_TOTAL * (N - 1));
    PumpTelemetry tel3 = {.tracker = &tracker, .write_rtt = &grp_write_rtt, .e2e_lat = &grp_e2e_lat};

    size_t grp_sent = 0;
    const size_t EXPECTED_FANOUT = GRP_TOTAL * (N - 1);
    int64_t load3_start = monotonic_ms();
    int64_t load3_deadline = load3_start + 30000;

    while (monotonic_ms() < load3_deadline) {
        /* 4 thành viên đầu luân phiên gửi group.send đồng thời */
        for (size_t s = 0; s < 8 && grp_sent < GRP_TOTAL; ++s) {
            if (clients[s].active_req_count == 0 &&
                clients[s].out.length == clients[s].out_offset) {
                uint64_t seq = (uint64_t)grp_sent + 1;
                send_group_async(&clients[s], group_id, &tracker, 0x0003u, seq, 160 + (seq % 128));
                grp_sent++;
                break;
            }
        }

        bool all_done = (grp_sent == GRP_TOTAL && grp_e2e_lat.count >= EXPECTED_FANOUT);
        if (all_done) {
            for (size_t i = 0; i < N; ++i) {
                if (clients[i].active_req_count > 0 ||
                    clients[i].pending_ack_count > 0 ||
                    clients[i].outstanding_ack_reqs > 0) {
                    all_done = false;
                    break;
                }
            }
        }
        if (all_done) {
            break;
        }
        pump_clients_once(clients, N, 5, &tel3);
    }

    int64_t load3_elapsed = monotonic_ms() - load3_start;
    CHECK_OR_FAIL(grp_sent == GRP_TOTAL, "Load 3 did not send all group messages");

    size_t total_grp_deliveries = 0;
    size_t total_grp_dups = 0;
    for (size_t i = 0; i < GRP_TOTAL; ++i) {
        char cid[33];
        format_client_msg_id(0x0003u, (uint64_t)i + 1, cid);
        TrackedMsg *tm = msg_tracker_find(&tracker, cid);
        CHECK_OR_FAIL(tm != NULL && tm->send_acked_by_server, "Group msg not stored");
        CHECK_OR_FAIL(tm->unique_deliveries == N - 1,
                      "Group fanout did not reach all 49 peer members");
        total_grp_deliveries += tm->unique_deliveries;
        total_grp_dups += tm->duplicate_deliveries;
    }
    CHECK_OR_FAIL(total_grp_deliveries == EXPECTED_FANOUT && total_grp_dups == 0,
                  "Load 3 fanout count / duplicate check failed");
    for (size_t i = 0; i < N; ++i) {
        CHECK_OR_FAIL(clients[i].error_responses == 0 && clients[i].ack_error_responses == 0,
                      "Load 3 errors encountered");
    }

    LatencySummary gws = latency_vec_summarize(&grp_write_rtt);
    LatencySummary ges = latency_vec_summarize(&grp_e2e_lat);
    double fanout_rate = (double)EXPECTED_FANOUT /
                         ((double)(load3_elapsed > 0 ? load3_elapsed : 1) / 1000.0);
    CHECK_OR_FAIL(ges.p95 < 1000.0, "Load 3 group fanout E2E p95 exceeded 1000ms");

    printf("   -> Fanout Deliveries: %zu/%zu (dups=%zu) trong %lld ms => %.1f events/s\n",
           total_grp_deliveries, EXPECTED_FANOUT, total_grp_dups,
           (long long)load3_elapsed, fanout_rate);
    printf("   -> Write RTT: p50=%.3f ms p95=%.3f ms max=%.3f ms | Fanout E2E: p50=%.3f ms p95=%.3f ms p99=%.3f ms max=%.3f ms\n",
           gws.p50, gws.p95, gws.max, ges.p50, ges.p95, ges.p99, ges.max);
    puts("   => Load 3: PASS");

    latency_vec_destroy(&grp_write_rtt);
    latency_vec_destroy(&grp_e2e_lat);

    /* --------------------------------------------------------------------- */
    /* Load 4: Slow Reader Backpressure & Fairness + Recovery + Leak Audit   */
    /* --------------------------------------------------------------------- */
    printf("4. [Load 4 - T08/T11 Backpressure] Slow reader u01 (%zu x 3.2 KiB burst >131 KiB & >32 inflight) + 20 healthy chatters...\n",
           SLOW_BURST);

    msg_tracker_reset(&tracker);
    for (size_t i = 0; i < N; ++i) {
        clients[i].direct_events_received = 0;
    }
    LatencyVec healthy_ping_lat, healthy_dm_lat, slow_e2e_lat;
    latency_vec_init(&healthy_ping_lat, 256);
    latency_vec_init(&healthy_dm_lat, 256);
    latency_vec_init(&slow_e2e_lat, SLOW_BURST);

    PumpTelemetry tel4_burst = {
        .tracker = &tracker,
        .ping_rtt = &healthy_ping_lat,
        .write_rtt = &healthy_dm_lat,
        .e2e_lat = NULL
    };

    /* Làm nghẽn recv() trên u01 */
    clients[1].pause_recv = true;

    size_t slow_sent = 0;
    size_t healthy_pings_sent = 0;
    size_t healthy_dms_sent = 0;
    const size_t HEALTHY_MIN_PINGS = 100;
    const size_t HEALTHY_MIN_DMS = 100;
    const size_t HEALTHY_MAX_DMS = 2000;
    uint64_t slow_seq_base = 1;
    uint64_t healthy_seq_base = 10000;

    int64_t burst_start = monotonic_ms();
    int64_t burst_min_end = burst_start + 400; /* Duy trì backpressure ít nhất 400ms (dưới timeout 15s) */
    int64_t burst_deadline = burst_start + 10000;

    while (monotonic_ms() < burst_deadline) {
        int64_t now = monotonic_ms();
        /* u00 liên tục bắn burst 3200B vào u01 đang pause recv() */
        if (slow_sent < SLOW_BURST && clients[0].active_req_count < 8) {
            send_direct_async(&clients[0], clients[1].user_id, &tracker, 0x0004u,
                              slow_seq_base + slow_sent, 3200);
            slow_sent++;
        }

        /* 20 healthy clients u02..u21 gửi xen kẽ system.ping & direct.send trong khi u01 đang kẹt */
        for (size_t i = 2; i < 22; ++i) {
            if (clients[i].active_req_count == 0 &&
                clients[i].out.length == clients[i].out_offset) {
                bool want_more = (healthy_pings_sent < HEALTHY_MIN_PINGS ||
                                  healthy_dms_sent < HEALTHY_MIN_DMS ||
                                  now < burst_min_end);
                if (want_more) {
                    if (healthy_dms_sent >= HEALTHY_MAX_DMS || (i + healthy_pings_sent) % 2 == 0) {
                        cJSON *d = cJSON_CreateObject();
                        enqueue_request(&clients[i], REQ_PING, "system.ping", d, NULL);
                        healthy_pings_sent++;
                    } else {
                        size_t peer = (i % 2 == 0) ? (i + 1) : (i - 1);
                        uint64_t seq = healthy_seq_base++;
                        send_direct_async(&clients[i], clients[peer].user_id,
                                          &tracker, 0x0044u, seq, 96);
                        healthy_dms_sent++;
                    }
                }
            }
        }

        bool done = (slow_sent == SLOW_BURST &&
                     healthy_pings_sent >= HEALTHY_MIN_PINGS &&
                     healthy_dms_sent >= HEALTHY_MIN_DMS &&
                     now >= burst_min_end);
        if (done) {
            for (size_t i = 0; i < N; ++i) {
                if (i == 1) {
                    continue;
                }
                if (clients[i].active_req_count > 0 ||
                    clients[i].pending_ack_count > 0 ||
                    clients[i].outstanding_ack_reqs > 0) {
                    done = false;
                    break;
                }
            }
        }
        if (done) {
            break;
        }
        pump_clients_once(clients, N, 5, &tel4_burst);
    }

    CHECK_OR_FAIL(slow_sent == SLOW_BURST, "Load 4 failed to dispatch slow burst");
    for (size_t i = 0; i < N; ++i) {
        CHECK_OR_FAIL(!clients[i].closed_by_peer && !clients[i].io_error,
                      "client dropped during backpressure phase");
    }

    LatencySummary hp = latency_vec_summarize(&healthy_ping_lat);
    LatencySummary hd = latency_vec_summarize(&healthy_dm_lat);
    CHECK_OR_FAIL(hp.p95 < 500.0 && hd.p95 < 500.0,
                  "healthy clients impacted >= 500ms during slow reader backpressure");

    /* Phục hồi u01: mở recv() + auto_ack và kiểm chứng phục hồi đủ SLOW_BURST tin 3.2 KiB */
    clients[1].pause_recv = false;
    PumpTelemetry tel4_drain = {.tracker = &tracker, .e2e_lat = &slow_e2e_lat};
    int64_t drain_deadline = monotonic_ms() + 15000;

    while (monotonic_ms() < drain_deadline) {
        size_t u01_unique = 0;
        for (size_t i = 0; i < SLOW_BURST; ++i) {
            char cid[33];
            format_client_msg_id(0x0004u, slow_seq_base + i, cid);
            TrackedMsg *tm = msg_tracker_find(&tracker, cid);
            if (tm != NULL && tm->unique_deliveries == 1) {
                u01_unique++;
            }
        }
        size_t healthy_received = 0;
        for (size_t i = 2; i < 22; ++i) {
            healthy_received += clients[i].direct_events_received;
        }
        if (u01_unique == SLOW_BURST && healthy_received >= healthy_dms_sent) {
            bool any_pending = false;
            for (size_t i = 0; i < N; ++i) {
                if (clients[i].active_req_count > 0 ||
                    clients[i].pending_ack_count > 0 ||
                    clients[i].outstanding_ack_reqs > 0) {
                    any_pending = true;
                    break;
                }
            }
            if (!any_pending) {
                break;
            }
        }
        pump_clients_once(clients, N, 5, &tel4_drain);
    }

    size_t u01_recovered = 0;
    size_t u01_dups = 0;
    for (size_t i = 0; i < SLOW_BURST; ++i) {
        char cid[33];
        format_client_msg_id(0x0004u, slow_seq_base + i, cid);
        TrackedMsg *tm = msg_tracker_find(&tracker, cid);
        CHECK_OR_FAIL(tm != NULL && tm->send_acked_by_server, "slow burst msg missing in DB");
        CHECK_OR_FAIL(tm->unique_deliveries == 1, "slow reader lost burst message after resume");
        u01_recovered += tm->unique_deliveries;
        u01_dups += tm->duplicate_deliveries;
    }
    CHECK_OR_FAIL(u01_recovered == SLOW_BURST && u01_dups == 0,
                  "slow reader recovery count / duplicate mismatch");

    printf("   -> Healthy Pings (%zu) RTT: p50=%.3f ms p95=%.3f ms max=%.3f ms\n",
           healthy_ping_lat.count, hp.p50, hp.p95, hp.max);
    printf("   -> Healthy DMs   (%zu) RTT: p50=%.3f ms p95=%.3f ms max=%.3f ms\n",
           healthy_dm_lat.count, hd.p50, hd.p95, hd.max);
    printf("   -> Slow Reader u01 recovered: %zu/%zu frames (3200B, dups=%zu, all ACKed)\n",
           u01_recovered, SLOW_BURST, u01_dups);

    latency_vec_destroy(&healthy_ping_lat);
    latency_vec_destroy(&healthy_dm_lat);
    latency_vec_destroy(&slow_e2e_lat);
    msg_tracker_destroy(&tracker);

    /* Đóng toàn bộ 50 kết nối và kiểm tra rò rỉ FD + RSS + DB integrity trên Server 2 */
    for (size_t i = 0; i < N; ++i) {
        load_client_destroy(&clients[i]);
    }
    free(clients);

    size_t fd_after = fd_baseline;
    for (int w = 0; w < 20; ++w) {
        sleep_ms(25);
        fd_after = get_pid_open_fd_count(srv.pid);
        if (fd_after <= fd_idle_baseline) {
            break;
        }
    }
    long rss_after = get_pid_rss_kb(srv.pid);
    printf("   -> Resource Audit Server 2: Idle FDs=%zu | 50-Conn FDs=%zu -> Post-Close FDs=%zu (Delta vs Idle=%+zd) | RSS: %ld -> %ld KiB (Delta=%+ld KiB)\n",
           fd_idle_baseline, fd_baseline, fd_after,
           (ssize_t)fd_after - (ssize_t)fd_idle_baseline,
           rss_baseline, rss_after, rss_after - rss_baseline);
    CHECK_OR_FAIL(fd_after <= fd_idle_baseline, "Server FD leak detected after closing 50 clients");

    server_stop(&srv);
    verify_db_integrity_and_zero_pending(srv.db_path);
    puts("   -> SQLite integrity_check + foreign_key_check + zero pending: PASS");
    puts("   => Load 4: PASS");

    server_cleanup(&srv);
}

/* ========================================================================= */
/* Scenarios 5 & 6: Mixed Offline Backlog + Restart + Auth Burst Contention  */
/* ========================================================================= */

static void test_load_5_and_6_backlog_restart_and_auth_contention(bool heavy)
{
    const size_t BACKLOG_DM = heavy ? 250u : 150u;
    const size_t BACKLOG_GRP = heavy ? 150u : 100u;
    const size_t BACKLOG_TOTAL = BACKLOG_DM + BACKLOG_GRP;
    const size_t BURST_AUTH = heavy ? 16u : 8u;

    ServerProcess srv;
    server_init_env(&srv);
    server_start(&srv);

    /* Clients:
     * 0: sender1
     * 1: sender2
     * 2: offline_recip
     * 3..6: bg0..bg3 (2 cặp chat nền + ping kiểm chứng công bằng scheduler)
     * 7..(7 + BURST_AUTH - 1): auth burst users (đăng ký trước để đo thuần túy auth.login burst)
     */
    const size_t BASE_USERS = 7;
    const size_t TOTAL_CLIENTS = BASE_USERS + BURST_AUTH;
    LoadClient *clients = calloc(TOTAL_CLIENTS, sizeof(LoadClient));
    CHECK_OR_FAIL(clients != NULL, "alloc clients Load 5/6");

    for (size_t i = 0; i < TOTAL_CLIENTS; ++i) {
        load_client_init(&clients[i], i);
        load_client_connect(&clients[i], "127.0.0.1", srv.port, 0);
    }
    wait_all_ready(clients, TOTAL_CLIENTS, 8000);

    for (size_t i = 0; i < TOTAL_CLIENTS; ++i) {
        char uname[32];
        snprintf(uname, sizeof(uname), "recov_u%02zu", i);
        register_user(clients, TOTAL_CLIENTS, i, uname, "Password123!");
    }
    for (size_t i = 0; i < BASE_USERS; ++i) {
        char uname[32];
        snprintf(uname, sizeof(uname), "recov_u%02zu", i);
        login_user(clients, TOTAL_CLIENTS, i, uname, "Password123!", NULL);
        clients[i].auto_ack = true;
    }

    /* Đóng các socket auth burst tạm thời để giữ kết nối sạch trong Phase Backlog */
    for (size_t i = BASE_USERS; i < TOTAL_CLIENTS; ++i) {
        load_client_close_socket(&clients[i]);
    }

    make_friends(clients, BASE_USERS, 0, 2); /* sender1 <-> offline_recip */
    make_friends(clients, BASE_USERS, 1, 2); /* sender2 <-> offline_recip */
    make_friends(clients, BASE_USERS, 3, 4); /* bg0 <-> bg1 */
    make_friends(clients, BASE_USERS, 5, 6); /* bg2 <-> bg3 */

    /* Nhóm giữa sender1 & offline_recip */
    cJSON *gc = cJSON_CreateObject();
    CHECK_OR_FAIL(gc != NULL &&
                  cJSON_AddStringToObject(gc, "name", "BacklogGroup") != NULL &&
                  cJSON_AddStringToObject(gc, "visibility", "private") != NULL,
                  "build BacklogGroup");
    enqueue_request(&clients[0], REQ_GROUP_CREATE, "group.create", gc, NULL);
    wait_client_idle_on_pool(clients, BASE_USERS, 0, 5000, NULL);
    int64_t grp_id = clients[0].last_created_id;
    char gid_str[32];
    snprintf(gid_str, sizeof(gid_str), "%lld", (long long)grp_id);

    cJSON *gi = cJSON_CreateObject();
    CHECK_OR_FAIL(gi != NULL &&
                  cJSON_AddStringToObject(gi, "group_id", gid_str) != NULL &&
                  cJSON_AddStringToObject(gi, "username", clients[2].username) != NULL,
                  "invite offline_recip");
    enqueue_request(&clients[0], REQ_GROUP_INVITE_SEND, "group.invite.send", gi, NULL);
    wait_client_idle_on_pool(clients, BASE_USERS, 0, 5000, NULL);
    char inv_str[32];
    snprintf(inv_str, sizeof(inv_str), "%lld", (long long)clients[0].last_created_id);

    cJSON *ga = cJSON_CreateObject();
    CHECK_OR_FAIL(ga != NULL &&
                  cJSON_AddStringToObject(ga, "invitation_id", inv_str) != NULL,
                  "accept group invite");
    enqueue_request(&clients[2], REQ_GROUP_INVITE_ACCEPT, "group.invite.accept", ga, NULL);
    wait_client_idle_on_pool(clients, BASE_USERS, 2, 5000, NULL);

    /* Đưa offline_recip về trạng thái offline qua connection.close */
    cJSON *cc = cJSON_CreateObject();
    enqueue_request(&clients[2], REQ_CONN_CLOSE, "connection.close", cc, NULL);
    int64_t close_deadline = monotonic_ms() + 5000;
    while (monotonic_ms() < close_deadline) {
        CHECK_OR_FAIL(!clients[2].io_error, "I/O error during connection.close");
        if (clients[2].active_req_count == 0 && clients[2].closed_by_peer) {
            break;
        }
        pump_clients_once(clients, BASE_USERS, 5, NULL);
    }
    CHECK_OR_FAIL(clients[2].active_req_count == 0 && clients[2].last_resp_ok &&
                  clients[2].closed_by_peer,
                  "offline_recip connection.close handshake did not complete");
    load_client_close_socket(&clients[2]);
    sleep_ms(20);

    printf("5. [Load 5 - T38/T39 Offline Backlog + Restart] Tích lũy %zu pending (direct=%zu, group=%zu), restart server & drain...\n",
           BACKLOG_TOTAL, BACKLOG_DM, BACKLOG_GRP);

    MsgTracker tracker;
    msg_tracker_init(&tracker);
    PumpTelemetry tel_accum = {.tracker = &tracker};

    /* Nạp chính xác BACKLOG_DM direct (luân phiên sender1 & sender2) + BACKLOG_GRP group (từ sender1) */
    size_t dm_queued = 0;
    size_t grp_queued = 0;
    clients[0].sends_ok = 0;
    clients[1].sends_ok = 0;
    int64_t accum_deadline = monotonic_ms() + 20000;
    while (monotonic_ms() < accum_deadline) {
        if (dm_queued < BACKLOG_DM) {
            size_t s = (dm_queued % 2 == 0) ? 0 : 1;
            if (clients[s].active_req_count < 8) {
                send_direct_async(&clients[s], clients[2].user_id, &tracker,
                                  0x0051u, (uint64_t)dm_queued + 1, 160);
                dm_queued++;
            }
        }
        if (grp_queued < BACKLOG_GRP && clients[0].active_req_count < 8) {
            send_group_async(&clients[0], grp_id, &tracker,
                             0x0052u, (uint64_t)grp_queued + 1, 160);
            grp_queued++;
        }

        bool done = (dm_queued == BACKLOG_DM && grp_queued == BACKLOG_GRP &&
                     clients[0].active_req_count == 0 &&
                     clients[1].active_req_count == 0);
        if (done) {
            break;
        }
        pump_clients_once(clients, BASE_USERS, 5, &tel_accum);
    }
    CHECK_OR_FAIL(dm_queued == BACKLOG_DM && grp_queued == BACKLOG_GRP,
                  "failed to queue full offline backlog");
    CHECK_OR_FAIL(clients[0].error_responses == 0 && clients[1].error_responses == 0,
                  "errors during backlog accumulation");

    /* Ngắt toàn bộ client và khởi động lại Server 3 trên cùng WAL database (T38) */
    for (size_t i = 0; i < BASE_USERS; ++i) {
        load_client_close_socket(&clients[i]);
    }
    server_stop(&srv);
    server_start(&srv);

    /* Kết nối lại bg0..bg3 (trước) và offline_recip sau để drain song song */
    for (size_t i = 3; i < BASE_USERS; ++i) {
        load_client_connect(&clients[i], "127.0.0.1", srv.port, 0);
    }
    wait_all_ready(&clients[3], 4, 8000);
    for (size_t i = 3; i < BASE_USERS; ++i) {
        char uname[32];
        snprintf(uname, sizeof(uname), "recov_u%02zu", i);
        login_user(clients, BASE_USERS, i, uname, "Password123!", NULL);
        clients[i].auto_ack = true;
    }

    LatencyVec bg_ping_lat, bg_dm_lat;
    latency_vec_init(&bg_ping_lat, 256);
    latency_vec_init(&bg_dm_lat, 256);
    PumpTelemetry tel_drain = {
        .tracker = &tracker,
        .ping_rtt = &bg_ping_lat,
        .write_rtt = &bg_dm_lat
    };

    /* Reset metrics thời điểm bắt đầu drain */
    for (size_t i = 2; i < 7; ++i) {
        clients[i].direct_events_received = 0;
        clients[i].group_events_received = 0;
        clients[i].total_backlog_events = 0;
        clients[i].first_group_seen = false;
        clients[i].events_before_first_group = 0;
    }

    /* Kết nối & đăng nhập offline_recip */
    load_client_connect(&clients[2], "127.0.0.1", srv.port, 0);
    wait_all_ready(&clients[2], 1, 5000);

    int64_t drain_start = monotonic_ms();
    cJSON *login_d = cJSON_CreateObject();
    CHECK_OR_FAIL(login_d != NULL &&
                  cJSON_AddStringToObject(login_d, "username", "recov_u02") != NULL &&
                  cJSON_AddStringToObject(login_d, "password", "Password123!") != NULL,
                  "build offline_recip login");
    clients[2].auto_ack = true;
    enqueue_request(&clients[2], REQ_AUTH_LOGIN, "auth.login", login_d, NULL);

    uint64_t bg_seq = 1;
    const size_t BG_MIN_PINGS = 80;
    const size_t BG_MIN_DMS = 80;
    const size_t BG_MAX_DMS = heavy ? 400u : 200u;
    size_t bg_pings_sent = 0, bg_dms_sent = 0;

    int64_t drain_deadline = drain_start + 20000;
    while (monotonic_ms() < drain_deadline) {
        /* Giữ background chatters bận song song trong lúc recov_u02 drain backlog */
        bool backlog_done = (clients[2].authenticated &&
                             clients[2].direct_events_received >= BACKLOG_DM &&
                             clients[2].group_events_received >= BACKLOG_GRP &&
                             clients[2].pending_ack_count == 0 &&
                             clients[2].outstanding_ack_reqs == 0);

        for (size_t i = 3; i < 7; ++i) {
            if (clients[i].active_req_count == 0 &&
                clients[i].out.length == clients[i].out_offset) {
                bool want_more = (!backlog_done ||
                                  bg_pings_sent < BG_MIN_PINGS ||
                                  bg_dms_sent < BG_MIN_DMS);
                if (want_more) {
                    if (bg_dms_sent >= BG_MAX_DMS || (i + bg_pings_sent) % 2 == 0) {
                        cJSON *pd = cJSON_CreateObject();
                        enqueue_request(&clients[i], REQ_PING, "system.ping", pd, NULL);
                        bg_pings_sent++;
                    } else {
                        size_t peer = (i % 2 == 1) ? (i + 1) : (i - 1);
                        send_direct_async(&clients[i], clients[peer].user_id, &tracker,
                                          0x0053u, bg_seq++, 96);
                        bg_dms_sent++;
                    }
                }
            }
        }

        size_t bg_received = 0;
        for (size_t i = 3; i < 7; ++i) {
            bg_received += clients[i].direct_events_received;
        }
        if (backlog_done && bg_pings_sent >= BG_MIN_PINGS &&
            bg_dms_sent >= BG_MIN_DMS && bg_received >= bg_dms_sent) {
            bool bg_idle = true;
            for (size_t i = 3; i < 7; ++i) {
                if (clients[i].active_req_count > 0 ||
                    clients[i].pending_ack_count > 0 ||
                    clients[i].outstanding_ack_reqs > 0) {
                    bg_idle = false;
                    break;
                }
            }
            if (bg_idle) {
                break;
            }
        }
        pump_clients_once(clients, BASE_USERS, 5, &tel_drain);
    }

    int64_t drain_elapsed = monotonic_ms() - drain_start;

    size_t drained_dm = 0, drained_grp = 0, drained_dups = 0;
    for (size_t i = 0; i < BACKLOG_DM; ++i) {
        char cid[33];
        format_client_msg_id(0x0051u, (uint64_t)i + 1, cid);
        TrackedMsg *tm = msg_tracker_find(&tracker, cid);
        CHECK_OR_FAIL(tm != NULL && tm->unique_deliveries == 1,
                      "offline DM backlog item missing after restart");
        drained_dm++;
        drained_dups += tm->duplicate_deliveries;
    }
    for (size_t i = 0; i < BACKLOG_GRP; ++i) {
        char cid[33];
        format_client_msg_id(0x0052u, (uint64_t)i + 1, cid);
        TrackedMsg *tm = msg_tracker_find(&tracker, cid);
        CHECK_OR_FAIL(tm != NULL && tm->unique_deliveries == 1,
                      "offline Group backlog item missing after restart");
        drained_grp++;
        drained_dups += tm->duplicate_deliveries;
    }
    CHECK_OR_FAIL(drained_dups == 0, "unexpected duplicate during backlog drain");
    CHECK_OR_FAIL(clients[2].first_group_seen && clients[2].events_before_first_group <= 16,
                  "direct backlog starved group backlog (scope turn alternation violated)");

    LatencySummary bgps = latency_vec_summarize(&bg_ping_lat);
    LatencySummary bgds = latency_vec_summarize(&bg_dm_lat);
    CHECK_OR_FAIL(bgps.p95 < 500.0 && bgds.p95 < 500.0,
                  "background traffic p95 >= 500ms during backlog drain");

    printf("   -> Restart & Drain %zu/%zu (Direct=%zu, Group=%zu, dups=%zu, first group after %zu direct msgs) trong %lld ms\n",
           drained_dm + drained_grp, BACKLOG_TOTAL, drained_dm, drained_grp, drained_dups,
           clients[2].events_before_first_group, (long long)drain_elapsed);
    printf("   -> Concurrent Background Fairness: Pings (%zu) p95=%.3f ms | DMs (%zu) p95=%.3f ms\n",
           bg_ping_lat.count, bgps.p95, bg_dm_lat.count, bgds.p95);
    puts("   => Load 5: PASS");

    latency_vec_destroy(&bg_ping_lat);
    latency_vec_destroy(&bg_dm_lat);

    /* --------------------------------------------------------------------- */
    /* Load 6: Auth Argon2id Contention Impact & Recovery Benchmark          */
    /* --------------------------------------------------------------------- */
    printf("6. [Load 6 - Auth Contention] Đo tác động nghẽn Argon2id khi %zu client login đồng thời lên chat/ping...\n",
           BURST_AUTH);

    LatencyVec base_ping_lat, burst_ping_lat, recovery_ping_lat, auth_burst_lat;
    latency_vec_init(&base_ping_lat, 32);
    latency_vec_init(&burst_ping_lat, 128);
    latency_vec_init(&recovery_ping_lat, 32);
    latency_vec_init(&auth_burst_lat, BURST_AUTH);

    /* Phase 6A: Steady-state ping baseline */
    PumpTelemetry tel6_base = {.ping_rtt = &base_ping_lat};
    for (int p = 0; p < 20; ++p) {
        cJSON *pd = cJSON_CreateObject();
        enqueue_request(&clients[3], REQ_PING, "system.ping", pd, NULL);
        wait_client_idle_on_pool(clients, BASE_USERS, 3, 2000, &tel6_base);
    }

    /* Phase 6B: Kết nối sẵn BURST_AUTH sockets, sau đó phát burst auth.login đồng thời */
    for (size_t i = BASE_USERS; i < TOTAL_CLIENTS; ++i) {
        load_client_connect(&clients[i], "127.0.0.1", srv.port, 0);
    }
    wait_all_ready(&clients[BASE_USERS], BURST_AUTH, 5000);

    clients[3].pings_ok = 0;
    PumpTelemetry tel6_burst = {
        .tracker = &tracker,
        .ping_rtt = &burst_ping_lat,
        .auth_rtt = &auth_burst_lat
    };

    int64_t ab_start = monotonic_ms();
    for (size_t i = BASE_USERS; i < TOTAL_CLIENTS; ++i) {
        char uname[32];
        snprintf(uname, sizeof(uname), "recov_u%02zu", i);
        cJSON *ld = cJSON_CreateObject();
        CHECK_OR_FAIL(ld != NULL &&
                      cJSON_AddStringToObject(ld, "username", uname) != NULL &&
                      cJSON_AddStringToObject(ld, "password", "Password123!") != NULL,
                      "build burst login");
        enqueue_request(&clients[i], REQ_AUTH_LOGIN, "auth.login", ld, NULL);
    }
    int64_t ab_deadline = ab_start + 15000;
    bool burst_completed = false;
    while (monotonic_ms() < ab_deadline) {
        bool all_authed = true;
        for (size_t i = BASE_USERS; i < TOTAL_CLIENTS; ++i) {
            CHECK_OR_FAIL(!clients[i].closed_by_peer && !clients[i].io_error,
                          "auth burst client dropped");
            if (!clients[i].authenticated || clients[i].active_req_count > 0) {
                all_authed = false;
            }
        }
        if (all_authed && clients[3].active_req_count == 0) {
            burst_completed = true;
            break;
        }
        if (!all_authed &&
            clients[3].active_req_count == 0 &&
            clients[3].out.length == clients[3].out_offset) {
            cJSON *pd = cJSON_CreateObject();
            enqueue_request(&clients[3], REQ_PING, "system.ping", pd, NULL);
        }
        pump_clients_once(clients, TOTAL_CLIENTS, 5, &tel6_burst);
    }
    int64_t ab_elapsed = monotonic_ms() - ab_start;
    CHECK_OR_FAIL(burst_completed, "auth burst did not complete within deadline");

    for (size_t i = BASE_USERS; i < TOTAL_CLIENTS; ++i) {
        CHECK_OR_FAIL(clients[i].authenticated && clients[i].error_responses == 0,
                      "auth burst login failed");
    }

    /* Phase 6C: Recovery ping ngay sau khi hết burst auth */
    PumpTelemetry tel6_recov = {.ping_rtt = &recovery_ping_lat};
    for (int p = 0; p < 20; ++p) {
        cJSON *pd = cJSON_CreateObject();
        enqueue_request(&clients[3], REQ_PING, "system.ping", pd, NULL);
        wait_client_idle_on_pool(clients, TOTAL_CLIENTS, 3, 2000, &tel6_recov);
    }

    LatencySummary s_base = latency_vec_summarize(&base_ping_lat);
    LatencySummary s_burst = latency_vec_summarize(&burst_ping_lat);
    LatencySummary s_recov = latency_vec_summarize(&recovery_ping_lat);
    LatencySummary s_auth = latency_vec_summarize(&auth_burst_lat);
    CHECK_OR_FAIL(s_base.p95 < 20.0 && s_recov.p95 < 20.0,
                  "ping p95 did not remain < 20ms before/after auth burst");

    printf("   -> Ping Baseline (%zu)   : p50=%.3f ms p95=%.3f ms max=%.3f ms\n",
           base_ping_lat.count, s_base.p50, s_base.p95, s_base.max);
    printf("   -> Ping Auth-Burst (%zu) : p50=%.3f ms p95=%.3f ms max=%.3f ms (%zu logins trong %lld ms, auth p95=%.1f ms)\n",
           burst_ping_lat.count, s_burst.p50, s_burst.p95, s_burst.max,
           BURST_AUTH, (long long)ab_elapsed, s_auth.p95);
    printf("   -> Ping Recovery (%zu)   : p50=%.3f ms p95=%.3f ms max=%.3f ms\n",
           recovery_ping_lat.count, s_recov.p50, s_recov.p95, s_recov.max);
    puts("   => Load 6: PASS");

    latency_vec_destroy(&base_ping_lat);
    latency_vec_destroy(&burst_ping_lat);
    latency_vec_destroy(&recovery_ping_lat);
    latency_vec_destroy(&auth_burst_lat);
    msg_tracker_destroy(&tracker);

    for (size_t i = 0; i < TOTAL_CLIENTS; ++i) {
        load_client_destroy(&clients[i]);
    }
    free(clients);

    server_stop(&srv);
    verify_db_integrity_and_zero_pending(srv.db_path);
    server_cleanup(&srv);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    atexit(emergency_cleanup);

    bool heavy = false;
    const char *heavy_env = getenv("CHAT_LOAD_HEAVY");
    if (heavy_env != NULL && strcmp(heavy_env, "1") == 0) {
        heavy = true;
    }
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--heavy") == 0) {
            heavy = true;
        }
    }

    char resolved_bin[256];
    resolve_server_binary(resolved_bin, sizeof(resolved_bin));

    printf("=== SYSTEM LOAD & STRESS TEST SUITE (%s%s | server: %s) ===\n",
           heavy ? "HEAVY MODE" : "STANDARD MODE",
           SYSLOAD_IS_ASAN ? " + ASAN/UBSAN" : "",
           resolved_bin);

    int64_t suite_start = monotonic_ms();
    test_load_1_connection_cap_and_churn();
    test_load_2_3_4_live_50_client_suite(heavy);
    test_load_5_and_6_backlog_restart_and_auth_contention(heavy);
    int64_t suite_elapsed = monotonic_ms() - suite_start;

    printf("=== HOÀN TẤT: 6/6 KỊCH BẢN LOAD & STRESS TEST HỆ THỐNG PASS (%lld ms)! ===\n",
           (long long)suite_elapsed);
    return 0;
}
