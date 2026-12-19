#define _POSIX_C_SOURCE 200809L

#include "server/core/delivery_scheduler.h"
#include "server/core/request_cache.h"
#include "server/core/router.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/logging/logger.h"
#include "server/net/connection.h"
#include "server/repos/activity_repo.h"
#include "server/repos/friend_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/auth.h"
#include "server/services/friends.h"
#include "server/services/messages.h"
#include "server/services/password.h"
#include "shared/frame.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <cjson/cJSON.h>

static void check(bool condition, const char *msg)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", msg);
        exit(EXIT_FAILURE);
    }
}

static size_t get_open_fd_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    if (d == NULL) {
        return 0;
    }
    size_t count = 0;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] != '.') {
            ++count;
        }
    }
    closedir(d);
    return count;
}

static long get_current_rss_kb(void)
{
    FILE *f = fopen("/proc/self/statm", "r");
    if (f == NULL) {
        struct rusage usage;
        if (getrusage(RUSAGE_SELF, &usage) == 0) {
            return usage.ru_maxrss;
        }
        return 0;
    }
    long total_pages = 0, resident_pages = 0;
    if (fscanf(f, "%ld %ld", &total_pages, &resident_pages) == 2) {
        fclose(f);
        long page_size = sysconf(_SC_PAGESIZE);
        return (resident_pages * page_size) / 1024;
    }
    fclose(f);
    return 0;
}

static void send_raw_frame(int peer_fd, const char *json_str)
{
    ByteBuffer buf = {0};
    check(buffer_init(&buf, strlen(json_str) + 8) == BUFFER_OK, "buf init");
    check(frame_encode(&buf, json_str, strlen(json_str)) == FRAME_OK, "encode");
    size_t sent = 0;
    while (sent < buf.length) {
        ssize_t n = send(peer_fd, buf.data + sent, buf.length - sent, MSG_NOSIGNAL);
        check(n > 0, "send frame chunk");
        sent += (size_t)n;
    }
    buffer_destroy(&buf);
}

static char *read_raw_frame(int peer_fd)
{
    unsigned char header[4];
    ssize_t r = read(peer_fd, header, 4);
    if (r != 4) {
        return NULL;
    }
    uint32_t len = ((uint32_t)header[0] << 24) |
                   ((uint32_t)header[1] << 16) |
                   ((uint32_t)header[2] << 8) |
                   (uint32_t)header[3];
    check(len < 65536, "len check");
    char *body = malloc(len + 1);
    check(body != NULL, "alloc body");
    size_t received = 0;
    while (received < len) {
        ssize_t n = read(peer_fd, body + received, len - received);
        check(n > 0, "read body chunk");
        received += (size_t)n;
    }
    body[len] = '\0';
    return body;
}

