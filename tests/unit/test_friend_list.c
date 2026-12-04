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
#include "server/repos/user_repo.h"
#include "server/services/auth.h"
#include "server/services/friends.h"
#include "server/services/password.h"
#include "shared/buffer.h"
#include "shared/frame.h"
#include "shared/protocol.h"

#define TEST_DB_PATH "/tmp/test_chat_friend_list.db"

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

static int64_t create_user(Database *db, const char *username)
{
    int64_t user_id = 0;
    UserRepoResult ures = user_repo_create(db, username, "$argon2id$testhash", 1000, &user_id);
    assert(ures == USER_REPO_OK);
    return user_id;
}

static void bind_user_session(SessionManager *session_mgr, int64_t user_id,
                              const char *conn_id, uint64_t conn_gen)
{
    SessionResult bound = session_manager_bind(session_mgr, user_id, conn_id, conn_gen, 1000);
    assert(bound == SESSION_OK);
}

/* 1. test_friend_list_unauthenticated: Chưa đăng nhập bị chặn với AUTH_REQUIRED */
static void test_friend_list_unauthenticated(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache;
    request_cache_init(&cache);
    uint64_t req_id_seq = 0;

    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);

    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"1\",\"data\":{}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)payload, strlen(payload),
        &out, &cache, &req_id_seq, &db, &session_mgr, "conn-unauth", 1);

    assert(res == ROUTER_OK);
    assert(out.length > 4);

    cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp != NULL);
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    assert(cJSON_IsFalse(ok));
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    assert(err != NULL);
    cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
    assert(code != NULL && strcmp(code->valuestring, "AUTH_REQUIRED") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("1. test_friend_list_unauthenticated: chưa đăng nhập bị chặn... PASS\n");
}

/* 2. test_friend_list_validation: Kiểm tra các vi phạm schema request */
static void test_friend_list_validation(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache;
    request_cache_init(&cache);
    uint64_t req_id_seq = 0;

    int64_t alice_id = create_user(&db, "alice");
    bind_user_session(&session_mgr, alice_id, "conn-alice", 1);

    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);

    const char *invalid_payloads[] = {
        /* data có trường lạ ngoài spec */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"1\",\"data\":{\"unknown\":\"val\"}}",
        /* limit = 0 (phải từ 1..32) */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"2\",\"data\":{\"limit\":0}}",
        /* limit < 0 */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"3\",\"data\":{\"limit\":-5}}",
        /* limit > 32 */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"4\",\"data\":{\"limit\":33}}",
        /* limit là số thực không nguyên */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"5\",\"data\":{\"limit\":10.5}}",
        /* limit là chuỗi */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"6\",\"data\":{\"limit\":\"10\"}}",
        /* after_id < 0 */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"7\",\"data\":{\"after_id\":-1}}",
        /* after_id chuỗi không phải số */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"8\",\"data\":{\"after_id\":\"abc\"}}",
        /* after_id chuỗi âm */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"9\",\"data\":{\"after_id\":\"-5\"}}"
    };

    size_t n_cases = sizeof(invalid_payloads) / sizeof(invalid_payloads[0]);
    for (size_t i = 0; i < n_cases; i++) {
        out.length = 0;
        RouterResult res = router_handle_frame(
            (const unsigned char *)invalid_payloads[i], strlen(invalid_payloads[i]),
            &out, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
        assert(res == ROUTER_OK);
        assert(out.length > 4);

        cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
        assert(resp != NULL);
        cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
        assert(cJSON_IsFalse(ok));
        cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
        assert(err != NULL);
        cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
        assert(code != NULL && strcmp(code->valuestring, "VALIDATION_ERROR") == 0);
        cJSON_Delete(resp);
    }

    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("2. test_friend_list_validation: kiểm tra từ chối vi phạm schema... PASS\n");
}

