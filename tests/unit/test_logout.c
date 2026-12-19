#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <cjson/cJSON.h>

#include "server/core/request_cache.h"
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
#include "shared/protocol.h"

static void check(bool condition, const char *msg)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", msg);
        exit(EXIT_FAILURE);
    }
}

static void send_raw_frame(int fd, const char *json_str)
{
    size_t body_len = strlen(json_str);
    unsigned char header[4];
    header[0] = (unsigned char)((body_len >> 24) & 0xFF);
    header[1] = (unsigned char)((body_len >> 16) & 0xFF);
    header[2] = (unsigned char)((body_len >> 8) & 0xFF);
    header[3] = (unsigned char)(body_len & 0xFF);
    ssize_t sent = send(fd, header, 4, 0);
    check(sent == 4, "send frame header");
    sent = send(fd, json_str, body_len, 0);
    check(sent == (ssize_t)body_len, "send frame body");
}

static cJSON *recv_json_frame(int fd)
{
    unsigned char header[4];
    ssize_t recvd = recv(fd, header, 4, MSG_WAITALL);
    if (recvd != 4) {
        return NULL;
    }
    uint32_t body_len = ((uint32_t)header[0] << 24) |
                        ((uint32_t)header[1] << 16) |
                        ((uint32_t)header[2] << 8) |
                        (uint32_t)header[3];
    char *buf = malloc(body_len + 1);
    check(buf != NULL, "malloc buf");
    recvd = recv(fd, buf, body_len, MSG_WAITALL);
    check(recvd == (ssize_t)body_len, "recv body");
    buf[body_len] = '\0';
    cJSON *json = cJSON_Parse(buf);
    free(buf);
    return json;
}

/* 1. Chưa đăng nhập: gọi auth.logout bị Router Authentication Gate từ chối AUTH_REQUIRED */
static void test_auth_logout_unauthenticated(void)
{
    printf("1. test_auth_logout_unauthenticated: gọi logout khi chưa đăng nhập... ");
    SessionManager mgr;
    session_manager_init(&mgr);

    ByteBuffer output = {0};
    check(buffer_init(&output, 4096) == BUFFER_OK, "buffer_init");

    const char *raw_req = "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.logout\",\"request_id\":\"1\",\"data\":{}}";
    RouterResult res = router_handle_frame((const unsigned char *)raw_req, strlen(raw_req),
                                           &output, NULL, NULL, NULL, &mgr, "conn-1", 1);
    check(res == ROUTER_OK, "router returns ROUTER_OK for error response");

    FrameView view;
    check(frame_peek(&output, &view) == FRAME_OK, "frame_peek");
    char *resp_str = malloc(view.length + 1);
    memcpy(resp_str, view.body, view.length);
    resp_str[view.length] = '\0';

    cJSON *resp = cJSON_Parse(resp_str);
    check(resp != NULL, "parse response JSON");
    free(resp_str);

    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    check(cJSON_IsBool(ok) && !cJSON_IsTrue(ok), "ok is false");
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    check(cJSON_IsObject(err), "error object exists");
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "AUTH_REQUIRED") == 0,
          "error code is AUTH_REQUIRED");

    cJSON_Delete(resp);
    buffer_destroy(&output);
    session_manager_clear(&mgr);
    printf("PASS\n");
}

/* 2. Đã đăng nhập: gọi auth.logout có data không rỗng trả lỗi VALIDATION_ERROR */
static void test_auth_logout_validation_error(void)
{
    printf("2. test_auth_logout_validation_error: payload thừa field bị từ chối... ");
    SessionManager mgr;
    session_manager_init(&mgr);

    /* Bind user 100 vào conn-1 */
    check(session_manager_bind(&mgr, 100, "conn-1", 1, 1000) == SESSION_OK, "bind user");
    check(session_manager_is_user_online(&mgr, 100), "user is online");

    ByteBuffer output = {0};
    check(buffer_init(&output, 4096) == BUFFER_OK, "buffer_init");

    const char *raw_req = "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.logout\",\"request_id\":\"1\",\"data\":{\"extra\":\"key\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)raw_req, strlen(raw_req),
                                           &output, NULL, NULL, NULL, &mgr, "conn-1", 1);
    check(res == ROUTER_OK, "router returns ROUTER_OK");

    FrameView view;
    check(frame_peek(&output, &view) == FRAME_OK, "frame_peek");
    char *resp_str = malloc(view.length + 1);
    memcpy(resp_str, view.body, view.length);
    resp_str[view.length] = '\0';

    cJSON *resp = cJSON_Parse(resp_str);
    check(resp != NULL, "parse response");
    free(resp_str);

    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    check(cJSON_IsBool(ok) && !cJSON_IsTrue(ok), "ok is false");
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "VALIDATION_ERROR") == 0,
          "error code is VALIDATION_ERROR");
    cJSON_Delete(resp);

    /* Session vẫn còn nguyên */
    check(session_manager_is_user_online(&mgr, 100), "user remains online");
    check(session_manager_count(&mgr) == 1, "session count remains 1");

    buffer_destroy(&output);
    session_manager_clear(&mgr);
    printf("PASS\n");
}

