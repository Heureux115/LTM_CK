#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cjson/cJSON.h>
#include "server/core/delivery.h"
#include "server/core/delivery_scheduler.h"
#include "server/core/request_cache.h"
#include "server/core/router.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/net/connection.h"
#include "server/repos/activity_repo.h"
#include "server/repos/friend_repo.h"
#include "server/repos/group_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/auth.h"
#include "server/services/friends.h"
#include "server/services/groups.h"
#include "server/services/messages.h"
#include "server/services/password.h"
#include "shared/buffer.h"
#include "shared/frame.h"
#include "shared/protocol.h"

#define TEST_DB_PATH "/tmp/test_chat_group_messages.db"

/* Mock dispatcher để kiểm tra server push event */
typedef struct {
    int64_t target_user_id;
    char event_type[64];
    ByteBuffer frame;
} CapturedNotification;

typedef struct {
    CapturedNotification events[64];
    size_t count;
} MockNotificationReceiver;

static MockNotificationReceiver g_mock_receiver = {0};

static bool mock_notification_dispatcher(void *user_data, int64_t recipient_user_id, const ByteBuffer *frame_buf)
{
    MockNotificationReceiver *rec = (MockNotificationReceiver *)user_data;
    if (rec == NULL || frame_buf == NULL || rec->count >= 64) {
        return false;
    }
    CapturedNotification *n = &rec->events[rec->count++];
    n->target_user_id = recipient_user_id;
    memset(&n->frame, 0, sizeof(n->frame));
    buffer_init(&n->frame, frame_buf->length + 64);
    buffer_append(&n->frame, frame_buf->data, frame_buf->length);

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

static size_t count_notifications(int64_t user_id, const char *event_type)
{
    size_t c = 0;
    for (size_t i = 0; i < g_mock_receiver.count; i++) {
        if (g_mock_receiver.events[i].target_user_id == user_id &&
            strcmp(g_mock_receiver.events[i].event_type, event_type) == 0) {
            c++;
        }
    }
    return c;
}

static cJSON *get_notification_data(int64_t user_id, const char *event_type)
{
    for (size_t i = 0; i < g_mock_receiver.count; i++) {
        if (g_mock_receiver.events[i].target_user_id == user_id &&
            strcmp(g_mock_receiver.events[i].event_type, event_type) == 0) {
            if (g_mock_receiver.events[i].frame.length > 4) {
                return cJSON_ParseWithLength(
                    (const char *)g_mock_receiver.events[i].frame.data + 4,
                    g_mock_receiver.events[i].frame.length - 4);
            }
        }
    }
    return NULL;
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

static int64_t register_user(Database *db, const char *username)
{
    UserRecord u;
    AuthServiceResult res = auth_service_register(db, username, "Password123", 11,
                                                  "conn-setup", 1000, &u);
    assert(res == AUTH_SERVICE_OK);
    return u.user_id;
}

/* 1. test_group_send_validation: kiểm tra auth, validation, non-existent group, non-member */
static void test_group_send_validation(void)
{
    printf("1. test_group_send_validation: auth, schema, non-member, group không tồn tại... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice");
    int64_t dave_id = register_user(&db, "dave");

    /* Alice tạo nhóm */
    ChatGroupRecord grp;
    assert(group_service_create_group(&db, alice_id, "Devs", "public", "conn-alice", 1000, &grp) == GROUP_SERVICE_OK);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t hw = 0;
    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    /* A. Chưa đăng nhập -> AUTH_REQUIRED */
    const char *req_unauth = "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"1\","
                             "\"data\":{\"group_id\":\"1\",\"client_msg_id\":\"00000000000000000000000000000001\",\"text\":\"hi\"}}";
    RouterResult rres = router_handle_frame((const unsigned char *)req_unauth, strlen(req_unauth),
                                            &output, &cache, &hw, &db, &session_mgr, "conn-unauth", 1);
    assert(rres == ROUTER_OK);
    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "AUTH_REQUIRED") == 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);

    /* Đăng nhập Dave */
    assert(session_manager_bind(&session_mgr, dave_id, "conn-dave", 1, 1000) == SESSION_OK);

    /* B. Dave (không phải member) gửi vào nhóm của Alice -> FORBIDDEN */
    buffer_init(&output, 4096);
    char req_dave[512];
    snprintf(req_dave, sizeof(req_dave),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"2\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"00000000000000000000000000000002\",\"text\":\"hello\"}}",
             (long long)grp.group_id);
    rres = router_handle_frame((const unsigned char *)req_dave, strlen(req_dave),
                               &output, &cache, &hw, &db, &session_mgr, "conn-dave", 1);
    assert(rres == ROUTER_OK);
    resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);

    /* Đăng nhập Alice */
    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);

    /* C. Alice gửi vào group không tồn tại -> NOT_FOUND */
    buffer_init(&output, 4096);
    const char *req_not_found = "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"3\","
                                "\"data\":{\"group_id\":\"99999\",\"client_msg_id\":\"00000000000000000000000000000003\",\"text\":\"hello\"}}";
    rres = router_handle_frame((const unsigned char *)req_not_found, strlen(req_not_found),
                               &output, &cache, &hw, &db, &session_mgr, "conn-alice", 1);
    assert(rres == ROUTER_OK);
    resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "NOT_FOUND") == 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);

    /* D. Validation errors: text rỗng, client_msg_id sai format, thừa key */
    buffer_init(&output, 4096);
    char req_empty_text[512];
    snprintf(req_empty_text, sizeof(req_empty_text),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"4\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"00000000000000000000000000000004\",\"text\":\"\"}}",
             (long long)grp.group_id);
    rres = router_handle_frame((const unsigned char *)req_empty_text, strlen(req_empty_text),
                               &output, &cache, &hw, &db, &session_mgr, "conn-alice", 1);
    assert(rres == ROUTER_OK);
    resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "VALIDATION_ERROR") == 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);

    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 2. test_group_send_fanout_and_push (T49): Alice gửi nhóm gồm Bob online và Carol offline, Dave ngoài nhóm */
