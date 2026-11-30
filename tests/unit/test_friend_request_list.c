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

#define TEST_DB_PATH "/tmp/test_chat_friend_request_list.db"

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

static int64_t create_and_login_user(Database *db, SessionManager *session_mgr,
                                     const char *username, const char *conn_id, uint64_t conn_gen)
{
    int64_t user_id = 0;
    UserRepoResult ures = user_repo_create(db, username, "$argon2id$testhash", 1000, &user_id);
    assert(ures == USER_REPO_OK);
    SessionResult bound = session_manager_bind(session_mgr, user_id, conn_id, conn_gen, 1000);
    assert(bound == SESSION_OK);
    return user_id;
}

/* 1. test_friend_request_list_unauthenticated: Chưa đăng nhập bị chặn với AUTH_REQUIRED */
static void test_friend_request_list_unauthenticated(void)
{
    printf("1. test_friend_request_list_unauthenticated: chưa đăng nhập bị chặn... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req_json = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"1\",\"data\":{\"direction\":\"incoming\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-1", 1);
    assert(res == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL);
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    assert(cJSON_IsFalse(ok));
    cJSON *error = cJSON_GetObjectItemCaseSensitive(resp, "error");
    assert(error != NULL);
    cJSON *code = cJSON_GetObjectItemCaseSensitive(error, "code");
    assert(code != NULL && strcmp(code->valuestring, "AUTH_REQUIRED") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 2. test_friend_request_list_validation: Kiểm tra từ chối schema lỗi */
static void test_friend_request_list_validation(void)
{
    printf("2. test_friend_request_list_validation: kiểm tra từ chối vi phạm schema... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    int64_t alice_id = create_and_login_user(&db, &session_mgr, "alice", "conn-alice", 1);
    (void)alice_id;

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    const char *invalid_payloads[] = {
        /* Thiếu direction */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"10\",\"data\":{}}",
        /* Direction không hợp lệ */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"11\",\"data\":{\"direction\":\"both\"}}",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"12\",\"data\":{\"direction\":123}}",
        /* Limit sai miền giá trị */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"13\",\"data\":{\"direction\":\"incoming\",\"limit\":0}}",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"14\",\"data\":{\"direction\":\"incoming\",\"limit\":33}}",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"15\",\"data\":{\"direction\":\"incoming\",\"limit\":\"10\"}}",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"16\",\"data\":{\"direction\":\"incoming\",\"limit\":10.5}}",
        /* after_id sai format */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"17\",\"data\":{\"direction\":\"incoming\",\"after_id\":-1}}",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"18\",\"data\":{\"direction\":\"incoming\",\"after_id\":\"abc\"}}",
        /* Thừa field lạ */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"19\",\"data\":{\"direction\":\"incoming\",\"extra\":\"key\"}}"
    };

    size_t num_tests = sizeof(invalid_payloads) / sizeof(invalid_payloads[0]);
    for (size_t i = 0; i < num_tests; i++) {
        ByteBuffer output = {0};
        buffer_init(&output, 4096);
        RouterResult res = router_handle_frame((const unsigned char *)invalid_payloads[i],
                                               strlen(invalid_payloads[i]),
                                               &output, &cache, &high_water,
                                               &db, &session_mgr, "conn-alice", 1);
        assert(res == ROUTER_OK);
        cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
        assert(resp != NULL);
        cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
        assert(cJSON_IsFalse(ok));
        cJSON *error = cJSON_GetObjectItemCaseSensitive(resp, "error");
        assert(error != NULL);
        cJSON *code = cJSON_GetObjectItemCaseSensitive(error, "code");
        assert(code != NULL && strcmp(code->valuestring, "VALIDATION_ERROR") == 0);

        cJSON_Delete(resp);
        buffer_destroy(&output);
    }

    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 3. test_friend_request_list_empty: Danh sách rỗng trả items = [], has_more = false, next_after_id = null */
static void test_friend_request_list_empty(void)
{
    printf("3. test_friend_request_list_empty: danh sách rỗng... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    create_and_login_user(&db, &session_mgr, "alice", "conn-alice", 1);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req_json = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"20\",\"data\":{\"direction\":\"incoming\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL);
    cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");
    assert(cJSON_IsTrue(ok));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);

    cJSON *items = cJSON_GetObjectItemCaseSensitive(data, "items");
    assert(items != NULL && cJSON_IsArray(items) && cJSON_GetArraySize(items) == 0);

    cJSON *requests = cJSON_GetObjectItemCaseSensitive(data, "requests");
    assert(requests != NULL && cJSON_IsArray(requests) && cJSON_GetArraySize(requests) == 0);

    cJSON *has_more = cJSON_GetObjectItemCaseSensitive(data, "has_more");
    assert(has_more != NULL && cJSON_IsFalse(has_more));

    cJSON *next_after_id = cJSON_GetObjectItemCaseSensitive(data, "next_after_id");
    assert(next_after_id != NULL && cJSON_IsNull(next_after_id));

    cJSON_Delete(resp);
    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 4. test_friend_request_list_incoming_and_outgoing_isolation: Cô lập incoming/outgoing giữa nhiều user */
static void test_friend_request_list_incoming_and_outgoing_isolation(void)
{
    printf("4. test_friend_request_list_incoming_and_outgoing_isolation: cô lập incoming và outgoing... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    int64_t alice_id = create_and_login_user(&db, &session_mgr, "alice", "conn-alice", 1);
    int64_t bob_id = create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);
    int64_t carol_id = create_and_login_user(&db, &session_mgr, "carol", "conn-carol", 1);

    int64_t r1 = 0, r2 = 0, r3 = 0;
    /* Alice -> Bob */
    assert(friend_repo_create_request(&db, alice_id, bob_id, 1000, &r1) == FRIEND_REPO_OK);
    /* Carol -> Bob */
    assert(friend_repo_create_request(&db, carol_id, bob_id, 1001, &r2) == FRIEND_REPO_OK);
    /* Alice -> Carol */
    assert(friend_repo_create_request(&db, alice_id, carol_id, 1002, &r3) == FRIEND_REPO_OK);

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    /* 4.1 Bob kiểm tra incoming: phải có 2 lời mời (từ Alice và Carol) */
    ByteBuffer out_bob_in = {0};
    buffer_init(&out_bob_in, 4096);
    const char *req_bob_in = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"1\",\"data\":{\"direction\":\"incoming\"}}";
    assert(router_handle_frame((const unsigned char *)req_bob_in, strlen(req_bob_in),
                               &out_bob_in, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp_bob_in = cJSON_ParseWithLength((const char *)out_bob_in.data + 4, out_bob_in.length - 4);
    assert(resp_bob_in != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp_bob_in, "ok")));
    cJSON *data_b_in = cJSON_GetObjectItemCaseSensitive(resp_bob_in, "data");
    cJSON *items_b_in = cJSON_GetObjectItemCaseSensitive(data_b_in, "items");
    assert(cJSON_GetArraySize(items_b_in) == 2);

    /* Phần tử 1: Alice -> Bob */
    cJSON *item0 = cJSON_GetArrayItem(items_b_in, 0);
    cJSON *sender0 = cJSON_GetObjectItemCaseSensitive(item0, "sender");
    cJSON *recip0 = cJSON_GetObjectItemCaseSensitive(item0, "recipient");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(sender0, "username")->valuestring, "alice") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(recip0, "username")->valuestring, "bob") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item0, "status")->valuestring, "pending") == 0);

    /* Phần tử 2: Carol -> Bob */
    cJSON *item1 = cJSON_GetArrayItem(items_b_in, 1);
    cJSON *sender1 = cJSON_GetObjectItemCaseSensitive(item1, "sender");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(sender1, "username")->valuestring, "carol") == 0);

    cJSON_Delete(resp_bob_in);
    buffer_destroy(&out_bob_in);

    /* 4.2 Bob kiểm tra outgoing: 0 lời mời */
    ByteBuffer out_bob_out = {0};
    buffer_init(&out_bob_out, 4096);
    const char *req_bob_out = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"2\",\"data\":{\"direction\":\"outgoing\"}}";
    assert(router_handle_frame((const unsigned char *)req_bob_out, strlen(req_bob_out),
                               &out_bob_out, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp_bob_out = cJSON_ParseWithLength((const char *)out_bob_out.data + 4, out_bob_out.length - 4);
    assert(resp_bob_out != NULL);
    cJSON *items_b_out = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp_bob_out, "data"), "items");
    assert(cJSON_GetArraySize(items_b_out) == 0);

    cJSON_Delete(resp_bob_out);
    buffer_destroy(&out_bob_out);
    request_cache_destroy(&cache_bob);

    /* 4.3 Alice kiểm tra outgoing: phải có 2 lời mời (tới Bob và Carol) */
    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t hw_alice = 0;

    ByteBuffer out_alice_out = {0};
    buffer_init(&out_alice_out, 4096);
    const char *req_alice_out = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"1\",\"data\":{\"direction\":\"outgoing\"}}";
    assert(router_handle_frame((const unsigned char *)req_alice_out, strlen(req_alice_out),
                               &out_alice_out, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1) == ROUTER_OK);

    cJSON *resp_alice_out = cJSON_ParseWithLength((const char *)out_alice_out.data + 4, out_alice_out.length - 4);
    assert(resp_alice_out != NULL);
    cJSON *items_a_out = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp_alice_out, "data"), "items");
    assert(cJSON_GetArraySize(items_a_out) == 2);

    cJSON_Delete(resp_alice_out);
    buffer_destroy(&out_alice_out);
    request_cache_destroy(&cache_alice);

    teardown_test_db(&db);
    puts("PASS");
}

