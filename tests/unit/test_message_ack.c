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

#define TEST_DB_PATH "/tmp/test_chat_message_ack.db"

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

static int64_t send_direct_message(Database *db, int64_t sender_id, int64_t recipient_id,
                                  const char *cid, const char *text)
{
    DirectMessageRecord msg = {0};
    MessageRepoResult res = message_repo_insert_direct(db, sender_id, recipient_id, cid, text, 1000, &msg);
    assert(res == MESSAGE_REPO_OK);
    return msg.message_id;
}

/* 1. test_message_ack_unauthenticated: Chưa đăng nhập bị từ chối với AUTH_REQUIRED */
static void test_message_ack_unauthenticated(void)
{
    printf("1. test_message_ack_unauthenticated: chưa đăng nhập bị chặn AUTH_REQUIRED... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req_json = "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"1\","
                           "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"1\"}]}}";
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

/* 2. test_message_ack_validation: Kiểm tra vi phạm schema và các trường dữ liệu */
static void test_message_ack_validation(void)
{
    printf("2. test_message_ack_validation: vi phạm schema, batch rỗng, vượt 32, trùng item, trường lạ... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t bob_id = register_user(&db, "bob", "Password123");
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 8192);

    uint64_t v_seq = 1;
    #define CHECK_ACK_VALIDATION_ERROR(data_str) do { \
        output.length = 0; \
        char v_req[4096]; \
        snprintf(v_req, sizeof(v_req), \
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"%llu\",\"data\":%s}", \
                 (unsigned long long)(v_seq++), (data_str)); \
        RouterResult r = router_handle_frame((const unsigned char *)v_req, strlen(v_req), \
                                             &output, &cache, &high_water, &db, &session_mgr, "conn-bob", 1); \
        assert(r == ROUTER_OK); \
        cJSON *res_json = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4); \
        assert(res_json != NULL); \
        cJSON *ok_item = cJSON_GetObjectItemCaseSensitive(res_json, "ok"); \
        assert(cJSON_IsFalse(ok_item)); \
        cJSON *err_item = cJSON_GetObjectItemCaseSensitive(res_json, "error"); \
        assert(err_item != NULL); \
        cJSON *code_item = cJSON_GetObjectItemCaseSensitive(err_item, "code"); \
        assert(code_item != NULL && strcmp(code_item->valuestring, "VALIDATION_ERROR") == 0); \
        cJSON_Delete(res_json); \
    } while (0)

    /* data rỗng */
    CHECK_ACK_VALIDATION_ERROR("{}");

    /* Thừa trường trong data */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"1\"}],\"extra\":123}");

    /* messages không phải array */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":123}");

    /* messages rỗng [] (yêu cầu ít nhất 1 phần tử) */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[]}");

    /* Item không phải object */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[123]}");

    /* Item thiếu scope */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[{\"message_id\":\"1\"}]}");

    /* Item thiếu message_id */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[{\"scope\":\"direct\"}]}");

    /* Item thừa trường */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"1\",\"extra\":true}]}");

    /* scope không hợp lệ (không phải direct) */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[{\"scope\":\"unknown\",\"message_id\":\"1\"}]}");

    /* message_id <= 0 hoặc rác */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"0\"}]}");
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"-5\"}]}");
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"abc\"}]}");

    /* Trùng message_id trong cùng một batch (yêu cầu 1–32 phần tử khác nhau) */
    CHECK_ACK_VALIDATION_ERROR("{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"10\"},{\"scope\":\"direct\",\"message_id\":\"10\"}]}");

    #undef CHECK_ACK_VALIDATION_ERROR

    /* Batch vượt quá 32 phần tử (33 phần tử) */
    cJSON *large_root = cJSON_CreateObject();
    cJSON_AddNumberToObject(large_root, "v", 1);
    cJSON_AddStringToObject(large_root, "kind", "request");
    cJSON_AddStringToObject(large_root, "type", "delivery.ack");
    cJSON_AddStringToObject(large_root, "request_id", "99");
    cJSON *large_data = cJSON_CreateObject();
    cJSON *msgs_arr = cJSON_CreateArray();
    for (int i = 1; i <= 33; ++i) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "scope", "direct");
        char id_str[16];
        snprintf(id_str, sizeof(id_str), "%d", i);
        cJSON_AddStringToObject(it, "message_id", id_str);
        cJSON_AddItemToArray(msgs_arr, it);
    }
    cJSON_AddItemToObject(large_data, "messages", msgs_arr);
    cJSON_AddItemToObject(large_root, "data", large_data);

    char *large_json = cJSON_PrintUnformatted(large_root);
    assert(large_json != NULL);

    output.length = 0;
    RouterResult r = router_handle_frame((const unsigned char *)large_json, strlen(large_json),
                                         &output, &cache, &high_water, &db, &session_mgr, "conn-bob", 1);
    assert(r == ROUTER_OK);
    cJSON *res_json = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(res_json != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(res_json, "ok")));
    cJSON *err_item = cJSON_GetObjectItemCaseSensitive(res_json, "error");
    assert(err_item != NULL);
    cJSON *code_item = cJSON_GetObjectItemCaseSensitive(err_item, "code");
    assert(code_item != NULL && strcmp(code_item->valuestring, "VALIDATION_ERROR") == 0);

    cJSON_Delete(res_json);
    free(large_json);
    cJSON_Delete(large_root);

    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 3. test_message_ack_not_found: message_id không tồn tại trong CSDL -> NOT_FOUND */