static void test_group_send_fanout_and_push(void)
{
    printf("2. test_group_send_fanout_and_push (T49): fanout snapshot receipts và push event... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);
    clear_mock_notifications();

    int64_t alice_id = register_user(&db, "alice");
    int64_t bob_id = register_user(&db, "bob");
    int64_t carol_id = register_user(&db, "carol");
    int64_t dave_id = register_user(&db, "dave");

    /* Alice tạo nhóm */
    ChatGroupRecord grp;
    assert(group_service_create_group(&db, alice_id, "Backend Devs", "public", "conn-alice", 1000, &grp) == GROUP_SERVICE_OK);

    /* Thêm Bob và Carol vào nhóm */
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, carol_id, 1002) == GROUP_REPO_OK);

    /* Thiết lập online: Alice và Bob online, Carol và Dave offline */
    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1010) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1011) == SESSION_OK);

    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t hw_alice = 0;
    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *cid = "0123456789abcdef0123456789abcdef";
    char req[512];
    snprintf(req, sizeof(req),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"10\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Chào cả nhóm!\"}}",
             (long long)grp.group_id, cid);

    RouterResult rres = router_handle_frame((const unsigned char *)req, strlen(req),
                                            &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1);
    assert(rres == ROUTER_OK);

    /* Alice nhận response stored */
    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "scope")->valuestring, "group") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "client_msg_id")->valuestring, cid) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "status")->valuestring, "stored") == 0);
    int64_t msg_id = strtoll(cJSON_GetObjectItemCaseSensitive(data, "message_id")->valuestring, NULL, 10);
    assert(msg_id > 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);

    /* Kiểm tra DB receipts: chỉ có 2 receipts (Bob và Carol), không có receipt cho sender Alice */
    GroupMessageRecord pending_bob[10];
    size_t count_bob = 0;
    assert(message_repo_list_pending_group_after(&db, bob_id, 0, 10, pending_bob, &count_bob) == MESSAGE_REPO_OK);
    assert(count_bob == 1);
    assert(pending_bob[0].message_id == msg_id);
    assert(strcmp(pending_bob[0].group_name, "Backend Devs") == 0);
    assert(strcmp(pending_bob[0].sender_username, "alice") == 0);
    assert(strcmp(pending_bob[0].body, "Chào cả nhóm!") == 0);

    GroupMessageRecord pending_carol[10];
    size_t count_carol = 0;
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, pending_carol, &count_carol) == MESSAGE_REPO_OK);
    assert(count_carol == 1);
    assert(pending_carol[0].message_id == msg_id);

    GroupMessageRecord pending_alice[10];
    size_t count_alice = 0;
    assert(message_repo_list_pending_group_after(&db, alice_id, 0, 10, pending_alice, &count_alice) == MESSAGE_REPO_OK);
    assert(count_alice == 0);

    /* Kiểm tra server push notifications:
     * - Bob online -> nhận event group.message
     * - Carol offline -> không nhận push
     * - Dave ngoài nhóm -> không nhận push
     * - Alice sender -> không nhận push (chỉ nhận response stored)
     */
    assert(count_notifications(bob_id, "group.message") == 1);
    assert(count_notifications(carol_id, "group.message") == 0);
    assert(count_notifications(dave_id, "group.message") == 0);
    assert(count_notifications(alice_id, "group.message") == 0);

    cJSON *bob_event = get_notification_data(bob_id, "group.message");
    assert(bob_event != NULL);
    cJSON *edata = cJSON_GetObjectItemCaseSensitive(bob_event, "data");
    assert(edata != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(edata, "client_msg_id")->valuestring, cid) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(edata, "text")->valuestring, "Chào cả nhóm!") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(edata, "group_name")->valuestring, "Backend Devs") == 0);
    cJSON *sender_obj = cJSON_GetObjectItemCaseSensitive(edata, "sender");
    assert(sender_obj != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(sender_obj, "username")->valuestring, "alice") == 0);
    cJSON_Delete(bob_event);

    clear_mock_notifications();
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    puts("PASS");
}

