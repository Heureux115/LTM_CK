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
#include "shared/protocol.h"

#define TEST_DB_PATH "/tmp/test_chat_message_send.db"

/* Mock dispatcher để kiểm tra server push event */
typedef struct {
    int64_t target_user_id;
    char event_type[64];
    ByteBuffer frame;
} CapturedNotification;

typedef struct {
    CapturedNotification events[32];
    size_t count;
} MockNotificationReceiver;

static MockNotificationReceiver g_mock_receiver = {0};

static bool mock_notification_dispatcher(void *user_data, int64_t recipient_user_id, const ByteBuffer *frame_buf)
{
    MockNotificationReceiver *rec = (MockNotificationReceiver *)user_data;
    if (rec == NULL || frame_buf == NULL || rec->count >= 32) {
        return false;
    }
    CapturedNotification *n = &rec->events[rec->count++];
    n->target_user_id = recipient_user_id;
    memset(&n->frame, 0, sizeof(n->frame));
    buffer_init(&n->frame, frame_buf->length + 64);
    buffer_append(&n->frame, frame_buf->data, frame_buf->length);

    /* Parse event type */
    if (frame_buf->length > 4) {
        cJSON *json = cJSON_ParseWithLength((const char *)frame_buf->data + 4, frame_buf->length - 4);
        if (json != NULL) {
            cJSON *type = cJSON_GetObjectItemCaseSensitive(json, "type");
            if (type != NULL && type->valuestring != NULL) {
                snprintf(n->event_type, sizeof(n->event_type), "%s", type->valuestring);
            }
            cJSON_Delete(json);
        }
    }
    return true;
}

static void clear_mock_notifications(void)
{
    for (size_t i = 0; i < g_mock_receiver.count; i++) {
        buffer_destroy(&g_mock_receiver.events[i].frame);
    }
    g_mock_receiver.count = 0;
}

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

