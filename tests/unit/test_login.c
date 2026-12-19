#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cjson/cJSON.h>

#include "server/core/router.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/net/connection.h"
#include "server/repos/activity_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/auth.h"
#include "server/services/password.h"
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

/* 1. Kiểm tra validation username và password đối với auth.login */
static void test_auth_login_validation(void)
{
    printf("1. test_auth_login_validation: kiểm tra từ chối username/password sai định dạng... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    UserRecord out_user = {0};

    /* Password ngắn < 8 */
    AuthServiceResult res = auth_service_login(&db, &mgr, "alice", "1234567", 7, "conn-1", 1, 1000, &out_user);
    check(res == AUTH_SERVICE_VALIDATION_ERROR, "password < 8 rejected");

    /* Username quá ngắn < 3 */
    res = auth_service_login(&db, &mgr, "al", "Password123!", 12, "conn-1", 1, 1000, &out_user);
    check(res == AUTH_SERVICE_VALIDATION_ERROR, "username < 3 rejected");

    /* Username chứa ký tự không hợp lệ */
    res = auth_service_login(&db, &mgr, "alice@chat", "Password123!", 12, "conn-1", 1, 1000, &out_user);
    check(res == AUTH_SERVICE_VALIDATION_ERROR, "invalid username chars rejected");

    db_close(&db);
    printf("PASS\n");
}

/* 2. Đăng nhập thành công và xác thực dữ liệu phản hồi, audit log, cập nhật last_seen_at */
static void test_auth_login_success(void)
{
    printf("2. test_auth_login_success: đăng nhập thành công, audit log và cập nhật last_seen_at... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    /* 2.1 Đăng ký trước tài khoản Alice */
    UserRecord reg_user = {0};
    AuthServiceResult reg_res = auth_service_register(&db, "Alice_Dev", "SecretPass2026!", 15, "conn-0", 1000, &reg_user);
    check(reg_res == AUTH_SERVICE_OK, "register Alice_Dev succeeds");
    check(reg_user.user_id > 0, "valid user_id");

    /* 2.2 Client kết nối và gửi request auth.login qua socket TCP */
    Connection conn = {0};
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db, &mgr);

    const char *login_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\","
        "\"data\":{\"username\":\"alice_dev\",\"password\":\"SecretPass2026!\"}}";

    ByteBuffer buf = {0};
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, login_req, strlen(login_req)) == FRAME_OK, "encode login req");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    size_t processed = 0;
    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive login frame");
    check(processed == 1, "1 frame processed");
    check(connection_flush(&conn), "flush response");

    /* Đọc frame response từ server */
    unsigned char hdr[4];
    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    char body[4096];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    cJSON *resp = cJSON_Parse(body);
    check(resp != NULL, "parse resp");
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    check(cJSON_IsTrue(ok), "ok is true");

    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    check(cJSON_IsObject(data), "data is object");

    cJSON *user = cJSON_GetObjectItemCaseSensitive(data, "user");
    check(cJSON_IsObject(user), "data.user is object");

    cJSON *uid = cJSON_GetObjectItemCaseSensitive(user, "user_id");
    check(cJSON_IsString(uid) && strcmp(uid->valuestring, "1") == 0, "user_id is canonical string '1'");

    cJSON *uname = cJSON_GetObjectItemCaseSensitive(user, "username");
    check(cJSON_IsString(uname) && strcmp(uname->valuestring, "alice_dev") == 0, "username is alice_dev");

    cJSON *idle = cJSON_GetObjectItemCaseSensitive(data, "heartbeat_idle_ms");
    check(cJSON_IsNumber(idle) && idle->valueint == 30000, "heartbeat_idle_ms is 30000");

    cJSON *timeout = cJSON_GetObjectItemCaseSensitive(data, "heartbeat_timeout_ms");
    check(cJSON_IsNumber(timeout) && timeout->valueint == 10000, "heartbeat_timeout_ms is 10000");

    cJSON_Delete(resp);

    /* 2.3 Kiểm tra trạng thái SessionManager: Alice phải đang online */
    check(session_manager_is_user_online(&mgr, reg_user.user_id), "Alice is online in SessionManager");
    check(session_manager_count(&mgr) == 1, "session count is 1");

    /* 2.4 Kiểm tra DB: last_seen_at phải được cập nhật */
    UserRecord check_user = {0};
    check(user_repo_find_by_id(&db, reg_user.user_id, &check_user) == USER_REPO_OK, "find user in DB");
    check(check_user.has_last_seen, "last_seen_at is set");
    check(check_user.last_seen_at >= 1000, "last_seen_at >= registration time");

    close(peer_fd);
    connection_destroy(&conn);
    db_close(&db);
    printf("PASS\n");
}