static void test_message_ack_not_found(void)
{
    printf("3. test_message_ack_not_found: tin nhắn không tồn tại -> NOT_FOUND... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t bob_id = register_user(&db, "bob", "Password123");
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req_json = "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"1\","
                           "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"99999\"}]}}";
    RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-bob", 1);
    assert(res == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *error = cJSON_GetObjectItemCaseSensitive(resp, "error");
    assert(error != NULL);
    cJSON *code = cJSON_GetObjectItemCaseSensitive(error, "code");
    assert(code != NULL && strcmp(code->valuestring, "NOT_FOUND") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 4. test_message_ack_forbidden_sender_and_third_party: Sender hoặc người thứ ba cố tình ACK -> FORBIDDEN */
static void test_message_ack_forbidden_sender_and_third_party(void)
{
    printf("4. test_message_ack_forbidden_sender_and_third_party: sender hoặc Carol ACK -> FORBIDDEN... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    int64_t carol_id = register_user(&db, "carol", "Password123");

    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, carol_id, "conn-carol", 1, 1000) == SESSION_OK);

    /* Alice gửi tin nhắn cho Bob */
    int64_t mid = send_direct_message(&db, alice_id, bob_id, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "Hello Bob");

    RequestCache cache_alice, cache_carol;
    request_cache_init(&cache_alice);
    request_cache_init(&cache_carol);
    uint64_t hw_alice = 0, hw_carol = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    char req_json[256];
    snprintf(req_json, sizeof(req_json),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"1\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)mid);

    /* 1. Alice (người gửi) cố tình gọi delivery.ack trên chính tin nhắn mình gửi -> FORBIDDEN */
    RouterResult res1 = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                            &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1);
    assert(res1 == ROUTER_OK);
    cJSON *resp1 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp1 != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp1, "error"), "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp1);

    /* 2. Carol (người thứ ba) cố tình gọi delivery.ack trên tin nhắn của Bob -> FORBIDDEN */
    output.length = 0;
    RouterResult res2 = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                            &output, &cache_carol, &hw_carol, &db, &session_mgr, "conn-carol", 1);
    assert(res2 == ROUTER_OK);
    cJSON *resp2 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp2 != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp2, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp2, "error"), "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp2);

    /* 3. Đảm bảo tin nhắn chưa bị ACK */
    DirectMessageRecord rec;
    assert(message_repo_find_by_id(&db, mid, &rec) == MESSAGE_REPO_OK);
    assert(rec.delivered_at == 0);

    buffer_destroy(&output);
    request_cache_destroy(&cache_alice);
    request_cache_destroy(&cache_carol);
    teardown_test_db(&db);
    puts("PASS");
}

/* 5. test_message_ack_batch_atomic_rollback: Batch có 1 tin lỗi -> toàn bộ batch rollback nguyên tử */
static void test_message_ack_batch_atomic_rollback(void)
{
    printf("5. test_message_ack_batch_atomic_rollback: batch có tin lỗi -> rollback nguyên tử... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    int64_t carol_id = register_user(&db, "carol", "Password123");

    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, carol_id, 1000) == FRIEND_REPO_OK);

    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    /* Alice gửi 2 tin cho Bob (m1, m2) và 1 tin cho Carol (m3) */
    int64_t m1 = send_direct_message(&db, alice_id, bob_id, "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb01", "Msg 1 for Bob");
    int64_t m2 = send_direct_message(&db, alice_id, bob_id, "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb02", "Msg 2 for Bob");
    int64_t m3 = send_direct_message(&db, alice_id, carol_id, "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb03", "Msg for Carol");

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    /* 1. Bob gửi batch gồm [m1 (hợp lệ), m2 (hợp lệ), m3 (trái quyền vì gửi cho Carol)] */
    char req_json1[512];
    snprintf(req_json1, sizeof(req_json1),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"1\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"},"
                                     "{\"scope\":\"direct\",\"message_id\":\"%lld\"},"
                                     "{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)m1, (long long)m2, (long long)m3);

    assert(router_handle_frame((const unsigned char *)req_json1, strlen(req_json1),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp1 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp1 != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp1, "error"), "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp1);

    /* Kiểm tra tính nguyên tử: m1 và m2 đều KHÔNG bị cập nhật */
    DirectMessageRecord r1, r2;
    assert(message_repo_find_by_id(&db, m1, &r1) == MESSAGE_REPO_OK);
    assert(message_repo_find_by_id(&db, m2, &r2) == MESSAGE_REPO_OK);
    assert(r1.delivered_at == 0);
    assert(r2.delivered_at == 0);

    /* 2. Bob gửi batch gồm [m1 (hợp lệ), tin không tồn tại 99999] */
    output.length = 0;
    char req_json2[512];
    snprintf(req_json2, sizeof(req_json2),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"2\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"},"
                                     "{\"scope\":\"direct\",\"message_id\":\"99999\"}]}}",
             (long long)m1);

    assert(router_handle_frame((const unsigned char *)req_json2, strlen(req_json2),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp2 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp2 != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp2, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp2, "error"), "code")->valuestring, "NOT_FOUND") == 0);
    cJSON_Delete(resp2);

    /* Kiểm tra m1 vẫn chưa bị cập nhật */
    assert(message_repo_find_by_id(&db, m1, &r1) == MESSAGE_REPO_OK);
    assert(r1.delivered_at == 0);

    buffer_destroy(&output);
    request_cache_destroy(&cache_bob);
    teardown_test_db(&db);
    puts("PASS");
}

