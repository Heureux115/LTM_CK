#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cjson/cJSON.h>
#include "server/core/request_cache.h"
#include "server/core/router.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/net/connection.h"
#include "server/repos/activity_repo.h"
#include "server/repos/friend_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/auth.h"
#include "server/services/friends.h"
#include "server/services/messages.h"
#include "server/services/password.h"
#include "shared/buffer.h"
#include "shared/frame.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#define TEST_DB_PATH "/tmp/test_chat_message_history.db"

static void setup_test_db(Database *db)
{
    unlink(TEST_DB_PATH);
    DbResult res = db_open(TEST_DB_PATH, db);
    assert(res == DB_OK);
}

static void teardown_test_db(Database *db)
{
    db_close(db);
    unlink(TEST_DB_PATH);
}

static int64_t register_user(Database *db, const char *username, const char *password)
{
    UserRecord u;
    AuthServiceResult res = auth_service_register(db, username, password, strlen(password),
                                                  "conn-setup", 1000, &u);
    assert(res == AUTH_SERVICE_OK);
    return u.user_id;
}

static void create_friendship(Database *db, int64_t u1, int64_t u2)
{
    assert(friend_repo_create_friendship(db, u1, u2, 1000) == FRIEND_REPO_OK);
}

static int64_t send_direct_message(Database *db, int64_t sender_id, int64_t recipient_id,
                                  const char *cid, const char *text, int64_t created_at)
{
    DirectMessageRecord msg = {0};
    MessageRepoResult res = message_repo_insert_direct(db, sender_id, recipient_id, cid, text, created_at, &msg);
    assert(res == MESSAGE_REPO_OK);
    return msg.message_id;
}

/* 1. Test unauthenticated: Chưa login bị chặn AUTH_REQUIRED */
static void test_message_history_unauthenticated(void)
{
    printf("1. test_message_history_unauthenticated: chưa đăng nhập bị chặn AUTH_REQUIRED... ");
    Database db;
    setup_test_db(&db);

    SessionManager sm = {0};
    session_manager_init(&sm);
    RequestCache cache = {0};
    request_cache_init(&cache);
    uint64_t hw = 0;

    ByteBuffer out = {0};
    buffer_init(&out, 1024);

    const char *raw_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"1\","
        "\"data\":{\"peer_user_id\":\"2\"}}";

    RouterResult r = router_handle_frame((const unsigned char *)raw_req, strlen(raw_req),
                                         &out, &cache, &hw, &db, &sm, "c1", 1);
    assert(r == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp != NULL);
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    assert(cJSON_IsFalse(ok));
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    assert(err != NULL);
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    assert(strcmp(code->valuestring, "AUTH_REQUIRED") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("PASS\n");
}

/* 2. Test validation: Vi phạm schema, thiếu peer_user_id, self-history, limit sai, after_id sai, trường lạ -> VALIDATION_ERROR */
static void test_message_history_validation(void)
{
    printf("2. test_message_history_validation: schema validation, self-history, limit, after_id, trường lạ... ");
    Database db;
    setup_test_db(&db);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    create_friendship(&db, alice_id, bob_id);

    SessionManager sm;
    session_manager_init(&sm);
    session_manager_bind(&sm, alice_id, "conn-alice", 1, 1000);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t hw = 0;

#define CHECK_HISTORY_VALIDATION_ERROR(json_str) \
    do { \
        ByteBuffer out = {0}; \
        buffer_init(&out, 1024); \
        RouterResult r = router_handle_frame((const unsigned char *)(json_str), strlen(json_str), \
                                             &out, &cache, &hw, &db, &sm, "conn-alice", 1); \
        assert(r == ROUTER_OK); \
        cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4); \
        assert(resp != NULL); \
        cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok"); \
        assert(cJSON_IsFalse(ok)); \
        cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error"); \
        assert(err != NULL); \
        cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code"); \
        assert(strcmp(code->valuestring, "VALIDATION_ERROR") == 0); \
        cJSON_Delete(resp); \
        buffer_destroy(&out); \
    } while (0)

    /* Thiếu peer_user_id */
    CHECK_HISTORY_VALIDATION_ERROR(
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"101\",\"data\":{}}");

    /* Self-history: alice truy vấn lịch sử với chính alice */
    CHECK_HISTORY_VALIDATION_ERROR(
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"102\",\"data\":{\"peer_user_id\":\"1\"}}");

    /* peer_user_id âm */
    CHECK_HISTORY_VALIDATION_ERROR(
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"103\",\"data\":{\"peer_user_id\":\"-5\"}}");

    /* peer_user_id không phải số */
    CHECK_HISTORY_VALIDATION_ERROR(
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"104\",\"data\":{\"peer_user_id\":\"abc\"}}");

    /* after_id âm */
    CHECK_HISTORY_VALIDATION_ERROR(
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"105\",\"data\":{\"peer_user_id\":\"2\",\"after_id\":\"-1\"}}");

    /* limit bằng 0 */
    CHECK_HISTORY_VALIDATION_ERROR(
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"106\",\"data\":{\"peer_user_id\":\"2\",\"limit\":0}}");

    /* limit vượt 32 */
    CHECK_HISTORY_VALIDATION_ERROR(
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"107\",\"data\":{\"peer_user_id\":\"2\",\"limit\":33}}");

    /* Thừa trường lạ */
    CHECK_HISTORY_VALIDATION_ERROR(
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"108\",\"data\":{\"peer_user_id\":\"2\",\"extra\":\"evil\"}}");

#undef CHECK_HISTORY_VALIDATION_ERROR

    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("PASS\n");
}