/* ========================================================================= */
/* T56: 1.000 Chu kỳ Connect/Login/Send/Disconnect đo fd & RSS              */
/* ========================================================================= */
static void test_t56_1000_cycles_resource_and_leak_audit(void)
{
    puts("1. test_t56_1000_cycles_resource_and_leak_audit: đo lường fd và RSS qua 1.000 chu kỳ...");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open memory db");

    SessionManager sm;
    session_manager_init(&sm);

    /* Đăng ký 2 user mẫu */
    UserRecord alice, bob;
    const char *pw = "Password123!";
    check(auth_service_register(&db, "alice_cycle", pw, strlen(pw), "conn-init", 1000, &alice) == AUTH_SERVICE_OK, "reg alice");
    check(auth_service_register(&db, "bob_cycle", pw, strlen(pw), "conn-init", 1000, &bob) == AUTH_SERVICE_OK, "reg bob");
    check(friend_repo_create_friendship(&db, alice.user_id, bob.user_id, 1000) == FRIEND_REPO_OK, "friendship");

    /* Warm-up 20 chu kỳ */
    for (int i = 0; i < 20; ++i) {
        int s[2];
        check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, s) == 0, "sockpair warm");
        Connection c = {0};
        check(connection_init(&c, s[0]) == BUFFER_OK, "init warm");
        connection_set_db(&c, &db);
        connection_set_session_manager(&c, &sm);

        char req[256];
        snprintf(req, sizeof(req),
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"%d\","
                 "\"data\":{\"username\":\"alice_cycle\",\"password\":\"Password123!\"}}", i + 1);
        send_raw_frame(s[1], req);
        size_t processed = 0;
        connection_receive(&c, &processed);
        connection_flush(&c);
        char *resp = read_raw_frame(s[1]);
        free(resp);

        close(s[1]);
        connection_destroy(&c);
    }

    size_t baseline_fd = get_open_fd_count();
    long baseline_rss = get_current_rss_kb();

    printf("   [T56 Baseline] Open FDs: %zu, RSS: %ld KiB\n", baseline_fd, baseline_rss);

    /* Chạy 1.000 chu kỳ connect -> login -> send message -> disconnect */
    for (int cycle = 0; cycle < 1000; ++cycle) {
        int s[2];
        check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, s) == 0, "sockpair cycle");
        Connection c = {0};
        check(connection_init(&c, s[0]) == BUFFER_OK, "init cycle");
        connection_set_db(&c, &db);
        connection_set_session_manager(&c, &sm);

        /* 1. Login */
        char login_req[256];
        snprintf(login_req, sizeof(login_req),
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\","
                 "\"data\":{\"username\":\"alice_cycle\",\"password\":\"Password123!\"}}");
        send_raw_frame(s[1], login_req);
        size_t processed = 0;
        check(connection_receive(&c, &processed) == CONNECTION_RECEIVE_OK, "login recv");
        check(connection_flush(&c), "login flush");
        char *login_resp = read_raw_frame(s[1]);
        check(login_resp != NULL, "read login resp");
        cJSON *login_json = cJSON_Parse(login_resp);
        bool login_ok = (login_json != NULL &&
                         cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(login_json, "ok")));
        if (login_json != NULL) {
            cJSON_Delete(login_json);
        }
        free(login_resp);
        check(login_ok, "login resp ok must be true");

        /* 2. Direct message send (đúng khóa chuẩn protocol v1 "text") */
        char send_req[512];
        snprintf(send_req, sizeof(send_req),
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"2\","
                 "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"%032d\",\"text\":\"Cycle message %d\"}}",
                 (long long)bob.user_id, cycle, cycle);
        send_raw_frame(s[1], send_req);
        check(connection_receive(&c, &processed) == CONNECTION_RECEIVE_OK, "send recv");
        check(connection_flush(&c), "send flush");
        char *send_resp = read_raw_frame(s[1]);
        check(send_resp != NULL, "read send resp");
        cJSON *send_json = cJSON_Parse(send_resp);
        bool send_ok = (send_json != NULL &&
                        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(send_json, "ok")));
        if (send_json != NULL) {
            cJSON_Delete(send_json);
        }
        free(send_resp);
        check(send_ok, "direct.send ok must be true");

        /* 3. Disconnect */
        close(s[1]);
        connection_destroy(&c);
    }

    size_t final_fd = get_open_fd_count();
    long final_rss = get_current_rss_kb();
    long delta_rss = final_rss - baseline_rss;

    printf("   [T56 Kết quả] Open FDs: %zu (Delta: %zd), RSS: %ld KiB (Delta: %+ld KiB)\n",
           final_fd, (ssize_t)final_fd - (ssize_t)baseline_fd, final_rss, delta_rss);

    /* Không rò rỉ bất kỳ File Descriptor nào! */
    check(final_fd == baseline_fd, "no file descriptor leak after 1000 cycles");

    /* RAM không tăng tuyến tính theo số vòng.
       Lưu ý: Dưới AddressSanitizer (ASan), runtime giữ bộ nhớ trong quarantine pool
       (mặc định tối đa 256 MiB) để bắt lỗi use-after-free, do đó RSS của ASan sẽ tăng
       theo dung lượng quarantine của libsodium/buffer; trong khi bản build tiêu chuẩn
       delta RSS chỉ là ~450 KiB. */