/* 1. test_message_send_unauthenticated: Chưa đăng nhập bị từ chối với AUTH_REQUIRED */
static void test_message_send_unauthenticated(void)
{
    printf("1. test_message_send_unauthenticated: chưa đăng nhập bị chặn AUTH_REQUIRED... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req_json = "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"1\","
                           "\"data\":{\"recipient_user_id\":\"2\",\"client_msg_id\":\"c0000000000000000000000000000001\",\"text\":\"hello\"}}";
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

/* 2. test_message_send_validation: Vi phạm schema, thừa/thiếu trường, text rỗng/quá dài, client_msg_id sai, self-send */
static void test_message_send_validation(void)
{
    printf("2. test_message_send_validation: schema validation, trường lạ (T31), text, client_msg_id, self-send... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    (void)bob_id;

    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    uint64_t v_seq = 1;
    /* Helper macro kiểm tra router từ chối với VALIDATION_ERROR */
    #define CHECK_VALIDATION_ERROR(data_str) do { \
        output.length = 0; \
        char v_req[512]; \
        snprintf(v_req, sizeof(v_req), \
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"%llu\",\"data\":%s}", \
                 (unsigned long long)(v_seq++), (data_str)); \
        RouterResult r = router_handle_frame((const unsigned char *)v_req, strlen(v_req), \
                                             &output, &cache, &high_water, &db, &session_mgr, "conn-alice", 1); \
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

    /* Thiếu recipient_user_id */
    CHECK_VALIDATION_ERROR("{\"client_msg_id\":\"c0000000000000000000000000000001\",\"text\":\"hello\"}");

    /* Thiếu client_msg_id */
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"2\",\"text\":\"hello\"}");

    /* Thiếu text */
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"2\",\"client_msg_id\":\"c0000000000000000000000000000001\"}");

    /* Thừa trường (kịch bản T31: Client cố chèn sender_id giả mạo) */
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"2\",\"client_msg_id\":\"c0000000000000000000000000000001\",\"text\":\"hello\",\"sender_id\":9999}");

    /* client_msg_id sai độ dài (< 32 ký tự) */
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"2\",\"client_msg_id\":\"short-hex\",\"text\":\"hello\"}");

    /* client_msg_id chứa chữ HOA (phải là lowercase hex) */
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"2\",\"client_msg_id\":\"C0000000000000000000000000000001\",\"text\":\"hello\"}");

    /* client_msg_id chứa ký tự đặc biệt không hợp lệ (g) */
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"2\",\"client_msg_id\":\"c000000000000000000000000000000g\",\"text\":\"hello\"}");

    /* client_msg_id chứa dấu gạch nối (UUID có hyphen không hợp lệ theo chuẩn 32-hex) */
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"2\",\"client_msg_id\":\"550e8400-e29b-41d4-a716-446655440000\",\"text\":\"hello\"}");

    /* text rỗng */
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"2\",\"client_msg_id\":\"c0000000000000000000000000000001\",\"text\":\"\"}");

    /* recipient_user_id <= 0 hoặc rác */
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"0\",\"client_msg_id\":\"c0000000000000000000000000000001\",\"text\":\"hello\"}");
    CHECK_VALIDATION_ERROR("{\"recipient_user_id\":\"abc\",\"client_msg_id\":\"c0000000000000000000000000000001\",\"text\":\"hello\"}");

    /* Self-send: Gửi tin cho chính mình */
    char self_data[256];
    snprintf(self_data, sizeof(self_data),
             "{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"c0000000000000000000000000000001\",\"text\":\"hello\"}",
             (long long)alice_id);
    CHECK_VALIDATION_ERROR(self_data);

    #undef CHECK_VALIDATION_ERROR

    /* text vượt quá 4096 bytes */
    char *large_text = malloc(4100);
    assert(large_text != NULL);
    memset(large_text, 'a', 4097);
    large_text[4097] = '\0';

    cJSON *large_root = cJSON_CreateObject();
    cJSON_AddNumberToObject(large_root, "v", 1);
    cJSON_AddStringToObject(large_root, "kind", "request");
    cJSON_AddStringToObject(large_root, "type", "direct.send");
    cJSON_AddStringToObject(large_root, "request_id", "99");
    cJSON *large_data = cJSON_CreateObject();
    cJSON_AddStringToObject(large_data, "recipient_user_id", "2");
    cJSON_AddStringToObject(large_data, "client_msg_id", "c0000000000000000000000000000001");
    cJSON_AddStringToObject(large_data, "text", large_text);
    cJSON_AddItemToObject(large_root, "data", large_data);

    char *large_str = cJSON_PrintUnformatted(large_root);
    assert(large_str != NULL);

    output.length = 0;
    RouterResult r = router_handle_frame((const unsigned char *)large_str, strlen(large_str),
                                         &output, &cache, &high_water, &db, &session_mgr, "conn-alice", 1);
    assert(r == ROUTER_OK);
    cJSON *res_json = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(res_json != NULL);
    cJSON *ok_item = cJSON_GetObjectItemCaseSensitive(res_json, "ok");
    assert(cJSON_IsFalse(ok_item));
    cJSON *err_item = cJSON_GetObjectItemCaseSensitive(res_json, "error");
    assert(err_item != NULL);
    cJSON *code_item = cJSON_GetObjectItemCaseSensitive(err_item, "code");
    assert(code_item != NULL && strcmp(code_item->valuestring, "VALIDATION_ERROR") == 0);

    cJSON_Delete(res_json);
    free(large_str);
    cJSON_Delete(large_root);
    free(large_text);

    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 3. test_message_send_not_found: recipient_user_id không tồn tại trong CSDL -> NOT_FOUND */