/* 6. test_message_ack_success_single_and_batch: ACK đơn lẻ và ACK theo batch thành công */
static void test_message_ack_success_single_and_batch(void)
{
    printf("6. test_message_ack_success_single_and_batch: ACK đơn lẻ và batch thành công... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");

    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    /* Alice gửi 3 tin nhắn cho Bob */
    int64_t m1 = send_direct_message(&db, alice_id, bob_id, "cccccccccccccccccccccccccccccc01", "Message 1");
    int64_t m2 = send_direct_message(&db, alice_id, bob_id, "cccccccccccccccccccccccccccccc02", "Message 2");
    int64_t m3 = send_direct_message(&db, alice_id, bob_id, "cccccccccccccccccccccccccccccc03", "Message 3");

    /* Kiểm tra ban đầu Bob có 3 tin pending */
    DirectMessageRecord pending[10];
    size_t pending_count = 0;
    assert(message_repo_list_pending_for_recipient(&db, bob_id, 10, pending, &pending_count) == MESSAGE_REPO_OK);
    assert(pending_count == 3);

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    /* 1. Bob gọi delivery.ack cho m1 (đơn lẻ) */
    char req1[512];
    snprintf(req1, sizeof(req1),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"1\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)m1);

    assert(router_handle_frame((const unsigned char *)req1, strlen(req1),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp1 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp1 != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    cJSON *data1 = cJSON_GetObjectItemCaseSensitive(resp1, "data");
    assert(data1 != NULL);
    cJSON *acked1 = cJSON_GetObjectItemCaseSensitive(data1, "acked");
    assert(acked1 != NULL && cJSON_GetArraySize(acked1) == 1);
    cJSON *item1 = cJSON_GetArrayItem(acked1, 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item1, "scope")->valuestring, "direct") == 0);
    char m1_str[32];
    snprintf(m1_str, sizeof(m1_str), "%lld", (long long)m1);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item1, "message_id")->valuestring, m1_str) == 0);
    cJSON_Delete(resp1);

    /* CSDL: m1 đã có delivered_at > 0, pending của Bob còn 2 tin */
    DirectMessageRecord r1;
    assert(message_repo_find_by_id(&db, m1, &r1) == MESSAGE_REPO_OK);
    assert(r1.delivered_at > 0);

    assert(message_repo_list_pending_for_recipient(&db, bob_id, 10, pending, &pending_count) == MESSAGE_REPO_OK);
    assert(pending_count == 2);
    assert(pending[0].message_id == m2);
    assert(pending[1].message_id == m3);

    /* 2. Bob gọi delivery.ack cho [m2, m3] (batch 2 tin) */
    output.length = 0;
    char req2[512];
    snprintf(req2, sizeof(req2),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"2\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"},"
                                     "{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)m2, (long long)m3);

    assert(router_handle_frame((const unsigned char *)req2, strlen(req2),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp2 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp2 != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp2, "ok")));
    cJSON *data2 = cJSON_GetObjectItemCaseSensitive(resp2, "data");
    assert(data2 != NULL);
    cJSON *acked2 = cJSON_GetObjectItemCaseSensitive(data2, "acked");
    assert(acked2 != NULL && cJSON_GetArraySize(acked2) == 2);
    cJSON_Delete(resp2);

    /* CSDL: cả m2 và m3 đều đã được ACK, pending list của Bob về 0 */
    DirectMessageRecord r2, r3;
    assert(message_repo_find_by_id(&db, m2, &r2) == MESSAGE_REPO_OK);
    assert(message_repo_find_by_id(&db, m3, &r3) == MESSAGE_REPO_OK);
    assert(r2.delivered_at > 0);
    assert(r3.delivered_at > 0);

    assert(message_repo_list_pending_for_recipient(&db, bob_id, 10, pending, &pending_count) == MESSAGE_REPO_OK);
    assert(pending_count == 0);

    buffer_destroy(&output);
    request_cache_destroy(&cache_bob);
    teardown_test_db(&db);
    puts("PASS");
}