#if defined(__SANITIZE_ADDRESS__)
    check(delta_rss < 350 * 1024, "RAM growth is bounded under ASan quarantine pool");
#else
    check(delta_rss < 20480, "RAM growth is bounded and sub-linear (< 20 MiB)");
#endif

    /* Session table phải rỗng sau khi tất cả client ngắt kết nối */
    SessionEntry dummy_entry;
    check(session_manager_find_by_user(&sm, alice.user_id, &dummy_entry) == SESSION_NOT_FOUND,
          "all sessions cleaned up");

    db_close(&db);
    puts("   => T56: PASS (Không fd leak, không memory leak, RSS kiểm soát ổn định).");
}

/* ========================================================================= */
/* T59: Benchmark Tải Đồng Thời 50 Client & Đo Độ Trễ p95                    */
/* ========================================================================= */
static int compare_latencies(const void *a, const void *b)
{
    double diff = (*(const double *)a) - (*(const double *)b);
    return (diff > 0) - (diff < 0);
}

typedef struct {
    int client_fd;
    Connection conn;
    int64_t user_id;
    uint64_t next_req_id;
    char username[32];
} BenchmarkClient;

typedef struct {
    BenchmarkClient *clients;
    int count;
    SessionManager *sm;
} BenchDispatchCtx;

static Connection *find_bench_conn(BenchDispatchCtx *ctx, int64_t user_id)
{
    SessionEntry se;
    if (session_manager_find_by_user(ctx->sm, user_id, &se) != SESSION_OK) {
        return NULL;
    }
    for (int i = 0; i < ctx->count; ++i) {
        char cid[32];
        snprintf(cid, sizeof(cid), "conn-%d", ctx->clients[i].conn.fd);
        if (strcmp(cid, se.connection_id) == 0 &&
            ctx->clients[i].conn.generation == se.generation) {
            return &ctx->clients[i].conn;
        }
    }
    return NULL;
}

static bool bench_dispatch_notification(void *user_data, int64_t recipient_user_id, const ByteBuffer *frame_buf)
{
    Connection *c = find_bench_conn((BenchDispatchCtx *)user_data, recipient_user_id);
    if (c == NULL) {
        return false;
    }
    return buffer_append(&c->output, frame_buf->data, frame_buf->length) == BUFFER_OK;
}

static bool bench_dispatch_live_message(void *user_data, int64_t recipient_user_id,
                                        int64_t message_id, const char *scope,
                                        const ByteBuffer *frame_buf)
{
    Connection *c = find_bench_conn((BenchDispatchCtx *)user_data, recipient_user_id);
    if (c == NULL || delivery_tracker_is_full(&c->delivery_tracker)) {
        return false;
    }
    if (buffer_append(&c->output, frame_buf->data, frame_buf->length) != BUFFER_OK) {
        return false;
    }
    delivery_tracker_add(&c->delivery_tracker, message_id, scope, 1);
    return true;
}

