#define _POSIX_C_SOURCE 200809L

#include "server/services/auth.h"
#include "server/repos/activity_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/password.h"
#include "server/net/connection.h"
#include "server/core/router.h"
#include "shared/frame.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cjson/cJSON.h>

static void check(bool condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(EXIT_FAILURE);
    }
}

static void test_auth_register_validation(void)
{
    printf("1. test_auth_register_validation: kiểm tra từ chối username/password sai định dạng... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    UserRecord out_user;
    /* Username quá ngắn (< 3) */
    check(auth_service_register(&db, "al", "Password123!", 12, "conn-1", 1000, &out_user) == AUTH_SERVICE_VALIDATION_ERROR,
          "reject short username");

    /* Username quá dài (> 32) */
    check(auth_service_register(&db, "username_exceeding_the_maximum_allowed_length_of_32_characters", "Password123!", 12, "conn-1", 1000, &out_user) == AUTH_SERVICE_VALIDATION_ERROR,
          "reject long username");

    /* Username chứa ký tự không hợp lệ */
    check(auth_service_register(&db, "alice!", "Password123!", 12, "conn-1", 1000, &out_user) == AUTH_SERVICE_VALIDATION_ERROR,
          "reject invalid char username");
    check(auth_service_register(&db, "alice space", "Password123!", 12, "conn-1", 1000, &out_user) == AUTH_SERVICE_VALIDATION_ERROR,
          "reject space in username");

    /* Password quá ngắn (< 8) */
    check(auth_service_register(&db, "alice", "1234567", 7, "conn-1", 1000, &out_user) == AUTH_SERVICE_VALIDATION_ERROR,
          "reject short password");

    /* Password quá dài (> 128) */
    char long_pw[130];
    memset(long_pw, 'p', sizeof(long_pw));
    check(auth_service_register(&db, "alice", long_pw, 129, "conn-1", 1000, &out_user) == AUTH_SERVICE_VALIDATION_ERROR,
          "reject long password");

    /* Password chứa ký tự NUL ở giữa */
    char nul_pw[] = "pass\0word123";
    check(auth_service_register(&db, "alice", nul_pw, 11, "conn-1", 1000, &out_user) == AUTH_SERVICE_VALIDATION_ERROR,
          "reject embedded NUL in password");

    /* Tham số NULL */
    check(auth_service_register(NULL, "alice", "Password123!", 12, "conn-1", 1000, &out_user) == AUTH_SERVICE_INVALID_ARGUMENT,
          "reject null db");
    check(auth_service_register(&db, NULL, "Password123!", 12, "conn-1", 1000, &out_user) == AUTH_SERVICE_INVALID_ARGUMENT,
          "reject null username");
    check(auth_service_register(&db, "alice", NULL, 12, "conn-1", 1000, &out_user) == AUTH_SERVICE_INVALID_ARGUMENT,
          "reject null password");

    db_close(&db);
    printf("PASS\n");
}

static void test_auth_register_success_and_audit(void)
{
    printf("2. test_auth_register_success_and_audit: đăng ký thành công và ghi nhận audit log... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    UserRecord user = {0};
    const char *pw = "SecureP@ssw0rd2026!";
    size_t pw_len = strlen(pw);
    int64_t reg_time = 1700000000000LL;

    AuthServiceResult res = auth_service_register(&db, "Alice_Dev", pw, pw_len, "conn-42", reg_time, &user);
    check(res == AUTH_SERVICE_OK, "auth_service_register succeeds");
    check(user.user_id == 1, "first user id is 1");
    check(strcmp(user.username, "alice_dev") == 0, "username canonicalized to lowercase");

    /* Kiểm tra user trong DB */
    UserRecord found = {0};
    check(user_repo_find_by_username(&db, "alice_dev", &found) == USER_REPO_OK, "find user in repo");
    check(found.user_id == 1, "found id matches");
    check(password_verify(found.password_hash, pw, pw_len) == PASSWORD_OK, "verify hashed password matches");

    /* Kiểm tra audit log */
    int64_t log_count = 0;
    check(activity_repo_count(&db, &log_count) == ACTIVITY_REPO_OK, "count logs");
    check(log_count == 1, "exactly one audit log created");

    ActivityRecord log_rec = {0};
    check(activity_repo_find_by_id(&db, 1, &log_rec) == ACTIVITY_REPO_OK, "find audit log by id");
    check(log_rec.has_actor && log_rec.actor_user_id == 1, "actor is user 1");
    check(strcmp(log_rec.action, "auth.register") == 0, "action is auth.register");
    check(log_rec.outcome == ACTIVITY_OUTCOME_SUCCESS, "outcome is success");
    check(log_rec.level == ACTIVITY_LEVEL_INFO, "level is INFO");
    check(log_rec.target_type == ACTIVITY_TARGET_USER, "target_type is user");
    check(strcmp(log_rec.target_id, "1") == 0, "target_id is 1");
    check(strcmp(log_rec.connection_id, "conn-42") == 0, "connection_id is conn-42");

    db_close(&db);
    printf("PASS\n");
}

static void test_auth_register_username_taken(void)
{
    printf("3. test_auth_register_username_taken: từ chối username trùng lặp case-insensitive... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    UserRecord u1 = {0};
    check(auth_service_register(&db, "bob_builder", "Password123!", 12, "conn-1", 1000, &u1) == AUTH_SERVICE_OK,
          "first register succeeds");

    /* Trùng chính xác */
    UserRecord u2 = {0};
    check(auth_service_register(&db, "bob_builder", "OtherPassword456!", 17, "conn-2", 2000, &u2) == AUTH_SERVICE_USERNAME_TAKEN,
          "duplicate lowercase rejected");

    /* Trùng chữ hoa */
    check(auth_service_register(&db, "BOB_BUILDER", "OtherPassword456!", 17, "conn-2", 2000, &u2) == AUTH_SERVICE_USERNAME_TAKEN,
          "duplicate uppercase rejected");

    check(auth_service_register(&db, "Bob_Builder", "OtherPassword456!", 17, "conn-2", 2000, &u2) == AUTH_SERVICE_USERNAME_TAKEN,
          "duplicate mixed case rejected");

    /* Số lượng user trong DB vẫn là 1 */
    int64_t count = 0;
    check(user_repo_count(&db, &count) == USER_REPO_OK, "user count");
    check(count == 1, "only 1 user exists");

    /* Kiểm tra audit log: có 1 log success và 3 log failure USERNAME_TAKEN */
    int64_t log_count = 0;
    check(activity_repo_count(&db, &log_count) == ACTIVITY_REPO_OK, "log count");
    check(log_count == 4, "total 4 audit logs (1 success, 3 failures)");

    db_close(&db);
    printf("PASS\n");
}

static void open_test_socketpair(Connection *connection, int *peer_fd, Database *db)
{
    int sockets[2];
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sockets) == 0,
          "create nonblocking socketpair");
    check(connection_init(connection, sockets[0]) == BUFFER_OK, "init connection");
    connection_set_db(connection, db);
    *peer_fd = sockets[1];
}

static void send_raw_bytes(int fd, const void *data, size_t length)
{
    const unsigned char *bytes = data;
    size_t sent = 0;
    while (sent < length) {
        ssize_t res = send(fd, bytes + sent, length - sent, MSG_NOSIGNAL);
        check(res > 0, "send bytes into socketpair");
        sent += (size_t)res;
    }
}

static void test_auth_register_over_connection(void)
{
    printf("4. test_auth_register_over_connection: gửi nhận request auth.register qua socket TCP... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    Connection conn = {0};
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db);

    /* Chuẩn bị frame request auth.register */
    const char *req_json =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.register\",\"request_id\":\"1\","
        "\"data\":{\"username\":\"Charlie_Dev\",\"password\":\"SuperSecret2026!\"}}";

    ByteBuffer send_buf = {0};
    check(buffer_init(&send_buf, 256) == BUFFER_OK, "init send_buf");
    check(frame_encode(&send_buf, req_json, strlen(req_json)) == FRAME_OK, "encode register request");

    send_raw_bytes(peer_fd, send_buf.data, send_buf.length);
    buffer_destroy(&send_buf);

    /* Server đọc và xử lý frame */
    size_t processed = 0;
    ConnectionReceiveResult rc = connection_receive(&conn, &processed);
    check(rc == CONNECTION_RECEIVE_OK, "connection_receive succeeds");
    check(processed == 1, "processed 1 frame");

    /* Xả response về peer */
    check(connection_flush(&conn), "flush response");

    /* Peer đọc response frame */
    unsigned char resp_header[4];
    check(read(peer_fd, resp_header, 4) == 4, "read response 4-byte header");
    uint32_t resp_len = ((uint32_t)resp_header[0] << 24) |
                        ((uint32_t)resp_header[1] << 16) |
                        ((uint32_t)resp_header[2] << 8) |
                        (uint32_t)resp_header[3];
    check(resp_len > 0 && resp_len < 4096, "response length valid");

    char resp_body[4096];
    check(read(peer_fd, resp_body, resp_len) == (ssize_t)resp_len, "read response body");
    resp_body[resp_len] = '\0';

    /* Phân tích JSON response */
    cJSON *resp_json = cJSON_Parse(resp_body);
    check(resp_json != NULL, "parse response JSON");

    cJSON *v_item = cJSON_GetObjectItemCaseSensitive(resp_json, "v");
    check(cJSON_IsNumber(v_item) && v_item->valueint == 1, "response v is 1");

    cJSON *kind_item = cJSON_GetObjectItemCaseSensitive(resp_json, "kind");
    check(cJSON_IsString(kind_item) && strcmp(kind_item->valuestring, "response") == 0, "kind is response");

    cJSON *type_item = cJSON_GetObjectItemCaseSensitive(resp_json, "type");
    check(cJSON_IsString(type_item) && strcmp(type_item->valuestring, "auth.register") == 0, "type is auth.register");

    cJSON *req_id_item = cJSON_GetObjectItemCaseSensitive(resp_json, "request_id");
    check(cJSON_IsString(req_id_item) && strcmp(req_id_item->valuestring, "1") == 0, "request_id matches 1");

    cJSON *ok_item = cJSON_GetObjectItemCaseSensitive(resp_json, "ok");
    check(cJSON_IsTrue(ok_item), "ok is true");

    cJSON *data_item = cJSON_GetObjectItemCaseSensitive(resp_json, "data");
    check(cJSON_IsObject(data_item), "data is object");

    cJSON *user_item = cJSON_GetObjectItemCaseSensitive(data_item, "user");
    check(cJSON_IsObject(user_item), "data.user is object");

    cJSON *uid_item = cJSON_GetObjectItemCaseSensitive(user_item, "user_id");
    check(cJSON_IsString(uid_item) && strcmp(uid_item->valuestring, "1") == 0, "user_id is canonical string '1'");

    cJSON *uname_item = cJSON_GetObjectItemCaseSensitive(user_item, "username");
    check(cJSON_IsString(uname_item) && strcmp(uname_item->valuestring, "charlie_dev") == 0, "username canonicalized to 'charlie_dev'");

    cJSON_Delete(resp_json);
    close(peer_fd);
    connection_destroy(&conn);
    db_close(&db);
    printf("PASS\n");
}

static void test_auth_register_no_replay_cache(void)
{
    printf("5. test_auth_register_no_replay_cache: kiểm tra auth.register không lưu trong replay cache... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    Connection conn = {0};
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db);

    /* 1. Gửi request_id="1" đăng ký Dave */
    const char *req1 =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.register\",\"request_id\":\"1\","
        "\"data\":{\"username\":\"Dave_99\",\"password\":\"Password123!\"}}";
    ByteBuffer buf = {0};
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, req1, strlen(req1)) == FRAME_OK, "encode req1");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    size_t processed = 0;
    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive req1");
    check(connection_flush(&conn), "flush req1");

    /* Đọc response 1 */
    unsigned char hdr[4];
    check(read(peer_fd, hdr, 4) == 4, "read hdr 1");
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    char body[4096];
    check(read(peer_fd, body, len) == (ssize_t)len, "read body 1");

    /* Xác nhận cache FIFO của connection hoàn toàn rỗng đối với request_id 1 (không lưu thông tin mật khẩu) */
    const RequestCacheEntry *cached = NULL;
    CacheLookupResult lookup = request_cache_check(&conn.request_cache, conn.high_water_request_id, 1, "auth.register", "{}", &cached);
    check(lookup == CACHE_LOOKUP_EXPIRED, "request 1 is expired (not in cache)");

    /* 2. Gửi lại cùng request_id="1": router phải trả REQUEST_ID_EXPIRED, không đăng ký lại */
    check(buffer_init(&buf, 256) == BUFFER_OK, "init buf");
    check(frame_encode(&buf, req1, strlen(req1)) == FRAME_OK, "encode req1 again");
    send_raw_bytes(peer_fd, buf.data, buf.length);
    buffer_destroy(&buf);

    check(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK, "receive req1 retry");
    check(connection_flush(&conn), "flush req1 retry");

    check(read(peer_fd, hdr, 4) == 4, "read retry hdr");
    len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    check(read(peer_fd, body, len) == (ssize_t)len, "read retry body");
    body[len] = '\0';

    cJSON *retry_resp = cJSON_Parse(body);
    check(retry_resp != NULL, "parse retry response");
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(retry_resp, "ok");
    check(cJSON_IsFalse(ok), "retry ok is false");
    cJSON *err = cJSON_GetObjectItemCaseSensitive(retry_resp, "error");
    check(cJSON_IsObject(err), "error is object");
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "REQUEST_ID_EXPIRED") == 0, "error code is REQUEST_ID_EXPIRED");
    cJSON_Delete(retry_resp);

    close(peer_fd);
    connection_destroy(&conn);
    db_close(&db);
    printf("PASS\n");
}