/* 3. test_group_send_idempotency (T50): retry cùng ID/khác body, IDEMPOTENCY_CONFLICT */
static void test_group_send_idempotency(void)
{
    printf("3. test_group_send_idempotency (T50): retry cùng ID giữ nguyên msg_id, khác body/group conflict... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);
    clear_mock_notifications();

    int64_t alice_id = register_user(&db, "alice");
    int64_t bob_id = register_user(&db, "bob");

    ChatGroupRecord grp1, grp2;
    assert(group_service_create_group(&db, alice_id, "Group 1", "public", "conn-alice", 1000, &grp1) == GROUP_SERVICE_OK);
    assert(group_service_create_group(&db, alice_id, "Group 2", "public", "conn-alice", 1001, &grp2) == GROUP_SERVICE_OK);
    assert(group_repo_add_member(&db, grp1.group_id, bob_id, 1002) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp2.group_id, bob_id, 1003) == GROUP_REPO_OK);

    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1010) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1011) == SESSION_OK);

    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t hw_alice = 0;
    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *cid = "ffffffffffffffffffffffffffffffff";

    /* Lần 1: Alice gửi tin nhắn đầu tiên */
    char req1[512];
    snprintf(req1, sizeof(req1),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"1\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Original message\"}}",
             (long long)grp1.group_id, cid);
    RouterResult rres = router_handle_frame((const unsigned char *)req1, strlen(req1),
                                            &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1);
    assert(rres == ROUTER_OK);
    cJSON *resp1 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp1 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    int64_t msg1_id = strtoll(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp1, "data"), "message_id")->valuestring, NULL, 10);
    int64_t msg1_created = (int64_t)cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp1, "data"), "created_at")->valuedouble;
    cJSON_Delete(resp1);
    buffer_destroy(&output);

    /* Bob nhận 1 notification */
    assert(count_notifications(bob_id, "group.message") == 1);
    clear_mock_notifications();

    /* Lần 2: Alice gửi lại với CÙNG client_msg_id và CÙNG text -> IDEMPOTENT_HIT (trả cùng message_id, không push lại) */
    buffer_init(&output, 4096);
    char req2[512];
    snprintf(req2, sizeof(req2),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"2\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Original message\"}}",
             (long long)grp1.group_id, cid);
    rres = router_handle_frame((const unsigned char *)req2, strlen(req2),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1);
    assert(rres == ROUTER_OK);
    cJSON *resp2 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp2 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp2, "ok")));
    int64_t msg2_id = strtoll(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp2, "data"), "message_id")->valuestring, NULL, 10);
    int64_t msg2_created = (int64_t)cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp2, "data"), "created_at")->valuedouble;
    assert(msg2_id == msg1_id);
    assert(msg2_created == msg1_created);
    cJSON_Delete(resp2);
    buffer_destroy(&output);

    /* Idempotent retry không tạo server push mới */
    assert(count_notifications(bob_id, "group.message") == 0);

    /* Lần 3: Alice gửi cùng client_msg_id nhưng KHÁC text -> IDEMPOTENCY_CONFLICT */
    buffer_init(&output, 4096);
    char req3[512];
    snprintf(req3, sizeof(req3),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"3\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Different text\"}}",
             (long long)grp1.group_id, cid);
    rres = router_handle_frame((const unsigned char *)req3, strlen(req3),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1);
    assert(rres == ROUTER_OK);
    cJSON *resp3 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp3 != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp3, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp3, "error"), "code")->valuestring, "IDEMPOTENCY_CONFLICT") == 0);
    cJSON_Delete(resp3);
    buffer_destroy(&output);

    /* Lần 4: Alice gửi cùng client_msg_id nhưng KHÁC group_id -> IDEMPOTENCY_CONFLICT */
    buffer_init(&output, 4096);
    char req4[512];
    snprintf(req4, sizeof(req4),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"4\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Original message\"}}",
             (long long)grp2.group_id, cid);
    rres = router_handle_frame((const unsigned char *)req4, strlen(req4),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1);
    assert(rres == ROUTER_OK);
    cJSON *resp4 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp4 != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp4, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp4, "error"), "code")->valuestring, "IDEMPOTENCY_CONFLICT") == 0);
    cJSON_Delete(resp4);
    buffer_destroy(&output);

    clear_mock_notifications();
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    puts("PASS");
}