/* 5. test_friend_request_list_pagination_cursor: Phân trang theo con trỏ sau after_id và limit */
static void test_friend_request_list_pagination_cursor(void)
{
    printf("5. test_friend_request_list_pagination_cursor: phân trang limit và con trỏ after_id... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    int64_t bob_id = create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);

    /* Tạo 5 user và gửi 5 lời mời tới Bob */
    int64_t req_ids[5];
    for (int i = 0; i < 5; i++) {
        char uname[32];
        snprintf(uname, sizeof(uname), "sender_%d", i + 1);
        int64_t sender_id = 0;
        assert(user_repo_create(&db, uname, "$argon2id$testhash", 1000, &sender_id) == USER_REPO_OK);
        assert(friend_repo_create_request(&db, sender_id, bob_id, 2000 + i, &req_ids[i]) == FRIEND_REPO_OK);
    }

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    /* Trang 1: limit = 2 -> Nhận req_ids[0] và req_ids[1] */
    ByteBuffer out_p1 = {0};
    buffer_init(&out_p1, 4096);
    const char *req_p1 = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"101\",\"data\":{\"direction\":\"incoming\",\"limit\":2}}";
    assert(router_handle_frame((const unsigned char *)req_p1, strlen(req_p1),
                               &out_p1, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp_p1 = cJSON_ParseWithLength((const char *)out_p1.data + 4, out_p1.length - 4);
    assert(resp_p1 != NULL);
    cJSON *data_p1 = cJSON_GetObjectItemCaseSensitive(resp_p1, "data");
    cJSON *items_p1 = cJSON_GetObjectItemCaseSensitive(data_p1, "items");
    assert(cJSON_GetArraySize(items_p1) == 2);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data_p1, "has_more")));

    cJSON *next_id_p1 = cJSON_GetObjectItemCaseSensitive(data_p1, "next_after_id");
    assert(next_id_p1 != NULL && cJSON_IsString(next_id_p1));
    char saved_cursor1[32];
    snprintf(saved_cursor1, sizeof(saved_cursor1), "%s", next_id_p1->valuestring);

    cJSON *it0 = cJSON_GetArrayItem(items_p1, 0);
    cJSON *it1 = cJSON_GetArrayItem(items_p1, 1);
    char exp_id0[32], exp_id1[32];
    snprintf(exp_id0, sizeof(exp_id0), "%lld", (long long)req_ids[0]);
    snprintf(exp_id1, sizeof(exp_id1), "%lld", (long long)req_ids[1]);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(it0, "friend_request_id")->valuestring, exp_id0) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(it1, "friend_request_id")->valuestring, exp_id1) == 0);
    assert(strcmp(saved_cursor1, exp_id1) == 0);

    cJSON_Delete(resp_p1);
    buffer_destroy(&out_p1);

    /* Trang 2: after_id = saved_cursor1, limit = 2 -> Nhận req_ids[2] và req_ids[3] */
    ByteBuffer out_p2 = {0};
    buffer_init(&out_p2, 4096);
    char req_p2[256];
    snprintf(req_p2, sizeof(req_p2),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"102\",\"data\":{\"direction\":\"incoming\",\"limit\":2,\"after_id\":\"%s\"}}",
             saved_cursor1);

    assert(router_handle_frame((const unsigned char *)req_p2, strlen(req_p2),
                               &out_p2, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp_p2 = cJSON_ParseWithLength((const char *)out_p2.data + 4, out_p2.length - 4);
    assert(resp_p2 != NULL);
    cJSON *data_p2 = cJSON_GetObjectItemCaseSensitive(resp_p2, "data");
    cJSON *items_p2 = cJSON_GetObjectItemCaseSensitive(data_p2, "items");
    assert(cJSON_GetArraySize(items_p2) == 2);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data_p2, "has_more")));

    cJSON *next_id_p2 = cJSON_GetObjectItemCaseSensitive(data_p2, "next_after_id");
    assert(next_id_p2 != NULL && cJSON_IsString(next_id_p2));
    char saved_cursor2[32];
    snprintf(saved_cursor2, sizeof(saved_cursor2), "%s", next_id_p2->valuestring);

    cJSON *it2 = cJSON_GetArrayItem(items_p2, 0);
    cJSON *it3 = cJSON_GetArrayItem(items_p2, 1);
    char exp_id2[32], exp_id3[32];
    snprintf(exp_id2, sizeof(exp_id2), "%lld", (long long)req_ids[2]);
    snprintf(exp_id3, sizeof(exp_id3), "%lld", (long long)req_ids[3]);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(it2, "friend_request_id")->valuestring, exp_id2) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(it3, "friend_request_id")->valuestring, exp_id3) == 0);

    cJSON_Delete(resp_p2);
    buffer_destroy(&out_p2);

    /* Trang 3: after_id = saved_cursor2, limit = 2 -> Nhận req_ids[4], has_more = false, next_after_id = null */
    ByteBuffer out_p3 = {0};
    buffer_init(&out_p3, 4096);
    char req_p3[256];
    snprintf(req_p3, sizeof(req_p3),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"103\",\"data\":{\"direction\":\"incoming\",\"limit\":2,\"after_id\":\"%s\"}}",
             saved_cursor2);

    assert(router_handle_frame((const unsigned char *)req_p3, strlen(req_p3),
                               &out_p3, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp_p3 = cJSON_ParseWithLength((const char *)out_p3.data + 4, out_p3.length - 4);
    assert(resp_p3 != NULL);
    cJSON *data_p3 = cJSON_GetObjectItemCaseSensitive(resp_p3, "data");
    cJSON *items_p3 = cJSON_GetObjectItemCaseSensitive(data_p3, "items");
    assert(cJSON_GetArraySize(items_p3) == 1);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(data_p3, "has_more")));
    assert(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(data_p3, "next_after_id")));

    cJSON *it4 = cJSON_GetArrayItem(items_p3, 0);
    char exp_id4[32];
    snprintf(exp_id4, sizeof(exp_id4), "%lld", (long long)req_ids[4]);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(it4, "friend_request_id")->valuestring, exp_id4) == 0);

    cJSON_Delete(resp_p3);
    buffer_destroy(&out_p3);
    request_cache_destroy(&cache_bob);

    teardown_test_db(&db);
    puts("PASS");
}