/* 3. test_friend_list_empty: Người dùng chưa có bạn bè, danh sách rỗng */
static void test_friend_list_empty(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache;
    request_cache_init(&cache);
    uint64_t req_id_seq = 0;

    int64_t alice_id = create_user(&db, "alice");
    bind_user_session(&session_mgr, alice_id, "conn-alice", 1);

    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);

    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"1\",\"data\":{}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)payload, strlen(payload),
        &out, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);
    assert(out.length > 4);

    cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp != NULL);
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    assert(cJSON_IsTrue(ok));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);

    cJSON *items = cJSON_GetObjectItemCaseSensitive(data, "items");
    assert(items != NULL && cJSON_IsArray(items));
    assert(cJSON_GetArraySize(items) == 0);

    cJSON *friends = cJSON_GetObjectItemCaseSensitive(data, "friends");
    assert(friends != NULL && cJSON_IsArray(friends));
    assert(cJSON_GetArraySize(friends) == 0);

    cJSON *has_more = cJSON_GetObjectItemCaseSensitive(data, "has_more");
    assert(has_more != NULL && cJSON_IsFalse(has_more));

    cJSON *next_after_id = cJSON_GetObjectItemCaseSensitive(data, "next_after_id");
    assert(next_after_id != NULL && cJSON_IsNull(next_after_id));

    cJSON_Delete(resp);
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("3. test_friend_list_empty: danh sách bạn bè rỗng... PASS\n");
}

/* 4. test_friend_list_single_and_presence_snapshot: Kiểm tra snapshot online/offline thời gian thực */
static void test_friend_list_single_and_presence_snapshot(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache;
    request_cache_init(&cache);
    uint64_t req_id_seq = 0;

    int64_t alice_id = create_user(&db, "alice");
    int64_t bob_id = create_user(&db, "bob");
    int64_t charlie_id = create_user(&db, "charlie");

    /* Alice là bạn bè với Bob và Charlie */
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, charlie_id, 1005) == FRIEND_REPO_OK);

    /* Alice và Bob online, Charlie offline */
    bind_user_session(&session_mgr, alice_id, "conn-alice", 1);
    bind_user_session(&session_mgr, bob_id, "conn-bob", 1);

    ByteBuffer out = {0};
    assert(buffer_init(&out, 2048) == BUFFER_OK);

    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"1\",\"data\":{}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)payload, strlen(payload),
        &out, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);
    assert(out.length > 4);

    cJSON *resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);

    cJSON *items = cJSON_GetObjectItemCaseSensitive(data, "items");
    assert(items != NULL && cJSON_IsArray(items));
    assert(cJSON_GetArraySize(items) == 2);

    /* Kiểm tra Bob online: true, Charlie online: false */
    bool found_bob = false;
    bool found_charlie = false;
    for (int i = 0; i < 2; i++) {
        cJSON *item = cJSON_GetArrayItem(items, i);
        cJSON *uid = cJSON_GetObjectItemCaseSensitive(item, "user_id");
        cJSON *uname = cJSON_GetObjectItemCaseSensitive(item, "username");
        cJSON *online = cJSON_GetObjectItemCaseSensitive(item, "online");

        assert(uid != NULL && uname != NULL && online != NULL);
        if (strcmp(uname->valuestring, "bob") == 0) {
            found_bob = true;
            char bob_id_str[32];
            snprintf(bob_id_str, sizeof(bob_id_str), "%lld", (long long)bob_id);
            assert(strcmp(uid->valuestring, bob_id_str) == 0);
            assert(cJSON_IsTrue(online));
        } else if (strcmp(uname->valuestring, "charlie") == 0) {
            found_charlie = true;
            char charlie_id_str[32];
            snprintf(charlie_id_str, sizeof(charlie_id_str), "%lld", (long long)charlie_id);
            assert(strcmp(uid->valuestring, charlie_id_str) == 0);
            assert(cJSON_IsFalse(online));
        }
    }
    assert(found_bob && found_charlie);

    cJSON_Delete(resp);
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("4. test_friend_list_single_and_presence_snapshot: snapshot online/offline chính xác... PASS\n");
}