/* 3. Test not found: peer_user_id không tồn tại -> NOT_FOUND */
static void test_message_history_not_found(void)
{
    printf("3. test_message_history_not_found: peer_user_id không tồn tại -> NOT_FOUND... ");
    Database db;
    setup_test_db(&db);

    int64_t alice_id = register_user(&db, "alice", "Password123");

    SessionManager sm;
    session_manager_init(&sm);
    session_manager_bind(&sm, alice_id, "conn-alice", 1, 1000);

    RequestCache cache = {0};
    request_cache_init(&cache);
    uint64_t hw = 0;

    ByteBuffer out = {0};
    buffer_init(&out, 1024);

    const char *raw_req =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"1\","
        "\"data\":{\"peer_user_id\":\"999\"}}";

    RouterResult r = router_handle_frame((const unsigned char *)raw_req, strlen(raw_req),
                                         &out, &cache, &hw, &db, &sm, "conn-alice", 1);
    assert(r == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp != NULL);
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    assert(cJSON_IsFalse(ok));
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    assert(err != NULL);
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    assert(strcmp(code->valuestring, "NOT_FOUND") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("PASS\n");
}

/* 4. Test stranger forbidden: Người lạ (Carol) chưa từng kết bạn và không có tin nhắn -> FORBIDDEN */
static void test_message_history_stranger_forbidden(void)
{
    printf("4. test_message_history_stranger_forbidden: người lạ chưa từng kết bạn -> FORBIDDEN... ");
    Database db;
    setup_test_db(&db);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t carol_id = register_user(&db, "carol", "Password123");

    SessionManager sm;
    session_manager_init(&sm);
    session_manager_bind(&sm, alice_id, "conn-alice", 1, 1000);

    RequestCache cache = {0};
    request_cache_init(&cache);
    uint64_t hw = 0;

    ByteBuffer out = {0};
    buffer_init(&out, 1024);

    char raw_req[256];
    snprintf(raw_req, sizeof(raw_req),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"1\","
             "\"data\":{\"peer_user_id\":\"%lld\"}}", (long long)carol_id);

    RouterResult r = router_handle_frame((const unsigned char *)raw_req, strlen(raw_req),
                                         &out, &cache, &hw, &db, &sm, "conn-alice", 1);
    assert(r == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp != NULL);
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    assert(cJSON_IsFalse(ok));
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    assert(err != NULL);
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    assert(strcmp(code->valuestring, "FORBIDDEN") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("PASS\n");
}

/* 5. Test empty between friends: Bạn bè mới kết bạn chưa có tin nhắn nào -> items: [], has_more: false, next_after_id: null */
static void test_message_history_empty_between_friends(void)
{
    printf("5. test_message_history_empty_between_friends: bạn bè chưa nhắn tin -> items rỗng... ");
    Database db;
    setup_test_db(&db);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    create_friendship(&db, alice_id, bob_id);

    SessionManager sm;
    session_manager_init(&sm);
    session_manager_bind(&sm, alice_id, "conn-alice", 1, 1000);

    RequestCache cache = {0};
    request_cache_init(&cache);
    uint64_t hw = 0;

    ByteBuffer out = {0};
    buffer_init(&out, 1024);

    char raw_req[256];
    snprintf(raw_req, sizeof(raw_req),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"1\","
             "\"data\":{\"peer_user_id\":\"%lld\"}}", (long long)bob_id);

    RouterResult r = router_handle_frame((const unsigned char *)raw_req, strlen(raw_req),
                                         &out, &cache, &hw, &db, &sm, "conn-alice", 1);
    assert(r == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp != NULL);
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    assert(cJSON_IsTrue(ok));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);

    cJSON *items = cJSON_GetObjectItemCaseSensitive(data, "items");
    assert(items != NULL && cJSON_IsArray(items));
    assert(cJSON_GetArraySize(items) == 0);

    cJSON *has_more = cJSON_GetObjectItemCaseSensitive(data, "has_more");
    assert(has_more != NULL && cJSON_IsFalse(has_more));

    cJSON *next_after_id = cJSON_GetObjectItemCaseSensitive(data, "next_after_id");
    assert(next_after_id != NULL && cJSON_IsNull(next_after_id));

    cJSON_Delete(resp);
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("PASS\n");
}

/* 6. Test bidirectional and pagination: Hiển thị 2 chiều theo thứ tự message_id ASC, phân trang con trỏ */
static void test_message_history_bidirectional_and_pagination(void)
{
    printf("6. test_message_history_bidirectional_and_pagination: lịch sử 2 chiều & phân trang cursor... ");
    Database db;
    setup_test_db(&db);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    create_friendship(&db, alice_id, bob_id);

    /* Chèn 3 tin nhắn đan xen giữa Alice và Bob */
    int64_t m1 = send_direct_message(&db, alice_id, bob_id, "11111111111111111111111111111111", "Hello Bob", 1000);
    int64_t m2 = send_direct_message(&db, bob_id, alice_id, "22222222222222222222222222222222", "Hi Alice", 1010);
    int64_t m3 = send_direct_message(&db, alice_id, bob_id, "33333333333333333333333333333333", "How are you?", 1020);
    assert(m1 < m2 && m2 < m3);

    SessionManager sm;
    session_manager_init(&sm);
    session_manager_bind(&sm, alice_id, "conn-alice", 1, 1000);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t hw = 0;

    /* Trang 1: limit = 2 */
    ByteBuffer out1 = {0};
    buffer_init(&out1, 2048);
    char raw_req1[256];
    snprintf(raw_req1, sizeof(raw_req1),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"1\","
             "\"data\":{\"peer_user_id\":\"%lld\",\"limit\":2}}", (long long)bob_id);

    RouterResult r1 = router_handle_frame((const unsigned char *)raw_req1, strlen(raw_req1),
                                          &out1, &cache, &hw, &db, &sm, "conn-alice", 1);
    assert(r1 == ROUTER_OK);

    cJSON *resp1 = cJSON_ParseWithLength((const char *)out1.data + 4, out1.length - 4);
    assert(resp1 != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    cJSON *data1 = cJSON_GetObjectItemCaseSensitive(resp1, "data");
    cJSON *items1 = cJSON_GetObjectItemCaseSensitive(data1, "items");
    assert(cJSON_GetArraySize(items1) == 2);

    /* Kiểm tra tin 1 */
    cJSON *item0 = cJSON_GetArrayItem(items1, 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item0, "text")->valuestring, "Hello Bob") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item0, "sender_username")->valuestring, "alice") == 0);

    /* Kiểm tra tin 2 */
    cJSON *item1 = cJSON_GetArrayItem(items1, 1);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item1, "text")->valuestring, "Hi Alice") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item1, "sender_username")->valuestring, "bob") == 0);

    /* Kiểm tra has_more = true và next_after_id = m2 */
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data1, "has_more")));
    cJSON *next_after_id1 = cJSON_GetObjectItemCaseSensitive(data1, "next_after_id");
    assert(next_after_id1 != NULL && cJSON_IsString(next_after_id1));
    char expected_cursor[32];
    snprintf(expected_cursor, sizeof(expected_cursor), "%lld", (long long)m2);
    assert(strcmp(next_after_id1->valuestring, expected_cursor) == 0);

    cJSON_Delete(resp1);
    buffer_destroy(&out1);

    /* Trang 2: after_id = m2, limit = 2 */
    ByteBuffer out2 = {0};
    buffer_init(&out2, 2048);
    char raw_req2[256];
    snprintf(raw_req2, sizeof(raw_req2),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"2\","
             "\"data\":{\"peer_user_id\":\"%lld\",\"after_id\":\"%s\",\"limit\":2}}",
             (long long)bob_id, expected_cursor);

    RouterResult r2 = router_handle_frame((const unsigned char *)raw_req2, strlen(raw_req2),
                                          &out2, &cache, &hw, &db, &sm, "conn-alice", 1);
    assert(r2 == ROUTER_OK);

    cJSON *resp2 = cJSON_ParseWithLength((const char *)out2.data + 4, out2.length - 4);
    assert(resp2 != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp2, "ok")));
    cJSON *data2 = cJSON_GetObjectItemCaseSensitive(resp2, "data");
    cJSON *items2 = cJSON_GetObjectItemCaseSensitive(data2, "items");
    assert(cJSON_GetArraySize(items2) == 1);

    /* Kiểm tra tin 3 */
    cJSON *item2 = cJSON_GetArrayItem(items2, 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item2, "text")->valuestring, "How are you?") == 0);

    /* has_more = false, next_after_id = null */
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(data2, "has_more")));
    assert(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(data2, "next_after_id")));

    cJSON_Delete(resp2);
    buffer_destroy(&out2);

    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("PASS\n");
}