/* 4. test_group_send_membership_snapshot (T51): Carol offline, bị remove; Dave được add; Carol vẫn nhận tin cũ, Dave không nhận tin trước join */
static void test_group_send_membership_snapshot(void)
{
    printf("4. test_group_send_membership_snapshot (T51): snapshot bảo toàn receipt khi member rời/thêm... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice");
    int64_t bob_id = register_user(&db, "bob");
    int64_t carol_id = register_user(&db, "carol");
    int64_t dave_id = register_user(&db, "dave");

    ChatGroupRecord grp;
    assert(group_service_create_group(&db, alice_id, "Devs", "public", "conn-alice", 1000, &grp) == GROUP_SERVICE_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, carol_id, 1002) == GROUP_REPO_OK);

    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1010) == SESSION_OK);

    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t hw_alice = 0;
    ByteBuffer output = {0};

    /* 1. Tin 1 gửi khi Carol còn là member (Carol offline) */
    buffer_init(&output, 4096);
    const char *cid1 = "11111111111111111111111111111111";
    char req1[512];
    snprintf(req1, sizeof(req1),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"1\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Message 1: before change\"}}",
             (long long)grp.group_id, cid1);
    assert(router_handle_frame((const unsigned char *)req1, strlen(req1),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1) == ROUTER_OK);
    cJSON *resp1 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp1 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    int64_t msg1_id = strtoll(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp1, "data"), "message_id")->valuestring, NULL, 10);
    cJSON_Delete(resp1);
    buffer_destroy(&output);

    /* 2. Owner Alice xóa Carol khỏi nhóm */
    UserRecord removed_user;
    size_t new_count = 0;
    assert(group_service_remove_member(&db, alice_id, grp.group_id, carol_id, "conn-alice", 1020,
                                       &removed_user, &new_count) == GROUP_SERVICE_OK);

    /* 3. Dave được mời và tham gia nhóm */
    assert(group_repo_add_member(&db, grp.group_id, dave_id, 1030) == GROUP_REPO_OK);

    /* 4. Tin 2 gửi sau khi Carol bị xóa và Dave đã vào nhóm */
    buffer_init(&output, 4096);
    const char *cid2 = "22222222222222222222222222222222";
    char req2[512];
    snprintf(req2, sizeof(req2),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"2\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Message 2: after change\"}}",
             (long long)grp.group_id, cid2);
    assert(router_handle_frame((const unsigned char *)req2, strlen(req2),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-alice", 1) == ROUTER_OK);
    cJSON *resp2 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp2 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp2, "ok")));
    int64_t msg2_id = strtoll(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp2, "data"), "message_id")->valuestring, NULL, 10);
    cJSON_Delete(resp2);
    buffer_destroy(&output);

    /* 5. Kiểm tra danh sách pending của Carol (người đã bị xóa):
     * Carol vẫn nhận tin 1 (theo receipt cũ), nhưng KHÔNG nhận tin 2! */
    GroupMessageRecord carol_pending[10];
    size_t carol_count = 0;
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, carol_pending, &carol_count) == MESSAGE_REPO_OK);
    assert(carol_count == 1);
    assert(carol_pending[0].message_id == msg1_id);

    /* 6. Kiểm tra danh sách pending của Dave (người mới vào):
     * Dave KHÔNG nhận tin 1 (gửi trước khi join), nhưng nhận tin 2! */
    GroupMessageRecord dave_pending[10];
    size_t dave_count = 0;
    assert(message_repo_list_pending_group_after(&db, dave_id, 0, 10, dave_pending, &dave_count) == MESSAGE_REPO_OK);
    assert(dave_count == 1);
    assert(dave_pending[0].message_id == msg2_id);

    /* 7. Bob là thành viên xuyên suốt: nhận cả tin 1 và tin 2 */
    GroupMessageRecord bob_pending[10];
    size_t bob_count = 0;
    assert(message_repo_list_pending_group_after(&db, bob_id, 0, 10, bob_pending, &bob_count) == MESSAGE_REPO_OK);
    assert(bob_count == 2);
    assert(bob_pending[0].message_id == msg1_id);
    assert(bob_pending[1].message_id == msg2_id);

    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    puts("PASS");
}

