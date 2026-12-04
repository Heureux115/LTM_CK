#define _POSIX_C_SOURCE 200809L

#include "server/core/delivery_scheduler.h"
#include "server/core/request_cache.h"
#include "server/core/router.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/logging/logger.h"
#include "server/net/connection.h"
#include "server/net/listener.h"
#include "server/repos/activity_repo.h"
#include "server/repos/friend_repo.h"
#include "server/repos/group_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/auth.h"
#include "server/services/groups.h"
#include "server/services/messages.h"
#include "shared/frame.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static int64_t get_time_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void open_test_socketpair(Connection *conn, int *peer_fd, Database *db, SessionManager *sm)
{
    memset(conn, 0, sizeof(*conn));
    int s[2];
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, s) == 0, "socketpair");
    check(connection_init(conn, s[0]) == BUFFER_OK, "init conn");
    if (db != NULL) {
        connection_set_db(conn, db);
    }
    if (sm != NULL) {
        connection_set_session_manager(conn, sm);
    }
    *peer_fd = s[1];
}

static void send_frame(int peer_fd, const char *json_body)
{
    ByteBuffer buf = {0};
    check(buffer_init(&buf, strlen(json_body) + 8) == BUFFER_OK, "buf init");
    check(frame_encode(&buf, json_body, strlen(json_body)) == FRAME_OK, "frame encode");
    size_t sent = 0;
    while (sent < buf.length) {
        ssize_t n = send(peer_fd, buf.data + sent, buf.length - sent, MSG_NOSIGNAL);
        check(n > 0, "send");
        sent += (size_t)n;
    }
    buffer_destroy(&buf);
}

static char *read_frame(int peer_fd)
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
        check(n > 0, "read chunk");
        received += (size_t)n;
    }
    body[len] = '\0';
    return body;
}

/* ========================================================================= */
/* T54: SQLite Busy Timeout, Rollback & Non-blocking Error Handling          */
/* ========================================================================= */
static void test_t54_db_busy_timeout_and_rollback(void)
{
    printf("1. test_t54_db_busy_timeout_and_rollback: SQLite busy timeout 100ms & error handling... ");

    const char *db_file = "/tmp/test_chat_t54_busy.db";
    unlink(db_file);

    Database db;
    check(db_open(db_file, &db) == DB_OK, "open server db");

    /* Tạo một user mẫu */
    UserRecord user_alice;
    const char *alice_pw = "Pass123456!";
    check(auth_service_register(&db, "alice_busy", alice_pw, strlen(alice_pw), "conn-1", 1000, &user_alice) == AUTH_SERVICE_OK,
          "register alice");

    /* Mở kết nối SQLite ngoài thứ hai để chiếm write lock */
    sqlite3 *ext_handle = NULL;
    check(sqlite3_open_v2(db_file, &ext_handle, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK, "open ext db");
    check(sqlite3_exec(ext_handle, "BEGIN EXCLUSIVE;", NULL, NULL, NULL) == SQLITE_OK, "lock ext db");

    int64_t start_ms = get_time_ms();
    /* Thực hiện transaction ghi trên kết nối chính: db_begin_immediate */
    DbResult begin_res = db_begin_immediate(&db);
    int64_t elapsed_ms = get_time_ms() - start_ms;

    /* Busy timeout cấu hình là CHAT_DB_BUSY_TIMEOUT_MS = 100ms */
    check(begin_res == DB_BUSY, "must return DB_BUSY after timeout");
    check(elapsed_ms >= 80, "must wait approximately CHAT_DB_BUSY_TIMEOUT_MS");

    /* Kiểm tra router handler qua connection trả TEMPORARY_UNAVAILABLE khi DB bận */
    Connection conn;
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db, NULL);

    /* Thử gửi request auth.register khi DB đang bị lock */
    const char *req_json =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.register\",\"request_id\":\"101\","
        "\"data\":{\"username\":\"bob_busy\",\"password\":\"Pass123456!\"}}";
    send_frame(peer_fd, req_json);

    size_t processed = 0;
    ConnectionReceiveResult rc = connection_receive(&conn, &processed);
    check(rc == CONNECTION_RECEIVE_OK, "receive frame");
    check(processed == 1, "processed 1 frame");
    check(connection_flush(&conn), "flush response");

    char *resp_str = read_frame(peer_fd);
    check(resp_str != NULL, "read response frame");

    cJSON *resp_json = cJSON_Parse(resp_str);
    free(resp_str);
    check(resp_json != NULL, "parse response");
    cJSON *ok_field = cJSON_GetObjectItem(resp_json, "ok");
    check(cJSON_IsFalse(ok_field), "ok is false");
    cJSON *err_obj = cJSON_GetObjectItem(resp_json, "error");
    check(err_obj != NULL, "has error object");
    cJSON *code_field = cJSON_GetObjectItem(err_obj, "code");
    check(code_field != NULL && (strcmp(code_field->valuestring, "STORAGE_ERROR") == 0 ||
                                 strcmp(code_field->valuestring, "TEMPORARY_UNAVAILABLE") == 0),
          "error code must be STORAGE_ERROR or TEMPORARY_UNAVAILABLE");
    cJSON_Delete(resp_json);

    close(peer_fd);
    connection_destroy(&conn);

    /* Mở khóa SQLite ngoài */
    check(sqlite3_exec(ext_handle, "COMMIT;", NULL, NULL, NULL) == SQLITE_OK, "unlock ext db");
    sqlite3_close(ext_handle);

    /* Sau khi mở khóa, transaction tiếp theo thành công ngay lập tức */
    check(db_begin_immediate(&db) == DB_OK, "begin after unlock");
    check(db_commit(&db) == DB_OK, "commit after unlock");

    db_close(&db);
    unlink(db_file);
    puts("PASS");
}