static void test_message_send_not_found(void)
{
    printf("3. test_message_send_not_found: người nhận không tồn tại -> NOT_FOUND... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req_json = "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"1\","
                           "\"data\":{\"recipient_user_id\":\"99999\",\"client_msg_id\":\"c0000000000000000000000000000001\",\"text\":\"hello\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-alice", 1);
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

/* 4. test_message_send_non_friend_forbidden: Chưa là bạn bè -> FORBIDDEN */
static void test_message_send_non_friend_forbidden(void)
{
    printf("4. test_message_send_non_friend_forbidden: gửi tin cho người lạ -> FORBIDDEN... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");

    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    char req_json[256];
    snprintf(req_json, sizeof(req_json),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"1\","
             "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"c0000000000000000000000000000001\",\"text\":\"hello\"}}",
             (long long)bob_id);

    RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *error = cJSON_GetObjectItemCaseSensitive(resp, "error");
    assert(error != NULL);
    cJSON *code = cJSON_GetObjectItemCaseSensitive(error, "code");
    assert(code != NULL && strcmp(code->valuestring, "FORBIDDEN") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 5. test_message_send_success_and_push_event: Gửi tin nhắn thành công, Bob nhận push event, Alice không nhận */
static void test_message_send_success_and_push_event(void)
{
    printf("5. test_message_send_success_and_push_event: gửi tin thành công, Bob nhận push event... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");

    /* Tạo quan hệ bạn bè giữa Alice và Bob */
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t hw_alice = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *cid = "550e8400e29b41d4a716446655440000";
    const char *text_content = "Hello Bob! Nice to meet you.";

    char req_json[512];
    snprintf(req_json, sizeof(req_json),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"1\","
             "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"%s\"}}",
             (long long)bob_id, cid, text_content);

    RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                           &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    /* 1. Kiểm tra Response cho Alice */
    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *resp_type = cJSON_GetObjectItemCaseSensitive(resp, "type");
    assert(resp_type != NULL && strcmp(resp_type->valuestring, "direct.send") == 0);

    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);

    cJSON *scope = cJSON_GetObjectItemCaseSensitive(data, "scope");
    assert(scope != NULL && strcmp(scope->valuestring, "direct") == 0);

    cJSON *mid_item = cJSON_GetObjectItemCaseSensitive(data, "message_id");
    assert(mid_item != NULL && mid_item->valuestring != NULL);
    char resp_mid_str[32];
    snprintf(resp_mid_str, sizeof(resp_mid_str), "%s", mid_item->valuestring);
    int64_t message_id = atoll(resp_mid_str);
    assert(message_id > 0);

    cJSON *cmid_item = cJSON_GetObjectItemCaseSensitive(data, "client_msg_id");
    assert(cmid_item != NULL && strcmp(cmid_item->valuestring, cid) == 0);

    cJSON *status_item = cJSON_GetObjectItemCaseSensitive(data, "status");
    assert(status_item != NULL && strcmp(status_item->valuestring, "stored") == 0);

    cJSON *created_at_item = cJSON_GetObjectItemCaseSensitive(data, "created_at");
    assert(created_at_item != NULL && created_at_item->valuedouble > 0);
    int64_t created_at = (int64_t)created_at_item->valuedouble;

    cJSON_Delete(resp);

    /* 2. Kiểm tra Push Event tới Bob */
    assert(g_mock_receiver.count == 1);
    assert(g_mock_receiver.events[0].target_user_id == bob_id);
    assert(strcmp(g_mock_receiver.events[0].event_type, "direct.message") == 0);

    cJSON *ev_json = cJSON_ParseWithLength((const char *)g_mock_receiver.events[0].frame.data + 4,
                                          g_mock_receiver.events[0].frame.length - 4);
    assert(ev_json != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ev_json, "kind")->valuestring, "event") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ev_json, "type")->valuestring, "direct.message") == 0);

    cJSON *ev_data = cJSON_GetObjectItemCaseSensitive(ev_json, "data");
    assert(ev_data != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ev_data, "message_id")->valuestring, resp_mid_str) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ev_data, "client_msg_id")->valuestring, cid) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ev_data, "text")->valuestring, text_content) == 0);

    char expected_bob_str[32];
    snprintf(expected_bob_str, sizeof(expected_bob_str), "%lld", (long long)bob_id);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(ev_data, "recipient_user_id")->valuestring, expected_bob_str) == 0);

    cJSON *sender = cJSON_GetObjectItemCaseSensitive(ev_data, "sender");
    assert(sender != NULL);
    char expected_alice_str[32];
    snprintf(expected_alice_str, sizeof(expected_alice_str), "%lld", (long long)alice_id);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(sender, "user_id")->valuestring, expected_alice_str) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(sender, "username")->valuestring, "alice") == 0);

    assert((int64_t)cJSON_GetObjectItemCaseSensitive(ev_data, "created_at")->valuedouble == created_at);
    cJSON_Delete(ev_json);

    /* 3. Kiểm tra CSDL lưu bản ghi direct_messages */
    DirectMessageRecord db_record;
    assert(message_repo_find_by_id(&db, message_id, &db_record) == MESSAGE_REPO_OK);
    assert(db_record.sender_id == alice_id);
    assert(db_record.recipient_id == bob_id);
    assert(strcmp(db_record.client_msg_id, cid) == 0);
    assert(strcmp(db_record.body, text_content) == 0);
    assert(db_record.delivered_at == 0); /* Chưa ACK delivery */

    clear_mock_notifications();
    buffer_destroy(&output);
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    puts("PASS");
}