/* 5. test_friend_list_pagination_cursor: Phân trang con trỏ after_id và giới hạn limit */
static void test_friend_list_pagination_cursor(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache;
    request_cache_init(&cache);
    uint64_t req_id_seq = 0;

    int64_t alice_id = create_user(&db, "alice");
    bind_user_session(&session_mgr, alice_id, "conn-alice", 1);

    /* Tạo 5 bạn bè u1..u5 */
    int64_t friends_ids[5];
    char name[32];
    for (int i = 0; i < 5; i++) {
        snprintf(name, sizeof(name), "user_%02d", i + 1);
        friends_ids[i] = create_user(&db, name);
        assert(friend_repo_create_friendship(&db, alice_id, friends_ids[i], 1000 + i) == FRIEND_REPO_OK);
    }

    ByteBuffer out = {0};
    assert(buffer_init(&out, 2048) == BUFFER_OK);

    /* Trang 1: limit = 2 -> trả 2 phần tử đầu, has_more = true */
    const char *p1 = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"1\",\"data\":{\"limit\":2}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)p1, strlen(p1),
        &out, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    cJSON *resp1 = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp1 != NULL);
    cJSON *data1 = cJSON_GetObjectItemCaseSensitive(resp1, "data");
    cJSON *items1 = cJSON_GetObjectItemCaseSensitive(data1, "items");
    assert(cJSON_GetArraySize(items1) == 2);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data1, "has_more")));
    cJSON *next_after1 = cJSON_GetObjectItemCaseSensitive(data1, "next_after_id");
    assert(next_after1 != NULL && cJSON_IsString(next_after1));
    char cursor1[32];
    snprintf(cursor1, sizeof(cursor1), "%s", next_after1->valuestring);
    cJSON_Delete(resp1);

    /* Trang 2: after_id = cursor1, limit = 2 -> trả 2 phần tử tiếp theo, has_more = true */
    char p2[256];
    snprintf(p2, sizeof(p2), "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"2\",\"data\":{\"limit\":2,\"after_id\":\"%s\"}}", cursor1);
    out.length = 0;
    res = router_handle_frame(
        (const unsigned char *)p2, strlen(p2),
        &out, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    cJSON *resp2 = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp2 != NULL);
    cJSON *data2 = cJSON_GetObjectItemCaseSensitive(resp2, "data");
    cJSON *items2 = cJSON_GetObjectItemCaseSensitive(data2, "items");
    assert(cJSON_GetArraySize(items2) == 2);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data2, "has_more")));
    cJSON *next_after2 = cJSON_GetObjectItemCaseSensitive(data2, "next_after_id");
    assert(next_after2 != NULL && cJSON_IsString(next_after2));
    char cursor2[32];
    snprintf(cursor2, sizeof(cursor2), "%s", next_after2->valuestring);
    cJSON_Delete(resp2);

    /* Trang 3: after_id = cursor2, limit = 2 -> trả 1 phần tử cuối cùng, has_more = false, next_after_id = null */
    char p3[256];
    snprintf(p3, sizeof(p3), "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"3\",\"data\":{\"limit\":2,\"after_id\":\"%s\"}}", cursor2);
    out.length = 0;
    res = router_handle_frame(
        (const unsigned char *)p3, strlen(p3),
        &out, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    cJSON *resp3 = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(resp3 != NULL);
    cJSON *data3 = cJSON_GetObjectItemCaseSensitive(resp3, "data");
    cJSON *items3 = cJSON_GetObjectItemCaseSensitive(data3, "items");
    assert(cJSON_GetArraySize(items3) == 1);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(data3, "has_more")));
    cJSON *next_after3 = cJSON_GetObjectItemCaseSensitive(data3, "next_after_id");
    assert(next_after3 != NULL && cJSON_IsNull(next_after3));
    cJSON_Delete(resp3);

    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("5. test_friend_list_pagination_cursor: phân trang con trỏ after_id... PASS\n");
}

/* 6. test_friend_list_excludes_removed_friends: Loại trừ bạn bè đã bị hủy */
static void test_friend_list_excludes_removed_friends(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache;
    request_cache_init(&cache);
    uint64_t req_id_seq = 0;

    int64_t alice_id = create_user(&db, "alice");
    int64_t bob_id = create_user(&db, "bob");
    bind_user_session(&session_mgr, alice_id, "conn-alice", 1);

    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);

    /* Trước khi hủy: có 1 bạn bè */
    const char *p1 = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"1\",\"data\":{}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)p1, strlen(p1),
        &out, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);
    cJSON *r1 = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r1, "data"), "items")) == 1);
    cJSON_Delete(r1);

    /* Hủy quan hệ bạn bè */
    assert(friend_repo_remove_friendship(&db, alice_id, bob_id) == FRIEND_REPO_OK);

    /* Sau khi hủy: danh sách rỗng */
    out.length = 0;
    const char *p2 = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"2\",\"data\":{}}";
    res = router_handle_frame(
        (const unsigned char *)p2, strlen(p2),
        &out, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);
    cJSON *r2 = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(r2, "data"), "items")) == 0);
    cJSON_Delete(r2);

    buffer_destroy(&out);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("6. test_friend_list_excludes_removed_friends: loại trừ bạn bè đã hủy... PASS\n");
}