/* 7. Test unfriended preserves history: Hủy kết bạn (friend.remove) nhưng vẫn đọc được lịch sử tin nhắn cũ */
static void test_message_history_unfriended_preserves_history(void)
{
    printf("7. test_message_history_unfriended_preserves_history: unfriend vẫn bảo toàn lịch sử... ");
    Database db;
    setup_test_db(&db);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    create_friendship(&db, alice_id, bob_id);

    /* Gửi tin nhắn khi còn là bạn */
    send_direct_message(&db, alice_id, bob_id, "44444444444444444444444444444444", "Old message before unfriend", 1000);

    /* Hủy kết bạn */
    assert(friend_repo_remove_friendship(&db, alice_id, bob_id) == FRIEND_REPO_OK);

    /* Kiểm tra Alice truy vấn lịch sử với Bob: vẫn thành công */
    SessionManager sm;
    session_manager_init(&sm);
    session_manager_bind(&sm, alice_id, "conn-alice", 1, 1000);

    RequestCache cache = {0};
    request_cache_init(&cache);
    uint64_t hw = 0;

    ByteBuffer out = {0};
    buffer_init(&out, 2048);

    char raw_req[256];
    snprintf(raw_req, sizeof(raw_req),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"1\","
             "\"data\":{\"peer_user_id\":\"%lld\"}}", (long long)bob_id);

    RouterResult r = router_handle_frame((const unsigned char *)raw_req, strlen(raw_req),
                                         &out, &cache, &hw, &db, &sm, "conn-alice", 1);
    assert(r == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    cJSON *items = cJSON_GetObjectItemCaseSensitive(data, "items");
    assert(cJSON_GetArraySize(items) == 1);
    cJSON *it = cJSON_GetArrayItem(items, 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(it, "text")->valuestring, "Old message before unfriend") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("PASS\n");
}

/* 8. Test over socket: Gửi nhận binary frame qua socketpair TCP */
static void test_message_history_over_socket(void)
{
    printf("8. test_message_history_over_socket: luồng TCP socket gửi nhận binary frame... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    create_friendship(&db, alice_id, bob_id);
    send_direct_message(&db, alice_id, bob_id, "55555555555555555555555555555555", "Socket test message", 1000);

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    Connection conn = {0};
    assert(connection_init(&conn, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &session_mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&session_mgr, alice_id, conn_id, conn.generation, 1000) == SESSION_OK);

    /* Alice gửi binary frame direct.history qua sockets[1] */
    char raw_req[256];
    snprintf(raw_req, sizeof(raw_req),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.history\",\"request_id\":\"1\","
             "\"data\":{\"peer_user_id\":\"%lld\"}}", (long long)bob_id);

    ByteBuffer send_buf = {0};
    buffer_init(&send_buf, 512);
    assert(frame_encode(&send_buf, raw_req, strlen(raw_req)) == FRAME_OK);

    ssize_t sent = write(sockets[1], send_buf.data, send_buf.length);
    assert(sent == (ssize_t)send_buf.length);
    buffer_destroy(&send_buf);

    /* Server đọc và xử lý frame */
    size_t frames = 0;
    ConnectionReceiveResult recv_res = connection_receive(&conn, &frames);
    assert(recv_res == CONNECTION_RECEIVE_OK);
    assert(frames == 1);

    /* Server flush response vào socket */
    assert(connection_flush(&conn));

    /* Client đọc binary frame response từ sockets[1] */
    unsigned char recv_raw[1024];
    ssize_t read_bytes = read(sockets[1], recv_raw, sizeof(recv_raw));
    assert(read_bytes > 4);

    /* Kiểm tra length prefix */
    uint32_t body_len = ((uint32_t)recv_raw[0] << 24) |
                        ((uint32_t)recv_raw[1] << 16) |
                        ((uint32_t)recv_raw[2] << 8) |
                        (uint32_t)recv_raw[3];
    assert(body_len == (uint32_t)(read_bytes - 4));

    cJSON *resp = cJSON_ParseWithLength((const char *)recv_raw + 4, body_len);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);
    cJSON *items = cJSON_GetObjectItemCaseSensitive(data, "items");
    assert(cJSON_GetArraySize(items) == 1);
    cJSON *it0 = cJSON_GetArrayItem(items, 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(it0, "text")->valuestring, "Socket test message") == 0);

    cJSON_Delete(resp);
    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    printf("PASS\n");
}

int main(void)
{
    printf("=== Chạy kiểm thử Endpoint direct.history (Router Handler & Message History Service) ===\n");
    test_message_history_unauthenticated();
    test_message_history_validation();
    test_message_history_not_found();
    test_message_history_stranger_forbidden();
    test_message_history_empty_between_friends();
    test_message_history_bidirectional_and_pagination();
    test_message_history_unfriended_preserves_history();
    test_message_history_over_socket();
    printf("=== Hoàn tất: 8/8 test cases của Endpoint direct.history thành công! ===\n");
    return EXIT_SUCCESS;
}