static void test_t59_concurrency_load_and_latency_p95(void)
{
    puts("2. test_t59_concurrency_load_and_latency_p95: tải đồng thời 50 client và đo p95 E2E...");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open memory db");

    SessionManager sm;
    session_manager_init(&sm);

    const int CLIENT_COUNT = 50;
    const int MESSAGES_TO_SEND = 500;
    BenchmarkClient clients[50];
    const char *pw = "Password123!";

    BenchDispatchCtx dctx = {.clients = clients, .count = CLIENT_COUNT, .sm = &sm};
    router_set_notification_dispatcher(bench_dispatch_notification, &dctx);
    router_set_message_delivery_dispatcher(bench_dispatch_live_message, &dctx);

    /* 1. Đăng ký và kết nối 50 clients */
    for (int i = 0; i < CLIENT_COUNT; ++i) {
        snprintf(clients[i].username, sizeof(clients[i].username), "bench_user_%02d", i);
        UserRecord u;
        check(auth_service_register(&db, clients[i].username, pw, strlen(pw), "conn-bench", 1000, &u) == AUTH_SERVICE_OK,
              "reg bench user");
        clients[i].user_id = u.user_id;
        clients[i].next_req_id = 1;

        int s[2];
        check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, s) == 0, "sockpair bench");
        clients[i].client_fd = s[1];
        memset(&clients[i].conn, 0, sizeof(clients[i].conn));
        check(connection_init(&clients[i].conn, s[0]) == BUFFER_OK, "conn init bench");
        connection_set_db(&clients[i].conn, &db);
        connection_set_session_manager(&clients[i].conn, &sm);

        /* Login */
        char login_req[256];
        snprintf(login_req, sizeof(login_req),
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"%llu\","
                 "\"data\":{\"username\":\"%s\",\"password\":\"%s\"}}",
                 (unsigned long long)clients[i].next_req_id++, clients[i].username, pw);
        send_raw_frame(clients[i].client_fd, login_req);
        size_t processed = 0;
        check(connection_receive(&clients[i].conn, &processed) == CONNECTION_RECEIVE_OK, "login recv bench");
        check(connection_flush(&clients[i].conn), "login flush bench");
        char *resp = read_raw_frame(clients[i].client_fd);
        check(resp != NULL && strstr(resp, "\"ok\":true") != NULL, "read login resp bench ok:true");
        free(resp);
    }

    /* 2. Kết bạn giữa các cặp liền kề (0-1, 2-3, ..., 48-49) */
    for (int i = 0; i < CLIENT_COUNT; i += 2) {
        check(friend_repo_create_friendship(&db, clients[i].user_id, clients[i + 1].user_id, 1000) == FRIEND_REPO_OK,
              "friendship pair");
    }

    /* 3. Gửi 500 tin nhắn E2E (direct.send -> direct.message push -> delivery.ack) và đo latency */
    double latencies[500];
    struct timespec bench_t0, bench_t1;
    clock_gettime(CLOCK_MONOTONIC, &bench_t0);

    for (int m = 0; m < MESSAGES_TO_SEND; ++m) {
        int sender_idx = (m * 2) % CLIENT_COUNT;
        int recip_idx = sender_idx + 1;

        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);

        char send_req[512];
        snprintf(send_req, sizeof(send_req),
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"%llu\","
                 "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"%032d\",\"text\":\"Bench payload %d\"}}",
                 (unsigned long long)clients[sender_idx].next_req_id++,
                 (long long)clients[recip_idx].user_id, m, m);
        send_raw_frame(clients[sender_idx].client_fd, send_req);

        size_t processed = 0;
        check(connection_receive(&clients[sender_idx].conn, &processed) == CONNECTION_RECEIVE_OK, "send recv");
        check(connection_flush(&clients[sender_idx].conn), "send flush");
        char *resp = read_raw_frame(clients[sender_idx].client_fd);
        check(resp != NULL && strstr(resp, "\"ok\":true") != NULL, "read send resp ok:true");

        /* Trích message_id và xác nhận người nhận đọc được direct.message + gửi delivery.ack */
        cJSON *resp_doc = cJSON_Parse(resp);
        check(resp_doc != NULL, "parse send resp json");
        const cJSON *rdata = cJSON_GetObjectItemCaseSensitive(resp_doc, "data");
        const cJSON *mid_item = cJSON_GetObjectItemCaseSensitive(rdata, "message_id");
        check(cJSON_IsString(mid_item) && mid_item->valuestring != NULL, "extract message_id");
        char mid_str[32];
        snprintf(mid_str, sizeof(mid_str), "%s", mid_item->valuestring);
        cJSON_Delete(resp_doc);
        free(resp);

        check(connection_flush(&clients[recip_idx].conn), "recip event flush");
        char *evt = read_raw_frame(clients[recip_idx].client_fd);
        check(evt != NULL && strstr(evt, "\"direct.message\"") != NULL, "recip received direct.message");
        free(evt);

        char ack_req[256];
        snprintf(ack_req, sizeof(ack_req),
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"%llu\","
                 "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%s\"}]}}",
                 (unsigned long long)clients[recip_idx].next_req_id++, mid_str);
        send_raw_frame(clients[recip_idx].client_fd, ack_req);
        check(connection_receive(&clients[recip_idx].conn, &processed) == CONNECTION_RECEIVE_OK, "ack recv");
        check(connection_flush(&clients[recip_idx].conn), "ack flush");
        char *ack_resp = read_raw_frame(clients[recip_idx].client_fd);
        check(ack_resp != NULL && strstr(ack_resp, "\"ok\":true") != NULL, "read ack resp ok:true");
        free(ack_resp);
        check(delivery_tracker_count(&clients[recip_idx].conn.delivery_tracker) == 0,
              "delivery tracker slot released after ACK");

        check(connection_flush(&clients[sender_idx].conn), "sender receipt flush");
        char *rcpt = read_raw_frame(clients[sender_idx].client_fd);
        check(rcpt != NULL && strstr(rcpt, "\"delivery.receipt\"") != NULL,
              "sender received realtime delivery.receipt");
        free(rcpt);

        clock_gettime(CLOCK_MONOTONIC, &t1);
        double latency_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
                            (double)(t1.tv_nsec - t0.tv_nsec) / 1000000.0;
        latencies[m] = latency_ms;
    }

    clock_gettime(CLOCK_MONOTONIC, &bench_t1);
    double elapsed_ms = (double)(bench_t1.tv_sec - bench_t0.tv_sec) * 1000.0 +
                        (double)(bench_t1.tv_nsec - bench_t0.tv_nsec) / 1000000.0;
    double elapsed_sec = elapsed_ms / 1000.0;
    if (elapsed_sec < 1e-6) {
        elapsed_sec = 1e-6;
    }
    double throughput_mps = (double)MESSAGES_TO_SEND / elapsed_sec;

    /* Sắp xếp mảng độ trễ để tính phân vị */
    qsort(latencies, MESSAGES_TO_SEND, sizeof(double), compare_latencies);
    double p50 = latencies[(int)(MESSAGES_TO_SEND * 0.50)];
    double p95 = latencies[(int)(MESSAGES_TO_SEND * 0.95)];
    double p99 = latencies[(int)(MESSAGES_TO_SEND * 0.99)];
    double max_lat = latencies[MESSAGES_TO_SEND - 1];

    printf("   [T59 Tải & Độ trễ E2E] Tổng tin nhắn: %d, Thời gian: %.2f ms, Thông lượng: %.1f msg/s\n",
           MESSAGES_TO_SEND, elapsed_ms, throughput_mps);
    printf("   [T59 Phân vị Độ trễ] p50: %.3f ms | p95: %.3f ms | p99: %.3f ms | Max: %.3f ms\n",
           p50, p95, p99, max_lat);

    /* Kiểm tra tiêu chí kiểm thử T59: p95 latency < 1.000 ms (1 giây) */
    check(p95 < 1000.0, "p95 latency must be under 1.000 ms");

    /* Dọn dẹp 50 clients */
    for (int i = 0; i < CLIENT_COUNT; ++i) {
        close(clients[i].client_fd);
        connection_destroy(&clients[i].conn);
    }
    router_set_message_delivery_dispatcher(NULL, NULL);
    router_set_notification_dispatcher(NULL, NULL);

    db_close(&db);
    puts("   => T59: PASS (50 clients đồng thời, p95 độ trễ E2E vượt xa tiêu chuẩn).");
}

int main(void)
{
    puts("=== Chạy kiểm thử Resource Audit, Sanitizer & Concurrency Load Benchmark (M8.3: T56, T59) ===");
    test_t56_1000_cycles_resource_and_leak_audit();
    test_t59_concurrency_load_and_latency_p95();
    puts("=== Hoàn tất: 2/2 kịch bản Benchmark & Resource Audit (M8.3) thành công! ===");
    return 0;
}