/* 7. test_message_ack_duplicate_idempotent: Duplicate ACK thành công và giữ nguyên timestamp ban đầu */
static void test_message_ack_duplicate_idempotent(void)
{
    printf("7. test_message_ack_duplicate_idempotent: ACK lặp thành công và giữ nguyên delivered_at... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");

    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    int64_t m1 = send_direct_message(&db, alice_id, bob_id, "dddddddddddddddddddddddddddddd01", "Idempotent ACK test");

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    /* Lần ACK thứ nhất */
    char req1[512];
    snprintf(req1, sizeof(req1),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"1\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)m1);

    assert(router_handle_frame((const unsigned char *)req1, strlen(req1),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp1 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp1 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    cJSON_Delete(resp1);

    DirectMessageRecord r_first;
    assert(message_repo_find_by_id(&db, m1, &r_first) == MESSAGE_REPO_OK);
    assert(r_first.delivered_at > 0);
    int64_t first_delivered_at = r_first.delivered_at;

    /* Lần ACK thứ hai với request_id khác (mô phỏng reconnect client) */
    output.length = 0;
    char req2[512];
    snprintf(req2, sizeof(req2),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"2\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)m1);

    assert(router_handle_frame((const unsigned char *)req2, strlen(req2),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp2 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp2 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp2, "ok")));
    cJSON_Delete(resp2);

    DirectMessageRecord r_second;
    assert(message_repo_find_by_id(&db, m1, &r_second) == MESSAGE_REPO_OK);
    /* Timestamp delivered_at TUYỆT ĐỐI KHÔNG BỊ THAY ĐỔI */
    assert(r_second.delivered_at == first_delivered_at);

    buffer_destroy(&output);
    request_cache_destroy(&cache_bob);
    teardown_test_db(&db);
    puts("PASS");
}

/* 8. test_message_ack_over_socket: Luồng TCP socketpair gửi nhận binary frame hoàn chỉnh */
static void test_message_ack_over_socket(void)
{
    printf("8. test_message_ack_over_socket: luồng TCP socket gửi nhận binary frame... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    UserRecord alice, bob;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-setup", 1000, &alice) == AUTH_SERVICE_OK);
    assert(auth_service_register(&db, "bob", "Password123", 11, "conn-setup", 1001, &bob) == AUTH_SERVICE_OK);

    assert(friend_repo_create_friendship(&db, alice.user_id, bob.user_id, 1000) == FRIEND_REPO_OK);

    int64_t mid = send_direct_message(&db, alice.user_id, bob.user_id,
                                     "eeeeeeeeeeeeeeeeeeeeeeeeeeeeee01", "Socket ACK test");

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    Connection conn = {0};
    assert(connection_init(&conn, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &session_mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&session_mgr, bob.user_id, conn_id, conn.generation, 1000) == SESSION_OK);

    /* Bob gửi binary frame delivery.ack qua sockets[1] */
    char payload[512];
    snprintf(payload, sizeof(payload),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"1\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)mid);

    ByteBuffer send_buf = {0};
    buffer_init(&send_buf, 512);
    assert(frame_encode(&send_buf, payload, strlen(payload)) == FRAME_OK);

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
    unsigned char recv_raw[512];
    ssize_t read_bytes = read(sockets[1], recv_raw, sizeof(recv_raw));
    assert(read_bytes > 4);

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
    cJSON *acked = cJSON_GetObjectItemCaseSensitive(data, "acked");
    assert(acked != NULL && cJSON_GetArraySize(acked) == 1);

    cJSON_Delete(resp);
    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    puts("PASS");
}

int main(void)
{
    puts("=== Chạy kiểm thử Endpoint delivery.ack (Router Handler & Message Service ACK) ===");
    test_message_ack_unauthenticated();
    test_message_ack_validation();
    test_message_ack_not_found();
    test_message_ack_forbidden_sender_and_third_party();
    test_message_ack_batch_atomic_rollback();
    test_message_ack_success_single_and_batch();
    test_message_ack_duplicate_idempotent();
    test_message_ack_over_socket();
    puts("=== Hoàn tất: 8/8 test cases của Endpoint delivery.ack thành công! ===");
    return 0;
}