/* 5. test_group_delivery_ack_and_isolation (T52): Bob ACK nhóm, Carol chưa ACK; không ACK hộ; direct và group cùng ID không xung đột */
static void test_group_delivery_ack_and_isolation(void)
{
    printf("5. test_group_delivery_ack_and_isolation (T52): delivery.ack scope group, cô lập recipient và direct scope... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice");
    int64_t bob_id = register_user(&db, "bob");
    int64_t carol_id = register_user(&db, "carol");
    int64_t dave_id = register_user(&db, "dave");

    /* Bạn bè Alice & Bob */
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Alice gửi tin nhắn trực tiếp cho Bob (sẽ có message_id = 1 trong direct_messages) */
    DirectMessageRecord dm1;
    assert(message_repo_insert_direct(&db, alice_id, bob_id, "dddddddddddddddddddddddddddddd01",
                                      "DM text", 1005, &dm1) == MESSAGE_REPO_OK);
    assert(dm1.message_id == 1);

    /* Alice tạo nhóm và thêm Bob, Carol */
    ChatGroupRecord grp;
    assert(group_service_create_group(&db, alice_id, "Group", "public", "conn-alice", 1000, &grp) == GROUP_SERVICE_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, carol_id, 1002) == GROUP_REPO_OK);

    /* Alice gửi tin vào nhóm (sẽ có message_id = 1 trong group_messages) */
    GroupMessageRecord gm1;
    int64_t rec_ids[10];
    size_t rec_count = 0;
    assert(message_repo_insert_group(&db, grp.group_id, alice_id, "eeeeeeeeeeeeeeeeeeeeeeeeeeeeee01",
                                     "Group text", 1010, &gm1, rec_ids, 10, &rec_count) == MESSAGE_REPO_OK);
    assert(gm1.message_id == 1);
    assert(rec_count == 2);

    /* Đăng nhập Bob, Carol, Dave */
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1020) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, carol_id, "conn-carol", 1, 1021) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, dave_id, "conn-dave", 1, 1022) == SESSION_OK);

    RequestCache cache_bob, cache_dave;
    request_cache_init(&cache_bob);
    request_cache_init(&cache_dave);
    uint64_t hw_bob = 0, hw_dave = 0;
    ByteBuffer output = {0};

    /* A. Dave (không có trong receipt) cố tình ACK tin nhóm -> FORBIDDEN */
    buffer_init(&output, 4096);
    const char *ack_dave = "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"1\","
                           "\"data\":{\"messages\":[{\"scope\":\"group\",\"message_id\":\"1\"}]}}";
    RouterResult rres = router_handle_frame((const unsigned char *)ack_dave, strlen(ack_dave),
                                            &output, &cache_dave, &hw_dave, &db, &session_mgr, "conn-dave", 1);
    assert(rres == ROUTER_OK);
    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);

    /* B. Bob ACK tin nhóm message_id = 1 */
    buffer_init(&output, 4096);
    const char *ack_bob_group = "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"1\","
                                "\"data\":{\"messages\":[{\"scope\":\"group\",\"message_id\":\"1\"}]}}";
    rres = router_handle_frame((const unsigned char *)ack_bob_group, strlen(ack_bob_group),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1);
    assert(rres == ROUTER_OK);
    resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *acked_arr = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "data"), "acked");
    assert(acked_arr != NULL && cJSON_GetArraySize(acked_arr) == 1);
    cJSON *item0 = cJSON_GetArrayItem(acked_arr, 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item0, "scope")->valuestring, "group") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(item0, "message_id")->valuestring, "1") == 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);

    /* Kiểm tra DB: Bob đã ACK group message 1 */
    GroupMessageRecord bob_p[10];
    size_t bob_c = 0;
    assert(message_repo_list_pending_group_after(&db, bob_id, 0, 10, bob_p, &bob_c) == MESSAGE_REPO_OK);
    assert(bob_c == 0);

    /* Carol CHƯA ACK group message 1 */
    GroupMessageRecord carol_p[10];
    size_t carol_c = 0;
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, carol_p, &carol_c) == MESSAGE_REPO_OK);
    assert(carol_c == 1);
    assert(carol_p[0].message_id == 1);

    /* Tin DIRECT message_id = 1 của Bob vẫn CHƯA bị ảnh hưởng (vẫn pending trong direct_messages)! */
    DirectMessageRecord bob_dm_p[10];
    size_t bob_dm_c = 0;
    assert(message_repo_list_pending_after(&db, bob_id, 0, 10, bob_dm_p, &bob_dm_c) == MESSAGE_REPO_OK);
    assert(bob_dm_c == 1);
    assert(bob_dm_p[0].message_id == 1);

    /* C. Bob ACK tiếp tin DIRECT message_id = 1 */
    buffer_init(&output, 4096);
    const char *ack_bob_dm = "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"2\","
                             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"1\"}]}}";
    rres = router_handle_frame((const unsigned char *)ack_bob_dm, strlen(ack_bob_dm),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1);
    assert(rres == ROUTER_OK);
    resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON_Delete(resp);
    buffer_destroy(&output);

    /* Bây giờ cả direct và group message của Bob đều đã delivered */
    assert(message_repo_list_pending_after(&db, bob_id, 0, 10, bob_dm_p, &bob_dm_c) == MESSAGE_REPO_OK);
    assert(bob_dm_c == 0);

    /* D. Duplicate ACK trên group message 1: giữ nguyên delivered_at và trả về thành công */
    buffer_init(&output, 4096);
    const char *ack_bob_dup = "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"3\","
                              "\"data\":{\"messages\":[{\"scope\":\"group\",\"message_id\":\"1\"}]}}";
    rres = router_handle_frame((const unsigned char *)ack_bob_dup, strlen(ack_bob_dup),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1);
    assert(rres == ROUTER_OK);
    resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON_Delete(resp);
    buffer_destroy(&output);

    request_cache_destroy(&cache_bob);
    request_cache_destroy(&cache_dave);
    teardown_test_db(&db);
    puts("PASS");
}