static void test_auth_register_schema_errors(void)
{
    printf("6. test_auth_register_schema_errors: kiểm tra từ chối schema lạ, thiếu DB hoặc thừa key... ");

    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    Connection conn = {0};
    int peer_fd = -1;
    open_test_socketpair(&conn, &peer_fd, &db);

    /* 1. Request có field lạ "admin": true -> phải bị VALIDATION_ERROR */
    const char *extra_field_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.register\",\"request_id\":\"10\","
        "\"data\":{\"username\":\"hacker\",\"password\":\"Password123!\",\"admin\":true}}";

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
    check(resp != NULL, "parse resp");
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    check(err != NULL, "error exists");
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "VALIDATION_ERROR") == 0, "code is VALIDATION_ERROR");
    cJSON_Delete(resp);

    /* 2. Thử khi connection không có DB (db == NULL) -> trả STORAGE_ERROR */
    conn.db = NULL;
    const char *valid_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.register\",\"request_id\":\"11\","
        "\"data\":{\"username\":\"nobody\",\"password\":\"Password123!\"}}";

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
    check(resp != NULL, "parse resp");
    err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    check(err != NULL, "error exists");
    code = cJSON_GetObjectItemCaseSensitive(err, "code");
    check(cJSON_IsString(code) && strcmp(code->valuestring, "STORAGE_ERROR") == 0, "code is STORAGE_ERROR");
    cJSON_Delete(resp);

    close(peer_fd);
    connection_destroy(&conn);
    db_close(&db);
    printf("PASS\n");
}

int main(void)
{
    printf("=== Chạy kiểm thử Endpoint auth.register (Router Handler & Auth Service) ===\n");
    test_auth_register_validation();
    test_auth_register_success_and_audit();
    test_auth_register_username_taken();
    test_auth_register_over_connection();
    test_auth_register_no_replay_cache();
    test_auth_register_schema_errors();
    printf("=== Hoàn tất: 6/6 test cases của Endpoint auth.register thành công! ===\n");
    return 0;
}