/* 3. Đã đăng nhập: logout thành công, unbind session, ghi audit log, đóng sau flush */
static void test_auth_logout_success(void)
{
    printf("3. test_auth_logout_success: logout thành công, unbind session và audit log... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    /* Đăng ký user Alice */
    UserRecord alice = {0};
    check(auth_service_register(&db, "Alice_Logout", "SecretPass123", 13, "conn-1", 1000, &alice) == AUTH_SERVICE_OK, "register");

    /* Bind session Alice */
    check(session_manager_bind(&mgr, alice.user_id, "conn-1", 1, 1000) == SESSION_OK, "bind session");
    check(session_manager_is_user_online(&mgr, alice.user_id), "Alice online");

    ByteBuffer output = {0};
    check(buffer_init(&output, 4096) == BUFFER_OK, "buffer_init");

    /* Gửi auth.logout */
    const char *raw_req = "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.logout\",\"request_id\":\"1\",\"data\":{}}";
    RouterResult res = router_handle_frame((const unsigned char *)raw_req, strlen(raw_req),
                                           &output, NULL, NULL, &db, &mgr, "conn-1", 1);
    check(res == ROUTER_CLOSE_AFTER_FLUSH, "router returns ROUTER_CLOSE_AFTER_FLUSH");

    /* Parse response */
    FrameView view;
    check(frame_peek(&output, &view) == FRAME_OK, "frame_peek");
    char *resp_str = malloc(view.length + 1);
    memcpy(resp_str, view.body, view.length);
    resp_str[view.length] = '\0';

    cJSON *resp = cJSON_Parse(resp_str);
    check(resp != NULL, "parse response");
    free(resp_str);

    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    check(cJSON_IsBool(ok) && cJSON_IsTrue(ok), "ok is true");
    cJSON *type = cJSON_GetObjectItemCaseSensitive(resp, "type");
    check(cJSON_IsString(type) && strcmp(type->valuestring, "auth.logout") == 0, "type is auth.logout");
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    check(cJSON_IsObject(data), "data is object");
    cJSON *logged_out = cJSON_GetObjectItemCaseSensitive(data, "logged_out");
    check(cJSON_IsBool(logged_out) && cJSON_IsTrue(logged_out), "logged_out is true");
    cJSON_Delete(resp);

    /* Alice đã offline trong RAM */
    check(!session_manager_is_user_online(&mgr, alice.user_id), "Alice is offline");
    check(session_manager_count(&mgr) == 0, "session count is 0");

    /* Kiểm tra audit log */
    int64_t alice_logs = 0;
    check(activity_repo_count_by_user(&db, alice.user_id, &alice_logs) == ACTIVITY_REPO_OK, "count logs");
    /* 1 log từ register + 1 log từ logout = 2 logs */
    check(alice_logs == 2, "2 activity logs for Alice");

    buffer_destroy(&output);
    db_close(&db);
    printf("PASS\n");
}

/* 4. connection.close: hủy session và ghi nhận audit log connection.close */
static void test_connection_close_cleanup(void)
{
    printf("4. test_connection_close_cleanup: connection.close hủy session và ghi audit... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    /* Đăng ký user Bob */
    UserRecord bob = {0};
    check(auth_service_register(&db, "Bob_Close", "SecretPass123", 13, "conn-2", 1000, &bob) == AUTH_SERVICE_OK, "register");

    /* Bind session Bob */
    check(session_manager_bind(&mgr, bob.user_id, "conn-2", 1, 1000) == SESSION_OK, "bind session");
    check(session_manager_is_user_online(&mgr, bob.user_id), "Bob online");

    ByteBuffer output = {0};
    check(buffer_init(&output, 4096) == BUFFER_OK, "buffer_init");

    /* Gửi connection.close */
    const char *raw_req = "{\"v\":1,\"kind\":\"request\",\"type\":\"connection.close\",\"request_id\":\"1\",\"data\":{}}";
    RouterResult res = router_handle_frame((const unsigned char *)raw_req, strlen(raw_req),
                                           &output, NULL, NULL, &db, &mgr, "conn-2", 1);
    check(res == ROUTER_CLOSE_AFTER_FLUSH, "router returns ROUTER_CLOSE_AFTER_FLUSH");

    /* Bob đã offline */
    check(!session_manager_is_user_online(&mgr, bob.user_id), "Bob is offline");
    check(session_manager_count(&mgr) == 0, "session count is 0");

    /* Kiểm tra audit log: 1 register + 1 connection.close = 2 */
    int64_t bob_logs = 0;
    check(activity_repo_count_by_user(&db, bob.user_id, &bob_logs) == ACTIVITY_REPO_OK, "count logs");
    check(bob_logs == 2, "2 activity logs for Bob");

    buffer_destroy(&output);
    db_close(&db);
    printf("PASS\n");
}

/* 5. connection_destroy: đột ngột hủy connection (EOF/timeout), tự unbind và ghi audit */
static void test_connection_destroy_disconnect_cleanup(void)
{
    printf("5. test_connection_destroy_disconnect_cleanup: ngắt kết nối đột ngột unbind và audit... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    int sv[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");

    Connection conn = {0};
    check(connection_init(&conn, sv[0]) == BUFFER_OK, "connection_init");
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", conn.fd);

    /* Đăng ký user Charlie */
    UserRecord charlie = {0};
    check(auth_service_register(&db, "Charlie_Drop", "SecretPass123", 13, conn_id, 1000, &charlie) == AUTH_SERVICE_OK, "register");

    /* Bind session Charlie */
    check(session_manager_bind(&mgr, charlie.user_id, conn_id, conn.generation, 1000) == SESSION_OK, "bind session");
    check(session_manager_is_user_online(&mgr, charlie.user_id), "Charlie online");

    /* Giả lập socket bị drop, gọi connection_destroy */
    connection_destroy(&conn);
    close(sv[1]);

    /* Charlie đã offline an toàn */
    check(!session_manager_is_user_online(&mgr, charlie.user_id), "Charlie is offline");
    check(session_manager_count(&mgr) == 0, "session count is 0");

    /* Kiểm tra audit log: 1 register + 1 disconnect = 2 logs */
    int64_t charlie_logs = 0;
    check(activity_repo_count_by_user(&db, charlie.user_id, &charlie_logs) == ACTIVITY_REPO_OK, "count logs");
    check(charlie_logs == 2, "2 activity logs for Charlie");

    db_close(&db);
    printf("PASS\n");
}

/* 6. Mô phỏng luồng hoàn chỉnh qua socket TCP: login -> logout -> close_after_flush */
static void test_auth_logout_over_connection_socket(void)
{
    printf("6. test_auth_logout_over_connection_socket: luồng TCP login -> logout hoàn chỉnh... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    SessionManager mgr;
    session_manager_init(&mgr);

    int sv[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
    int server_fd = sv[0];
    int client_fd = sv[1];

    Connection conn = {0};
    check(connection_init(&conn, server_fd) == BUFFER_OK, "connection_init");
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", conn.fd);

    /* 1. Đăng ký user David */
    UserRecord david = {0};
    check(auth_service_register(&db, "David_Socket", "SecretPass123", 13, conn_id, 1000, &david) == AUTH_SERVICE_OK, "register");

    /* 2. Client gửi auth.login qua socket */
    send_raw_frame(client_fd, "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\",\"data\":{\"username\":\"David_Socket\",\"password\":\"SecretPass123\"}}");

    size_t processed = 0;
    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive login");
    check(processed == 1, "processed 1 frame");
    check(connection_flush(&conn), "flush login response");

    cJSON *login_resp = recv_json_frame(client_fd);
    check(login_resp != NULL, "recv login response");
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(login_resp, "ok");
    check(cJSON_IsBool(ok) && cJSON_IsTrue(ok), "login ok true");
    cJSON_Delete(login_resp);

    check(session_manager_is_user_online(&mgr, david.user_id), "David is online");

    /* 3. Client gửi auth.logout qua socket */
    send_raw_frame(client_fd, "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.logout\",\"request_id\":\"2\",\"data\":{}}");

    processed = 0;
    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive logout");
    check(processed == 1, "processed 1 frame");
    check(conn.close_after_flush, "conn marked close_after_flush");

    /* Flush logout response */
    check(connection_flush(&conn), "flush logout response");

    cJSON *logout_resp = recv_json_frame(client_fd);
    check(logout_resp != NULL, "recv logout response");
    ok = cJSON_GetObjectItemCaseSensitive(logout_resp, "ok");
    check(cJSON_IsBool(ok) && cJSON_IsTrue(ok), "logout ok true");
    cJSON *data = cJSON_GetObjectItemCaseSensitive(logout_resp, "data");
    cJSON *logged_out = cJSON_GetObjectItemCaseSensitive(data, "logged_out");
    check(cJSON_IsBool(logged_out) && cJSON_IsTrue(logged_out), "logged_out is true");
    cJSON_Delete(logout_resp);

    /* David đã offline */
    check(!session_manager_is_user_online(&mgr, david.user_id), "David is offline");

    /* Connection không nhận thêm frame mới khi đã close_after_flush */
    send_raw_frame(client_fd, "{\"v\":1,\"kind\":\"request\",\"type\":\"system.ping\",\"request_id\":\"3\",\"data\":{}}");
    processed = 0;
    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive skipped");
    check(processed == 0, "0 frames processed while closing");

    close(client_fd);
    connection_destroy(&conn);
    db_close(&db);
    printf("PASS\n");
}

int main(void)
{
    printf("=== Chạy kiểm thử Endpoint auth.logout & Connection Cleanup ===\n");
    test_auth_logout_unauthenticated();
    test_auth_logout_validation_error();
    test_auth_logout_success();
    test_connection_close_cleanup();
    test_connection_destroy_disconnect_cleanup();
    test_auth_logout_over_connection_socket();
    printf("=== Hoàn tất: 6/6 test cases của auth.logout & Cleanup thành công! ===\n");
    return 0;
}