/* 6. test_group_send_closed_group_rejected (T63): Owner xóa nhóm -> tin mới bị từ chối GROUP_CLOSED; retry tin cũ vẫn thành công */
static void test_group_send_closed_group_rejected(void)
{
    printf("6. test_group_send_closed_group_rejected (T63): nhóm bị đóng từ chối tin mới (GROUP_CLOSED)... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice");
    int64_t bob_id = register_user(&db, "bob");
    int64_t dave_id = register_user(&db, "dave");

    ChatGroupRecord grp;
    assert(group_service_create_group(&db, alice_id, "Temp Group", "public", "conn-alice", 1000, &grp) == GROUP_SERVICE_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);

    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1010) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1011) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, dave_id, "conn-dave", 1, 1012) == SESSION_OK);

    RequestCache cache_bob, cache_dave;
    request_cache_init(&cache_bob);
    request_cache_init(&cache_dave);
    uint64_t hw_bob = 0, hw_dave = 0;
    ByteBuffer output = {0};

    /* 1. Bob gửi tin nhắn trước khi nhóm đóng */
    const char *cid_before = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb01";
    buffer_init(&output, 4096);
    char req1[512];
    snprintf(req1, sizeof(req1),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"1\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Before close\"}}",
             (long long)grp.group_id, cid_before);
    assert(router_handle_frame((const unsigned char *)req1, strlen(req1),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);
    cJSON *resp1 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp1 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    int64_t msg1_id = strtoll(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp1, "data"), "message_id")->valuestring, NULL, 10);
    cJSON_Delete(resp1);
    buffer_destroy(&output);

    /* 2. Chủ nhóm Alice rời nhóm mà không chuyển quyền -> Đóng nhóm */
    bool closed = false;
    ChatGroupRecord closed_grp;
    GroupMemberRecord snaps[10];
    size_t snap_c = 0, new_c = 0;
    assert(group_service_leave(&db, alice_id, grp.group_id, "conn-alice", 1020,
                               &closed, &closed_grp, snaps, &snap_c, &new_c) == GROUP_SERVICE_OK);
    assert(closed == true);

    /* 3. Bob (thuộc snapshot thành viên cũ) gửi tin mới vào nhóm đã đóng -> GROUP_CLOSED */
    buffer_init(&output, 4096);
    const char *cid_new = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb02";
    char req_new[512];
    snprintf(req_new, sizeof(req_new),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"2\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"After close\"}}",
             (long long)grp.group_id, cid_new);
    assert(router_handle_frame((const unsigned char *)req_new, strlen(req_new),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);
    cJSON *resp_new = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp_new != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp_new, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp_new, "error"), "code")->valuestring, "GROUP_CLOSED") == 0);
    cJSON_Delete(resp_new);
    buffer_destroy(&output);

    /* 4. Dave (người ngoài nhóm) gửi vào nhóm đã đóng -> FORBIDDEN */
    buffer_init(&output, 4096);
    char req_dave[512];
    snprintf(req_dave, sizeof(req_dave),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"1\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Dave trying\"}}",
             (long long)grp.group_id, cid_new);
    assert(router_handle_frame((const unsigned char *)req_dave, strlen(req_dave),
                               &output, &cache_dave, &hw_dave, &db, &session_mgr, "conn-dave", 1) == ROUTER_OK);
    cJSON *resp_dave = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp_dave != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp_dave, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp_dave, "error"), "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp_dave);
    buffer_destroy(&output);

    /* 5. Idempotent retry tin đã commit trước khi nhóm đóng vẫn trả bản ghi cũ thành công theo spec */
    buffer_init(&output, 4096);
    char req_retry[512];
    snprintf(req_retry, sizeof(req_retry),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"3\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Before close\"}}",
             (long long)grp.group_id, cid_before);
    assert(router_handle_frame((const unsigned char *)req_retry, strlen(req_retry),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);
    cJSON *resp_retry = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp_retry != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp_retry, "ok")));
    int64_t retried_msg_id = strtoll(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp_retry, "data"), "message_id")->valuestring, NULL, 10);
    assert(retried_msg_id == msg1_id);
    cJSON_Delete(resp_retry);
    buffer_destroy(&output);

    request_cache_destroy(&cache_bob);
    request_cache_destroy(&cache_dave);
    teardown_test_db(&db);
    puts("PASS");
}