/* 3. Đăng nhập sai mật khẩu: trả AUTH_FAILED, ghi log failure, không gắn session */
static void test_auth_login_wrong_password(void)
{
    printf("3. test_auth_login_wrong_password: từ chối sai mật khẩu, ghi audit log failure... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    /* Đăng ký Bob */
    UserRecord bob = {0};
    check(auth_service_register(&db, "Bob_Builder", "CorrectPassword123!", 19, "conn-0", 1000, &bob) == AUTH_SERVICE_OK, "register Bob");

    Connection conn = {0};
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db, &mgr);

    const char *login_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\","
        "\"data\":{\"username\":\"bob_builder\",\"password\":\"WrongPassword999!\"}}";

    ByteBuffer buf = {0};
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, login_req, strlen(login_req)) == FRAME_OK, "encode");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    size_t processed = 0;
    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive");
    check(connection_flush(&conn), "flush");

    unsigned char hdr[4];
    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    char body[4096];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    cJSON *resp = cJSON_Parse(body);
    check(resp != NULL, "parse");
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    check(cJSON_IsFalse(ok), "ok is false");
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    check(err != NULL, "error exists");
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "AUTH_FAILED") == 0, "code is AUTH_FAILED");
    cJSON_Delete(resp);

    /* Bob không được online */
    check(!session_manager_is_user_online(&mgr, bob.user_id), "Bob remains offline");
    check(session_manager_count(&mgr) == 0, "session count remains 0");

    /* Kiểm tra audit log có ghi nhận bản ghi failure */
    int64_t bob_logs = 0;
    check(activity_repo_count_by_user(&db, bob.user_id, &bob_logs) == ACTIVITY_REPO_OK, "count logs");
    /* 1 log từ register + 1 log failure từ login sai pass = 2 logs */
    check(bob_logs == 2, "2 activity logs for Bob");

    close(peer_fd);
    connection_destroy(&conn);
    db_close(&db);
    printf("PASS\n");
}

/* 4. Đăng nhập tài khoản không tồn tại: dùng dummy hash chống timing attack, trả AUTH_FAILED */
static void test_auth_login_nonexistent_user(void)
{
    printf("4. test_auth_login_nonexistent_user: user không tồn tại dùng dummy hash chống timing... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    Connection conn = {0};
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db, &mgr);

    const char *login_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"10\","
        "\"data\":{\"username\":\"ghost_user\",\"password\":\"AnyPassword123!\"}}";

    ByteBuffer buf = {0};
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, login_req, strlen(login_req)) == FRAME_OK, "encode");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    size_t processed = 0;
    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "recv");
    check(connection_flush(&conn), "flush");

    unsigned char hdr[4];
    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    char body[4096];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    cJSON *resp = cJSON_Parse(body);
    check(resp != NULL, "parse");
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "AUTH_FAILED") == 0,
          "nonexistent user receives AUTH_FAILED (same error as wrong password)");
    cJSON_Delete(resp);

    check(session_manager_count(&mgr) == 0, "session count is 0");

    close(peer_fd);
    connection_destroy(&conn);
    db_close(&db);
    printf("PASS\n");
}

/* 5. Chặn dual-login: user đã online trên kết nối khác trả ALREADY_ONLINE */
static void test_auth_login_already_online(void)
{
    printf("5. test_auth_login_already_online: chặn đăng nhập tài khoản đang online... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    UserRecord carol = {0};
    check(auth_service_register(&db, "carol", "SecretPass123!", 14, "conn-0", 1000, &carol) == AUTH_SERVICE_OK, "register Carol");

    /* Kết nối 1: Carol đăng nhập thành công */
    Connection conn1 = {0};
    int peer1 = -1;
    open_test_socketpair(&conn1, &peer1, &db, &mgr);

    const char *login_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\","
        "\"data\":{\"username\":\"carol\",\"password\":\"SecretPass123!\"}}";

    ByteBuffer buf = {0};
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, login_req, strlen(login_req)) == FRAME_OK, "encode");
    send_raw_bytes(peer1, buf.data, buf.length);
    buffer_destroy(&buf);

    size_t processed = 0;
    check(connection_receive(&conn1, &processed) == CONNECTION_RECEIVE_OK, "recv 1");
    check(connection_flush(&conn1), "flush 1");

    unsigned char hdr[4];
    check(read(peer1, hdr, 4) == 4, "read hdr");
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    char body[4096];
    check(read(peer1, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';
    cJSON *resp1 = cJSON_Parse(body);
    check(resp1 != NULL, "parse resp 1");
    check(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")), "conn 1 login succeeds");
    cJSON_Delete(resp1);
    check(session_manager_is_user_online(&mgr, carol.user_id), "Carol is online on conn 1");

    /* Kết nối 2: cố gắng đăng nhập cùng tài khoản Carol */
    Connection conn2 = {0};
    int peer2 = -1;
    open_test_socketpair(&conn2, &peer2, &db, &mgr);

    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, login_req, strlen(login_req)) == FRAME_OK, "encode");
    send_raw_bytes(peer2, buf.data, buf.length);
    buffer_destroy(&buf);

    check(connection_receive(&conn2, &processed) == CONNECTION_RECEIVE_OK, "recv 2");
    check(connection_flush(&conn2), "flush 2");

    check(read(peer2, hdr, 4) == 4, "read hdr 2");
    len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    check(read(peer2, body, len) == (ssize_t)len, "read body 2");
    body[len] = '\0';

    cJSON *resp2 = cJSON_Parse(body);
    check(resp2 != NULL, "parse resp 2");
    cJSON *err2 = cJSON_GetObjectItemCaseSensitive(resp2, "error");
    cJSON *code2 = cJSON_GetObjectItemCaseSensitive(err2, "code");
    check(cJSON_IsString(code2) && strcmp(code2->valuestring, "ALREADY_ONLINE") == 0,
          "second login rejected with ALREADY_ONLINE");
    cJSON_Delete(resp2);

    /* Phiên kết nối 1 của Carol vẫn an toàn nguyên vẹn */
    check(session_manager_is_user_online(&mgr, carol.user_id), "Carol session 1 remains active");

    close(peer1);
    close(peer2);
    connection_destroy(&conn1);
    connection_destroy(&conn2);
    db_close(&db);
    printf("PASS\n");
}