/* ========================================================================= */
/* T55: DB Constraint Violations, Invariants & Integrity Check               */
/* ========================================================================= */
static void test_t55_db_constraints_invariants_and_integrity(void)
{
    printf("2. test_t55_db_constraints_invariants_and_integrity: FK/UNIQUE, owner invariant & integrity... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open memory db");

    /* 1. Kiểm tra PRAGMA integrity_check và foreign_key_check */
    check(db_check_integrity(&db), "db_check_integrity must be clean");

    /* 2. Tạo 2 user hợp lệ */
    int64_t u1_id = 0, u2_id = 0;
    check(user_repo_create(&db, "user_one", "hash_one", 1000, &u1_id) == USER_REPO_OK, "create user 1");
    check(user_repo_create(&db, "user_two", "hash_two", 1000, &u2_id) == USER_REPO_OK, "create user 2");

    /* 3. Vi phạm UNIQUE username (case-insensitive) */
    int64_t u_dup_id = 0;
    check(user_repo_create(&db, "User_One", "hash_other", 1000, &u_dup_id) == USER_REPO_USERNAME_TAKEN,
          "reject duplicate canonical username");

    /* 4. Vi phạm Foreign Key trong bảng activity_logs (actor không tồn tại) */
    int64_t fake_user_id = 999999;
    int64_t dummy_log_id = 0;
    check(activity_repo_log(&db, 1000, ACTIVITY_LEVEL_INFO, &fake_user_id, "conn-1", "test.action",
                            ACTIVITY_OUTCOME_SUCCESS, ACTIVITY_TARGET_NONE, NULL, NULL, &dummy_log_id) == ACTIVITY_REPO_DB_ERROR,
          "reject non-existent actor_user_id by Foreign Key");

    /* 5. Vi phạm Foreign Key trong bảng direct_messages (recipient không tồn tại) */
    DirectMessageRecord dummy_rec = {0};
    check(message_repo_insert_direct(&db, u1_id, 888888, "0123456789abcdef0123456789abcdef",
                                     "hello", 1000, &dummy_rec) != MESSAGE_REPO_OK,
          "reject non-existent direct message recipient by FK or friendship check");

    /* 6. Owner Invariant: Chặn xóa Owner khỏi nhóm đang mở */
    ChatGroupRecord grp_rec = {0};
    check(group_repo_create_group(&db, "Test Invariant Group", "private", u1_id, 1000, &grp_rec) == GROUP_REPO_OK,
          "create group");

    /* Thử xóa owner u1 bằng group_service_remove_member */
    UserRecord removed_user = {0};
    size_t remaining_count = 0;
    GroupServiceResult rm_res = group_service_remove_member(&db, u1_id, grp_rec.group_id, u1_id, "conn-1", 1005, &removed_user, &remaining_count);
    check(rm_res == GROUP_SERVICE_FORBIDDEN || rm_res == GROUP_SERVICE_VALIDATION_ERROR,
          "owner cannot be removed from active group");

    /* 7. Schema Version Mismatch: Mở DB có schema_version quá mới */
    const char *future_db_path = "/tmp/test_chat_t55_future.db";
    unlink(future_db_path);
    sqlite3 *fut_handle = NULL;
    check(sqlite3_open_v2(future_db_path, &fut_handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) == SQLITE_OK, "open fut db");
    check(sqlite3_exec(fut_handle, "PRAGMA user_version = 99;", NULL, NULL, NULL) == SQLITE_OK, "set future version");
    sqlite3_close(fut_handle);

    Database fut_db;
    check(db_open(future_db_path, &fut_db) == DB_UNSUPPORTED_VERSION, "must reject future schema version");
    unlink(future_db_path);

    /* 8. Kiểm tra lại integrity sạch */
    check(db_check_integrity(&db), "db integrity clean after all tests");

    db_close(&db);
    puts("PASS");
}