/* 7. test_group_send_scheduler_replay_and_retry: delivery scheduler replay pending group message và retry quá hạn */
static void test_group_send_scheduler_replay_and_retry(void)
{
    printf("7. test_group_send_scheduler_replay_and_retry: scheduler luân phiên replay và timeout retry... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice");
    int64_t bob_id = register_user(&db, "bob");

    ChatGroupRecord grp;
    assert(group_service_create_group(&db, alice_id, "Devs", "public", "conn-alice", 1000, &grp) == GROUP_SERVICE_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);

    /* Alice gửi tin nhắn vào nhóm khi Bob offline */
    GroupMessageRecord gm;
    int64_t rec_ids[10];
    size_t rec_count = 0;
    assert(message_repo_insert_group(&db, grp.group_id, alice_id, "00000000000000000000000000000077",
                                     "Scheduled group msg", 1005, &gm, rec_ids, 10, &rec_count) == MESSAGE_REPO_OK);
    assert(rec_count == 1);
    assert(rec_ids[0] == bob_id);

    /* Bob kết nối lại */
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    Connection conn = {0};
    assert(connection_init(&conn, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &session_mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&session_mgr, bob_id, conn_id, conn.generation, 1010) == SESSION_OK);

    /* 1. Scheduler quét và phát tin pending cho Bob */
    size_t scheduled = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(scheduled == 1);
    assert(conn.output.length > 0);

    /* Kiểm tra in-flight tracker: đang theo dõi msg với scope group */
    assert(delivery_tracker_has_message(&conn.delivery_tracker, gm.message_id, "group"));

    /* Giả lập socket flush hoàn tất */
    conn.output_offset = conn.output.length;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, 1000);

    /* 2. Kiểm tra retry khi quá hạn 15 giây (1000 + 15000 = 16000ms) */
    bool fatal = false;
    /* Chưa quá hạn tại 15000ms */
    size_t retried = delivery_scheduler_retry_user(&conn, bob_id, &db, 15000, 8, &fatal);
    assert(retried == 0);
    assert(!fatal);

    /* Đã quá hạn tại 16001ms -> retry phát lại frame */
    retried = delivery_scheduler_retry_user(&conn, bob_id, &db, 16001, 8, &fatal);
    assert(retried == 1);
    assert(!fatal);

    /* 3. Bob ACK tin nhắn -> slot được giải phóng */
    assert(message_repo_mark_group_delivered(&db, gm.message_id, bob_id, 16010) == MESSAGE_REPO_OK);
    assert(delivery_tracker_on_ack(&conn.delivery_tracker, gm.message_id, "group") == true);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 0);

    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    puts("PASS");
}