/* 6. test_friend_request_list_only_pending: Lời mời đã resolved không được xuất hiện trong list */
static void test_friend_request_list_only_pending(void)
{
    printf("6. test_friend_request_list_only_pending: chỉ trả lời mời pending... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    int64_t alice_id = create_and_login_user(&db, &session_mgr, "alice", "conn-alice", 1);
    int64_t bob_id = create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);

    int64_t req_id = 0;
    assert(friend_repo_create_request(&db, alice_id, bob_id, 3000, &req_id) == FRIEND_REPO_OK);

    /* Cập nhật trạng thái thành rejected */
    assert(friend_repo_resolve_request(&db, req_id, FRIEND_REQUEST_STATUS_REJECTED, 3010) == FRIEND_REPO_OK);

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    ByteBuffer out_bob = {0};
    buffer_init(&out_bob, 4096);
    const char *req_bob = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"1\",\"data\":{\"direction\":\"incoming\"}}";
    assert(router_handle_frame((const unsigned char *)req_bob, strlen(req_bob),
                               &out_bob, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp_bob = cJSON_ParseWithLength((const char *)out_bob.data + 4, out_bob.length - 4);
    assert(resp_bob != NULL);
    cJSON *items = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp_bob, "data"), "items");
    assert(cJSON_GetArraySize(items) == 0);

    cJSON_Delete(resp_bob);
    buffer_destroy(&out_bob);
    request_cache_destroy(&cache_bob);

    teardown_test_db(&db);
    puts("PASS");
}