/* ========================================================================= */
/* T57: Network Bind Conflict, Connection Errors & Shutdown Pending State    */
/* ========================================================================= */
static void test_t57_network_bind_conflict_and_shutdown_pending(void)
{
    printf("3. test_t57_network_bind_conflict_and_shutdown_pending: bind conflict & shutdown pending preserved... ");

    /* 1. Kiểm tra bind conflict (EADDRINUSE) qua ephemeral port */
    int primary_listener = listener_open(CHAT_DEFAULT_HOST, 0, 16);
    check(primary_listener != -1, "open primary listener on ephemeral port");

    struct sockaddr_in bound_addr = {0};
    socklen_t addr_len = sizeof(bound_addr);
    check(getsockname(primary_listener, (struct sockaddr *)&bound_addr, &addr_len) == 0, "getsockname");
    uint16_t allocated_port = ntohs(bound_addr.sin_port);
    check(allocated_port > 0, "allocated port > 0");

    int duplicate_listener = listener_open(CHAT_DEFAULT_HOST, allocated_port, 16);
    check(duplicate_listener == -1, "duplicate listener must fail");
    check(errno == EADDRINUSE, "errno must be EADDRINUSE");

    close(primary_listener);

    /* 2. Kiểm tra lưu trữ pending messages qua shutdown / restart */
    const char *persist_db = "/tmp/test_chat_t57_persist.db";
    unlink(persist_db);

    Database db;
    check(db_open(persist_db, &db) == DB_OK, "open persist db");

    int64_t alice_id = 0, bob_id = 0;
    check(user_repo_create(&db, "alice_t57", "hash1", 1000, &alice_id) == USER_REPO_OK, "create alice");
    check(user_repo_create(&db, "bob_t57", "hash2", 1000, &bob_id) == USER_REPO_OK, "create bob");
    check(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK, "friendship");

    /* Alice gửi tin nhắn tới Bob đang offline (pending) */
    DirectMessageRecord msg_rec = {0};
    check(message_repo_insert_direct(&db, alice_id, bob_id, "11111111111111111111111111111111",
                                     "Persistent pending message", 1001, &msg_rec) == MESSAGE_REPO_OK,
          "insert pending message");
    check(msg_rec.message_id > 0, "msg stored");

    /* Mô phỏng server shutdown và khởi động lại: đóng và mở lại DB */
    db_close(&db);

    Database db_restart;
    check(db_open(persist_db, &db_restart) == DB_OK, "reopen server db after shutdown");

    /* Xác nhận tin nhắn vẫn ở trạng thái pending, delivered_at IS NULL */
    DirectMessageRecord pending_msgs[10];
    size_t count = 0;
    check(message_repo_list_pending_for_recipient(&db_restart, bob_id, 10, pending_msgs, &count) == MESSAGE_REPO_OK,
          "query pending after restart");
    check(count == 1, "exactly 1 pending message remains");
    check(pending_msgs[0].message_id == msg_rec.message_id, "message_id matches");
    check(strcmp(pending_msgs[0].body, "Persistent pending message") == 0, "body matches");

    db_close(&db_restart);
    unlink(persist_db);
    puts("PASS");
}