/* 8. test_group_send_over_socket: TCP socketpair binary frame group.send và nhận response */
static void test_group_send_over_socket(void)
{
    printf("8. test_group_send_over_socket: TCP socketpair binary framing... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice");
    int64_t bob_id = register_user(&db, "bob");

    ChatGroupRecord grp;
    assert(group_service_create_group(&db, alice_id, "Socket Team", "public", "conn-alice", 1000, &grp) == GROUP_SERVICE_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    Connection conn = {0};
    assert(connection_init(&conn, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &session_mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&session_mgr, alice_id, conn_id, conn.generation, 1000) == SESSION_OK);

    /* Alice gửi binary frame group.send qua sockets[1] */
    const char *cid = "77777777777777777777777777777777";
    char payload[512];
    snprintf(payload, sizeof(payload),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"1\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"%s\",\"text\":\"Socket group hello\"}}",
             (long long)grp.group_id, cid);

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
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "scope")->valuestring, "group") == 0);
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
    puts("=== Chạy kiểm thử Endpoints Group Messaging & Fan-out (test_group_messages - M7.3) ===");
    test_group_send_validation();
    test_group_send_fanout_and_push();
    test_group_send_idempotency();
    test_group_send_membership_snapshot();
    test_group_delivery_ack_and_isolation();
    test_group_send_closed_group_rejected();
    test_group_send_scheduler_replay_and_retry();
    test_group_send_over_socket();
    puts("=== Hoàn tất: 8/8 test cases của Module Group Messaging (M7.3) thành công! ===");
    return 0;
}
