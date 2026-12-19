#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cjson/cJSON.h>

#include "server/core/session.h"
#include "server/core/router.h"
#include "server/db/db.h"
#include "server/net/connection.h"
#include "shared/buffer.h"
#include "shared/frame.h"
#include "shared/limits.h"
#include "shared/protocol.h"

static void check(bool condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(EXIT_FAILURE);
    }
}

static void send_raw_bytes(int fd, const void *data, size_t length)
{
    const unsigned char *bytes = data;
    size_t sent = 0;
    while (sent < length) {
        ssize_t res = send(fd, bytes + sent, length - sent, MSG_NOSIGNAL);
        check(res > 0, "send raw bytes");
        sent += (size_t)res;
    }
}

static void open_test_socketpair(Connection *conn, int *peer_fd, Database *db, SessionManager *session_mgr)
{
    int fds[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair creation");
    check(connection_init(conn, fds[0]) == BUFFER_OK, "connection_init");
    connection_set_db(conn, db);
    connection_set_session_manager(conn, session_mgr);
    *peer_fd = fds[1];
}

/* 1. Kiểm tra bind và tra cứu hai chiều cơ bản */
static void test_session_manager_basic_bind_and_find(void)
{
    printf("1. test_session_manager_basic_bind_and_find: kiểm tra gán và tra cứu 2 chiều... ");

    SessionManager mgr;
    session_manager_init(&mgr);
    check(session_manager_count(&mgr) == 0, "initial count is 0");

    SessionResult res = session_manager_bind(&mgr, 1, "conn-10", 1, 1000);
    check(res == SESSION_OK, "bind user 1 to conn-10");
    check(session_manager_count(&mgr) == 1, "count is 1");
    check(session_manager_is_user_online(&mgr, 1), "user 1 is online");
    check(!session_manager_is_user_online(&mgr, 2), "user 2 is offline");

    /* Tra cứu theo user_id */
    SessionEntry entry = {0};
    check(session_manager_find_by_user(&mgr, 1, &entry) == SESSION_OK, "find by user 1");
    check(strcmp(entry.connection_id, "conn-10") == 0, "connection_id is conn-10");
    check(entry.generation == 1, "generation is 1");
    check(entry.authenticated_at_ms == 1000, "authenticated_at_ms is 1000");

    /* Tra cứu theo connection_id */
    SessionEntry entry2 = {0};
    check(session_manager_find_by_connection(&mgr, "conn-10", &entry2) == SESSION_OK, "find by conn-10");
    check(entry2.user_id == 1, "user_id is 1");

    int64_t authed_uid = 0;
    check(session_manager_is_connection_authenticated(&mgr, "conn-10", &authed_uid), "conn-10 is authenticated");
    check(authed_uid == 1, "authed_uid is 1");
    check(!session_manager_is_connection_authenticated(&mgr, "conn-99", NULL), "conn-99 not authenticated");

    /* Unbind theo user_id */
    char unbind_conn_id[32] = {0};
    check(session_manager_unbind_by_user(&mgr, 1, unbind_conn_id, sizeof(unbind_conn_id)) == SESSION_OK, "unbind user 1");
    check(strcmp(unbind_conn_id, "conn-10") == 0, "unbound conn was conn-10");
    check(session_manager_count(&mgr) == 0, "count after unbind is 0");
    check(!session_manager_is_user_online(&mgr, 1), "user 1 now offline");

    printf("PASS\n");
}

/* 2. Kiểm tra chống dual-login trên 2 kết nối khác nhau */
static void test_session_manager_prevent_dual_login(void)
{
    printf("2. test_session_manager_prevent_dual_login: chặn cùng 1 user login ở 2 kết nối... ");

    SessionManager mgr;
    session_manager_init(&mgr);

    check(session_manager_bind(&mgr, 42, "conn-1", 1, 1000) == SESSION_OK, "bind user 42 on conn-1");
    /* Thử bind cùng user 42 lên conn-2 */
    SessionResult res = session_manager_bind(&mgr, 42, "conn-2", 2, 1050);
    check(res == SESSION_ALREADY_ONLINE, "prevent dual-login for user 42");
    check(session_manager_count(&mgr) == 1, "count still 1");

    printf("PASS\n");
}

/* 3. Kiểm tra chặn 1 kết nối login đè nhiều tài khoản */
static void test_session_manager_prevent_duplicate_connection(void)
{
    printf("3. test_session_manager_prevent_duplicate_connection: chặn 1 kết nối login 2 lần... ");

    SessionManager mgr;
    session_manager_init(&mgr);

    check(session_manager_bind(&mgr, 10, "conn-1", 1, 1000) == SESSION_OK, "bind user 10 on conn-1");
    /* Thử bind user 20 lên cùng conn-1 */
    SessionResult res = session_manager_bind(&mgr, 20, "conn-1", 1, 1050);
    check(res == SESSION_ALREADY_AUTHENTICATED, "prevent duplicate login on same connection");
    check(session_manager_count(&mgr) == 1, "count still 1");

    printf("PASS\n");
}

/* 4. Kiểm tra connection generation và chống fd reuse */
static void test_session_manager_generation_and_fd_reuse(void)
{
    printf("4. test_session_manager_generation_and_fd_reuse: chống fd reuse qua generation... ");

    SessionManager mgr;
    session_manager_init(&mgr);

    /* Giả sử socket fd 5 được cấp generation 100 */
    check(session_manager_bind(&mgr, 77, "conn-5", 100, 2000) == SESSION_OK, "bind conn-5 gen 100");

    /* Một timer cũ hoặc luồng cũ muốn unbind conn-5 với generation cũ (ví dụ gen 99) */
    int64_t unbind_uid = 0;
    SessionResult res = session_manager_unbind_by_connection(&mgr, "conn-5", 99, &unbind_uid);
    check(res == SESSION_GENERATION_MISMATCH, "mismatched generation rejected");
    check(session_manager_is_user_online(&mgr, 77), "user 77 still online");

    /* Unbind đúng generation 100 */
    res = session_manager_unbind_by_connection(&mgr, "conn-5", 100, &unbind_uid);
    check(res == SESSION_OK, "correct generation unbind succeeds");
    check(unbind_uid == 77, "unbound user is 77");
    check(!session_manager_is_user_online(&mgr, 77), "user 77 offline");

    printf("PASS\n");
}

/* 5. Kiểm tra giới hạn số lượng session tối đa (CHAT_MAX_CONNECTIONS = 100) */
static void test_session_manager_limits(void)
{
    printf("5. test_session_manager_limits: kiểm tra trần 100 session tối đa... ");

    SessionManager mgr;
    session_manager_init(&mgr);

    for (size_t i = 0; i < CHAT_MAX_CONNECTIONS; ++i) {
        char cid[32];
        snprintf(cid, sizeof(cid), "conn-%zu", i + 1);
        check(session_manager_bind(&mgr, (int64_t)(i + 1), cid, (uint64_t)(i + 1), 1000) == SESSION_OK, "bind session");
    }
    check(session_manager_count(&mgr) == CHAT_MAX_CONNECTIONS, "reached 100 sessions");

    /* Session thứ 101 phải bị từ chối */
    SessionResult overflow = session_manager_bind(&mgr, 101, "conn-101", 101, 1000);
    check(overflow == SESSION_LIMIT_EXCEEDED, "overflow session rejected with SESSION_LIMIT_EXCEEDED");

    session_manager_clear(&mgr);
    check(session_manager_count(&mgr) == 0, "clear resets count to 0");

    printf("PASS\n");
}

/* 6. Kiểm tra Authentication Gate trong Router (chặn nhóm A khi chưa auth, chặn nhóm U khi đã auth, cho phép nhóm B) */
static void test_router_authentication_gate(void)
{
    printf("6. test_router_authentication_gate: kiểm tra Router Authentication Gate (A, U, B)... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open memory db");

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    Connection conn = {0};
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db, &session_mgr);

    /* --- Giai đoạn 1: Kết nối CHƯA đăng nhập --- */

    /* 1.1 Gửi request loại A: friend.list -> Bắt buộc phải bị AUTH_REQUIRED */
    const char *friend_list_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"1\",\"data\":{}}";
    ByteBuffer buf = {0};
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, friend_list_req, strlen(friend_list_req)) == FRAME_OK, "encode friend.list");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    size_t processed = 0;
    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive friend.list");
    check(connection_flush(&conn), "flush friend.list response");

    unsigned char hdr[4];
    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    char body[4096];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    cJSON *resp = cJSON_Parse(body);
    check(resp != NULL, "parse resp");
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    check(err != NULL, "error object present");
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "AUTH_REQUIRED") == 0,
          "unauthenticated request to group A rejected with AUTH_REQUIRED");
    cJSON_Delete(resp);

    /* 1.2 Gửi request loại A: direct.send -> Bắt buộc phải bị AUTH_REQUIRED */
    const char *direct_send_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"2\","
        "\"data\":{\"recipient_user_id\":\"2\",\"client_msg_id\":\"msg-1\",\"text\":\"Hello\"}}";
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, direct_send_req, strlen(direct_send_req)) == FRAME_OK, "encode direct.send");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive direct.send");
    check(connection_flush(&conn), "flush direct.send response");
    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    resp = cJSON_Parse(body);
    check(resp != NULL, "parse resp");
    err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "AUTH_REQUIRED") == 0,
          "direct.send rejected with AUTH_REQUIRED");
    cJSON_Delete(resp);

    /* 1.3 Gửi request loại B: system.ping -> Cho phép thành công */
    const char *ping_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"system.ping\",\"request_id\":\"3\",\"data\":{}}";
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, ping_req, strlen(ping_req)) == FRAME_OK, "encode ping");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive ping");
    check(connection_flush(&conn), "flush ping response");
    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    resp = cJSON_Parse(body);
    check(resp != NULL, "parse resp");
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    check(cJSON_IsTrue(ok), "system.ping succeeds when unauthenticated");
    cJSON_Delete(resp);

    /* --- Giai đoạn 2: Kết nối ĐÃ ĐĂNG NHẬP (Authenticated) --- */
    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", conn.fd);
    check(session_manager_bind(&session_mgr, 100, conn_id, connection_get_generation(&conn), 5000) == SESSION_OK,
          "bind user 100 to connection");

    /* 2.1 Gửi request loại U: auth.register khi đã login -> Phải bị ALREADY_AUTHENTICATED */
    const char *reg_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.register\",\"request_id\":\"4\","
        "\"data\":{\"username\":\"new_user\",\"password\":\"Pass123456!\"}}";
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, reg_req, strlen(reg_req)) == FRAME_OK, "encode register");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive register");
    check(connection_flush(&conn), "flush register response");
    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    resp = cJSON_Parse(body);
    check(resp != NULL, "parse resp");
    err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "ALREADY_AUTHENTICATED") == 0,
          "auth.register rejected with ALREADY_AUTHENTICATED when already logged in");
    cJSON_Delete(resp);

    /* 2.2 Gửi request loại B: system.ping khi đã login -> Vẫn cho phép thành công */
    const char *ping_req2 =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"system.ping\",\"request_id\":\"5\",\"data\":{}}";
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, ping_req2, strlen(ping_req2)) == FRAME_OK, "encode ping 2");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive ping 2");
    check(connection_flush(&conn), "flush ping 2 response");
    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    resp = cJSON_Parse(body);
    check(resp != NULL, "parse resp");
    ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    check(cJSON_IsTrue(ok), "system.ping succeeds when authenticated");
    cJSON_Delete(resp);

    /* 2.3 Đóng kết nối: connection_destroy phải tự động unbind session */
    close(peer_fd);
    connection_destroy(&conn);
    check(!session_manager_is_user_online(&session_mgr, 100),
          "connection_destroy automatically unbinds session from SessionManager");
    check(session_manager_count(&session_mgr) == 0, "session count becomes 0 after connection_destroy");

    db_close(&db);
    printf("PASS\n");
}

int main(void)
{
    puts("=== Chạy kiểm thử Module Session Manager & Authentication Gate ===");
    test_session_manager_basic_bind_and_find();
    test_session_manager_prevent_dual_login();
    test_session_manager_prevent_duplicate_connection();
    test_session_manager_generation_and_fd_reuse();
    test_session_manager_limits();
    test_router_authentication_gate();
    puts("=== Hoàn tất: 6/6 test cases của Session Manager & Auth Gate thành công! ===");
    return 0;
}