/* 6. Kiểm tra chính sách Replay Cache W02/W03 và lỗi Schema */
static void test_auth_login_no_replay_cache_and_schema_errors(void)
{
    printf("6. test_auth_login_no_replay_cache_and_schema_errors: replay cache W02/W03 và schema errors... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    UserRecord dave = {0};
    check(auth_service_register(&db, "dave", "Password123!", 12, "conn-0", 1000, &dave) == AUTH_SERVICE_OK, "register Dave");

    Connection conn = {0};
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db, &mgr);

    /* 6.1 Request chứa field lạ "admin": true -> bị VALIDATION_ERROR */
    const char *extra_field_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\","
        "\"data\":{\"username\":\"dave\",\"password\":\"Password123!\",\"admin\":true}}";

    ByteBuffer buf = {0};
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, extra_field_req, strlen(extra_field_req)) == FRAME_OK, "encode");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    size_t processed = 0;
    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "recv");
    check(connection_flush(&conn), "flush");

    unsigned char hdr[4];
    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    char body[4096];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    cJSON *resp = cJSON_Parse(body);
    check(resp != NULL, "parse");
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "VALIDATION_ERROR") == 0,
          "extra field rejected with VALIDATION_ERROR");
    cJSON_Delete(resp);

    /* 6.2 Đăng nhập hợp lệ với request_id="2" */
    const char *valid_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"2\","
        "\"data\":{\"username\":\"dave\",\"password\":\"Password123!\"}}";

    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, valid_req, strlen(valid_req)) == FRAME_OK, "encode");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "recv");
    check(connection_flush(&conn), "flush");

    check(read(peer_fd, hdr, 4) == 4, "read hdr");
    len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body");
    body[len] = '\0';

    resp = cJSON_Parse(body);
    check(resp != NULL, "parse");
    check(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")), "login succeeds");
    cJSON_Delete(resp);

    /* 6.3 Gửi lại cùng request_id="2": không cache credential, router phải trả REQUEST_ID_EXPIRED */
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, valid_req, strlen(valid_req)) == FRAME_OK, "encode");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "recv retry");
    check(connection_flush(&conn), "flush retry");

    check(read(peer_fd, hdr, 4) == 4, "read retry hdr");
    len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    check(read(peer_fd, body, len) == (ssize_t)len, "read retry body");
    body[len] = '\0';

    cJSON *retry_resp = cJSON_Parse(body);
    check(retry_resp != NULL, "parse retry");
    err = cJSON_GetObjectItemCaseSensitive(retry_resp, "error");
    code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "REQUEST_ID_EXPIRED") == 0,
          "retrying auth request_id returns REQUEST_ID_EXPIRED per W02/W03");
    cJSON_Delete(retry_resp);

    close(peer_fd);
    connection_destroy(&conn);
    db_close(&db);
    printf("PASS\n");
}

int main(void)
{
    puts("=== Chạy kiểm thử Endpoint auth.login (Router Handler & Auth Service) ===");
    test_auth_login_validation();
    test_auth_login_success();
    test_auth_login_wrong_password();
    test_auth_login_nonexistent_user();
    test_auth_login_already_online();
    test_auth_login_no_replay_cache_and_schema_errors();
    puts("=== Hoàn tất: 6/6 test cases của Endpoint auth.login thành công! ===");
    return 0;
}