/* ========================================================================= */
/* T58: Request Cache Replay, Reused Payload, Eviction & Auth Bypass         */
/* ========================================================================= */
static void test_t58_request_cache_replay_and_eviction(void)
{
    printf("4. test_t58_request_cache_replay_and_eviction: replay match, reused error & FIFO eviction... ");

    RequestCache cache;
    request_cache_init(&cache);

    const char *payload_a = "{\"action\":\"ping\"}";
    const char *payload_b = "{\"action\":\"pong\"}";
    const unsigned char resp_frame[16] = {0x00, 0x00, 0x00, 0x04, 't', 'e', 's', 't'};

    const RequestCacheEntry *entry = NULL;

    /* 1. Request mới tinh */
    check(request_cache_check(&cache, 0, 1, "ping", payload_a, &entry) == CACHE_LOOKUP_NEW, "lookup new");
    check(request_cache_put(&cache, 1, "ping", payload_a, resp_frame, 8), "cache put");

    /* 2. Replay cùng ID và cùng payload -> MATCH */
    check(request_cache_check(&cache, 1, 1, "ping", payload_a, &entry) == CACHE_LOOKUP_MATCH, "lookup match");
    check(entry != NULL && entry->response_frame_length == 8, "match entry frame");

    /* 3. Replay cùng ID nhưng payload khác -> REUSED */
    check(request_cache_check(&cache, 1, 1, "ping", payload_b, &entry) == CACHE_LOOKUP_REUSED, "lookup reused");

    /* 4. Eviction: Đẩy thêm 64 request để request_id=1 bị evict khỏi FIFO cache */
    for (uint64_t req_id = 2; req_id <= 66; ++req_id) {
        char dyn_payload[64];
        snprintf(dyn_payload, sizeof(dyn_payload), "{\"req\":%llu}", (unsigned long long)req_id);
        check(request_cache_put(&cache, req_id, "test", dyn_payload, resp_frame, 8), "cache put batch");
    }

    /* Kiểm tra request_id=1 đã bị evict (với high_water=66) -> EXPIRED */
    check(request_cache_check(&cache, 66, 1, "ping", payload_a, &entry) == CACHE_LOOKUP_EXPIRED,
          "evicted request returns EXPIRED");

    request_cache_destroy(&cache);

    /* 5. Kiểm tra auth.register qua connection không bị cache replay (W02/W03) */
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open memory db");

    Connection conn;
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db, NULL);

    /* Gửi auth.register với request_id=1 */
    const char *reg_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.register\",\"request_id\":\"1\","
        "\"data\":{\"username\":\"alice_nocache\",\"password\":\"Pass123456!\"}}";
    send_frame(peer_fd, reg_req);

    size_t processed = 0;
    ConnectionReceiveResult rc = connection_receive(&conn, &processed);
    check(rc == CONNECTION_RECEIVE_OK, "connection_receive");
    check(processed == 1, "processed 1 frame");

    /* Request cache của conn không được chứa request_id=1 của auth (count == 0, lookup == EXPIRED) */
    check(conn.request_cache.count == 0, "request cache count must be 0 for auth");
    const RequestCacheEntry *cached_auth = NULL;
    check(request_cache_check(&conn.request_cache, conn.high_water_request_id, 1, "auth.register", "{}", &cached_auth) == CACHE_LOOKUP_EXPIRED,
          "auth endpoints must not be cached in request cache");

    close(peer_fd);
    connection_destroy(&conn);
    db_close(&db);
    puts("PASS");
}

int main(void)
{
    puts("=== Chạy kiểm thử Server Lifecycle, Fault Injection & Error Recovery (M8.2: T54, T55, T57, T58) ===");
    test_t54_db_busy_timeout_and_rollback();
    test_t55_db_constraints_invariants_and_integrity();
    test_t57_network_bind_conflict_and_shutdown_pending();
    test_t58_request_cache_replay_and_eviction();
    puts("=== Hoàn tất: 4/4 kịch bản kiểm thử Server Lifecycle (M8.2) thành công! ===");
    return 0;
}