/* 6. test_message_send_offline_recipient: Bob offline, tin nhắn vẫn lưu trữ bền vững */
static void test_message_send_offline_recipient(void)
{
    printf("6. test_message_send_offline_recipient: Bob offline, tin nhắn lưu bền vững... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");

    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Chỉ có Alice online, Bob không login */
    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t hw_alice = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *cid = "660e8400e29b41d4a716446655440000";
    const char *text_content = "Hello Bob while offline";

    char req_json[512];
    snprintf(req_json, sizeof(req_json),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"1\","
             "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"%s\"}}",
             (long long)bob_id, cid, text_content);

    RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                           &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "status")->valuestring, "stored") == 0);
    int64_t message_id = atoll(cJSON_GetObjectItemCaseSensitive(data, "message_id")->valuestring);
    assert(message_id > 0);
    cJSON_Delete(resp);

    /* CSDL lưu bản ghi đúng và pending list của Bob có tin này */
    DirectMessageRecord db_record;
    assert(message_repo_find_by_id(&db, message_id, &db_record) == MESSAGE_REPO_OK);
    assert(db_record.delivered_at == 0);

    DirectMessageRecord pending[10];
    size_t pending_count = 0;
    assert(message_repo_list_pending_for_recipient(&db, bob_id, 10, pending, &pending_count) == MESSAGE_REPO_OK);
    assert(pending_count == 1);
    assert(pending[0].message_id == message_id);

    clear_mock_notifications();
    buffer_destroy(&output);
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    puts("PASS");
}