/* 7. test_friend_request_list_replay_cache: Kiểm tra idempotency qua Replay Cache */
static void test_friend_request_list_replay_cache(void)
{
    printf("7. test_friend_request_list_replay_cache: replay cache trả phản hồi cũ... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    int64_t alice_id = create_and_login_user(&db, &session_mgr, "alice", "conn-alice", 1);
    int64_t bob_id = create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);

    int64_t req_id = 0;
    assert(friend_repo_create_request(&db, alice_id, bob_id, 4000, &req_id) == FRIEND_REPO_OK);

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    /* Lần gửi 1 */
    ByteBuffer out1 = {0};
    buffer_init(&out1, 4096);
    const char *req_str = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"555\",\"data\":{\"direction\":\"incoming\"}}";
    assert(router_handle_frame((const unsigned char *)req_str, strlen(req_str),
                               &out1, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    /* Lần gửi 2 cùng request_id 555 */
    ByteBuffer out2 = {0};
    buffer_init(&out2, 4096);
    assert(router_handle_frame((const unsigned char *)req_str, strlen(req_str),
                               &out2, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    assert(out1.length == out2.length);
    assert(memcmp(out1.data, out2.data, out1.length) == 0);

    buffer_destroy(&out1);
    buffer_destroy(&out2);
    request_cache_destroy(&cache_bob);
    teardown_test_db(&db);
    puts("PASS");
}

/* 8. test_friend_request_list_over_socket: Gửi nhận nhị phân qua TCP socketpair hoàn chỉnh */
static void test_friend_request_list_over_socket(void)
{
    printf("8. test_friend_request_list_over_socket: luồng socket TCP gửi nhận frame... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    UserRecord alice, bob;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-test", 1000, &alice) == AUTH_SERVICE_OK);
    assert(auth_service_register(&db, "bob", "Password123", 11, "conn-bob", 1001, &bob) == AUTH_SERVICE_OK);

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    Connection conn = {0};
    assert(connection_init(&conn, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &session_mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&session_mgr, bob.user_id, conn_id, conn.generation, 1000) == SESSION_OK);

    int64_t req_id = 0;
    assert(friend_repo_create_request(&db, alice.user_id, bob.user_id, 5000, &req_id) == FRIEND_REPO_OK);

    /* Bob gửi request friend.request.list incoming qua sockets[1] */
    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.list\",\"request_id\":\"888\",\"data\":{\"direction\":\"incoming\"}}";
    ByteBuffer send_buf = {0};
    buffer_init(&send_buf, 512);
    assert(frame_encode(&send_buf, payload, strlen(payload)) == FRAME_OK);

    ssize_t sent = write(sockets[1], send_buf.data, send_buf.length);
    assert(sent == (ssize_t)send_buf.length);
    buffer_destroy(&send_buf);

    /* Server đọc và xử lý */
    size_t frames = 0;
    ConnectionReceiveResult recv_res = connection_receive(&conn, &frames);
    assert(recv_res == CONNECTION_RECEIVE_OK);
    assert(frames == 1);

    /* Server flush response */
    assert(connection_flush(&conn));

    /* Client đọc frame response từ sockets[1] */
    unsigned char recv_raw[1024];
    ssize_t read_bytes = read(sockets[1], recv_raw, sizeof(recv_raw));
    assert(read_bytes > 4);

    cJSON *resp = cJSON_ParseWithLength((const char *)recv_raw + 4, read_bytes - 4);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);
    cJSON *items = cJSON_GetObjectItemCaseSensitive(data, "items");
    assert(items != NULL && cJSON_GetArraySize(items) == 1);
    cJSON *item0 = cJSON_GetArrayItem(items, 0);
    cJSON *sender = cJSON_GetObjectItemCaseSensitive(item0, "sender");
    assert(sender != NULL && strcmp(cJSON_GetObjectItemCaseSensitive(sender, "username")->valuestring, "alice") == 0);

    cJSON_Delete(resp);
    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    puts("PASS");
}

int main(void)
{
    printf("=== Chạy kiểm thử Endpoint friend.request.list (Router Handler & Friend Service) ===\n");
    test_friend_request_list_unauthenticated();
    test_friend_request_list_validation();
    test_friend_request_list_empty();
    test_friend_request_list_incoming_and_outgoing_isolation();
    test_friend_request_list_pagination_cursor();
    test_friend_request_list_only_pending();
    test_friend_request_list_replay_cache();
    test_friend_request_list_over_socket();
    printf("=== Hoàn tất: 8/8 test cases của Endpoint friend.request.list thành công! ===\n");
    return 0;
}