/* 7. test_friend_list_replay_cache: Kiểm tra idempotency / replay cache cho cùng request ID */
static void test_friend_list_replay_cache(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache;
    request_cache_init(&cache);
    uint64_t req_id_seq = 0;

    int64_t alice_id = create_user(&db, "alice");
    int64_t bob_id = create_user(&db, "bob");
    bind_user_session(&session_mgr, alice_id, "conn-alice", 1);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    ByteBuffer out1 = {0};
    ByteBuffer out2 = {0};
    assert(buffer_init(&out1, 1024) == BUFFER_OK);
    assert(buffer_init(&out2, 1024) == BUFFER_OK);

    const char *p = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"10\",\"data\":{}}";

    /* Lần 1: thực thi bình thường */
    RouterResult res1 = router_handle_frame(
        (const unsigned char *)p, strlen(p),
        &out1, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res1 == ROUTER_OK);

    /* Lần 2: gửi cùng payload và request_id trên cùng kết nối */
    RouterResult res2 = router_handle_frame(
        (const unsigned char *)p, strlen(p),
        &out2, &cache, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res2 == ROUTER_OK);

    /* Response phải giống hệt nhau byte-by-byte */
    assert(out1.length == out2.length);
    assert(memcmp(out1.data, out2.data, out1.length) == 0);

    buffer_destroy(&out1);
    buffer_destroy(&out2);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    printf("7. test_friend_list_replay_cache: replay cache phản hồi kết quả cũ... PASS\n");
}

/* 8. test_friend_list_over_socket: Luồng TCP socket gửi nhận frame thực tế */
static void test_friend_list_over_socket(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = create_user(&db, "alice");
    int64_t bob_id = create_user(&db, "bob");
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    Connection conn = {0};
    assert(connection_init(&conn, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &session_mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&session_mgr, alice_id, conn_id, conn.generation, 1000) == SESSION_OK);
    bind_user_session(&session_mgr, bob_id, "conn-bob", 1);

    ByteBuffer client_send = {0};
    assert(buffer_init(&client_send, 256) == BUFFER_OK);
    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.list\",\"request_id\":\"1\",\"data\":{}}";
    assert(frame_encode(&client_send, payload, strlen(payload)) == FRAME_OK);

    /* Gửi frame từ client sang server qua socket */
    ssize_t sent = write(sockets[1], client_send.data, client_send.length);
    assert(sent == (ssize_t)client_send.length);
    buffer_destroy(&client_send);

    /* Server đọc và xử lý */
    size_t frames = 0;
    ConnectionReceiveResult recv_res = connection_receive(&conn, &frames);
    assert(recv_res == CONNECTION_RECEIVE_OK);
    assert(frames == 1);

    /* Server flush response */
    assert(connection_flush(&conn));

    /* Client đọc phản hồi từ socket */
    unsigned char recv_buf[1024];
    ssize_t n_read = read(sockets[1], recv_buf, sizeof(recv_buf));
    assert(n_read >= 4);

    uint32_t resp_len = ((uint32_t)recv_buf[0] << 24) |
                        ((uint32_t)recv_buf[1] << 16) |
                        ((uint32_t)recv_buf[2] << 8) |
                        (uint32_t)recv_buf[3];
    assert(resp_len == (uint32_t)(n_read - 4));

    cJSON *resp_json = cJSON_ParseWithLength((const char *)recv_buf + 4, resp_len);
    assert(resp_json != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp_json, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp_json, "data");
    assert(data != NULL);
    cJSON *items = cJSON_GetObjectItemCaseSensitive(data, "items");
    assert(items != NULL && cJSON_GetArraySize(items) == 1);
    cJSON *friend0 = cJSON_GetArrayItem(items, 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(friend0, "username")->valuestring, "bob") == 0);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(friend0, "online")));

    cJSON_Delete(resp_json);
    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    printf("8. test_friend_list_over_socket: luồng socket TCP gửi nhận frame... PASS\n");
}

int main(void)
{
    printf("=== Chạy kiểm thử Endpoint friend.list (Router Handler & Friend Service) ===\n");
    test_friend_list_unauthenticated();
    test_friend_list_validation();
    test_friend_list_empty();
    test_friend_list_single_and_presence_snapshot();
    test_friend_list_pagination_cursor();
    test_friend_list_excludes_removed_friends();
    test_friend_list_replay_cache();
    test_friend_list_over_socket();
    printf("=== Hoàn tất: 8/8 test cases của Endpoint friend.list thành công! ===\n");
    return 0;
}