/* 7. test_message_send_idempotent_retry_and_conflict: Retry cùng client_msg_id trả về response cũ không push lại, khác nội dung báo IDEMPOTENCY_CONFLICT */
static void test_message_send_idempotent_retry_and_conflict(void)
{
    printf("7. test_message_send_idempotent_retry_and_conflict: chống gửi trùng và phát hiện xung đột... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    int64_t carol_id = register_user(&db, "carol", "Password123");

    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, carol_id, 1000) == FRIEND_REPO_OK);

    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t hw_alice = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *cid = "770e8400e29b41d4a716446655440000";
    const char *text_content = "Idempotent test message";

    /* 1. Lần gửi thứ nhất: Thành công, lưu CSDL, push event cho Bob */
    char req1[512];
    snprintf(req1, sizeof(req1),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"1\","
             "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"%s\"}}",
             (long long)bob_id, cid, text_content);

    assert(router_handle_frame((const unsigned char *)req1, strlen(req1),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1) == ROUTER_OK);

    cJSON *resp1 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp1 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    cJSON *data1 = cJSON_GetObjectItemCaseSensitive(resp1, "data");
    char first_msg_id[32];
    snprintf(first_msg_id, sizeof(first_msg_id), "%s",
             cJSON_GetObjectItemCaseSensitive(data1, "message_id")->valuestring);
    cJSON_Delete(resp1);

    assert(g_mock_receiver.count == 1);
    clear_mock_notifications();

    /* 2. Lần gửi thứ hai: Cùng client_msg_id và cùng nội dung, nhưng request_id khác (mô phỏng reconnect client) */
    output.length = 0;
    char req2[512];
    snprintf(req2, sizeof(req2),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"2\","
             "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"%s\"}}",
             (long long)bob_id, cid, text_content);

    assert(router_handle_frame((const unsigned char *)req2, strlen(req2),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1) == ROUTER_OK);

    cJSON *resp2 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp2 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp2, "ok")));
    cJSON *data2 = cJSON_GetObjectItemCaseSensitive(resp2, "data");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data2, "message_id")->valuestring, first_msg_id) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data2, "client_msg_id")->valuestring, cid) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data2, "status")->valuestring, "stored") == 0);
    cJSON_Delete(resp2);

    /* QUAN TRỌNG: Bob KHÔNG nhận lại push event lần 2! */
    assert(g_mock_receiver.count == 0);

    /* 3. Lần gửi thứ ba: Cùng client_msg_id nhưng khác nội dung text -> IDEMPOTENCY_CONFLICT */
    output.length = 0;
    char req3[512];
    snprintf(req3, sizeof(req3),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"3\","
             "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Different text!\"}}",
             (long long)bob_id, cid);

    assert(router_handle_frame((const unsigned char *)req3, strlen(req3),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1) == ROUTER_OK);

    cJSON *resp3 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp3 != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp3, "ok")));
    cJSON *err3 = cJSON_GetObjectItemCaseSensitive(resp3, "error");
    assert(err3 != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(err3, "code")->valuestring, "IDEMPOTENCY_CONFLICT") == 0);
    cJSON_Delete(resp3);

    /* 4. Lần gửi thứ tư: Cùng client_msg_id nhưng đổi recipient_user_id (sang Carol) -> IDEMPOTENCY_CONFLICT */
    output.length = 0;
    char req4[512];
    snprintf(req4, sizeof(req4),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"4\","
             "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"%s\"}}",
             (long long)carol_id, cid, text_content);

    assert(router_handle_frame((const unsigned char *)req4, strlen(req4),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1) == ROUTER_OK);

    cJSON *resp4 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp4 != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp4, "ok")));
    cJSON *err4 = cJSON_GetObjectItemCaseSensitive(resp4, "error");
    assert(err4 != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(err4, "code")->valuestring, "IDEMPOTENCY_CONFLICT") == 0);
    cJSON_Delete(resp4);

    clear_mock_notifications();
    buffer_destroy(&output);
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    puts("PASS");
}

/* 8. test_message_send_over_socket: Luồng TCP socketpair gửi nhận binary frame hoàn chỉnh */
static void test_message_send_over_socket(void)
{
    printf("8. test_message_send_over_socket: luồng TCP socket gửi nhận binary frame... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    UserRecord alice, bob;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-setup", 1000, &alice) == AUTH_SERVICE_OK);
    assert(auth_service_register(&db, "bob", "Password123", 11, "conn-setup", 1001, &bob) == AUTH_SERVICE_OK);

    assert(friend_repo_create_friendship(&db, alice.user_id, bob.user_id, 1000) == FRIEND_REPO_OK);

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    Connection conn = {0};
    assert(connection_init(&conn, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &session_mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&session_mgr, alice.user_id, conn_id, conn.generation, 1000) == SESSION_OK);

    /* Alice gửi binary frame direct.send qua sockets[1] */
    const char *cid = "880e8400e29b41d4a716446655440000";
    char payload[512];
    snprintf(payload, sizeof(payload),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"direct.send\",\"request_id\":\"1\","
             "\"data\":{\"recipient_user_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Socket hello\"}}",
             (long long)bob.user_id, cid);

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
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "client_msg_id")->valuestring, cid) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "status")->valuestring, "stored") == 0);

    cJSON_Delete(resp);
    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    puts("PASS");
}

int main(void)
{
    puts("=== Chạy kiểm thử Endpoint direct.send (Router Handler, Message Service & Push Event) ===");
    test_message_send_unauthenticated();
    test_message_send_validation();
    test_message_send_not_found();
    test_message_send_non_friend_forbidden();
    test_message_send_success_and_push_event();
    test_message_send_offline_recipient();
    test_message_send_idempotent_retry_and_conflict();
    test_message_send_over_socket();
    puts("=== Hoàn tất: 8/8 test cases của Endpoint direct.send thành công! ===");
    return 0;
}
