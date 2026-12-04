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

#define TEST_DB_PATH "/tmp/test_chat_friend_request_reject.db"

/* Mock dispatcher để kiểm tra server push events */
typedef struct {
    int64_t target_user_id;
    char event_type[64];
    ByteBuffer frame;
} CapturedNotification;

typedef struct {
    CapturedNotification events[16];
    size_t count;
} MockNotificationReceiver;

static MockNotificationReceiver g_mock_receiver = {0};

static bool mock_notification_dispatcher(void *user_data, int64_t recipient_user_id, const ByteBuffer *frame_buf)
{
    MockNotificationReceiver *rec = (MockNotificationReceiver *)user_data;
    if (rec == NULL || frame_buf == NULL || rec->count >= 16) {
        return false;
    }
    CapturedNotification *n = &rec->events[rec->count++];
    n->target_user_id = recipient_user_id;
    memset(&n->frame, 0, sizeof(n->frame));
    buffer_init(&n->frame, frame_buf->length + 64);
    buffer_append(&n->frame, frame_buf->data, frame_buf->length);

    /* Parse event type để tiện assert */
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

/* 1. test_friend_request_reject_unauthenticated: Chưa đăng nhập bị chặn với AUTH_REQUIRED */
static void test_friend_request_reject_unauthenticated(void)
{
    printf("1. test_friend_request_reject_unauthenticated: chưa đăng nhập bị chặn... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req_json = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"1\",\"data\":{\"friend_request_id\":\"123\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-unauth", 1);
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

/* 2. test_friend_request_reject_validation: Kiểm tra từ chối vi phạm schema */
static void test_friend_request_reject_validation(void)
{
    printf("2. test_friend_request_reject_validation: kiểm tra từ chối vi phạm schema... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    const char *invalid_payloads[] = {
        /* Thiếu friend_request_id */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"10\",\"data\":{}}",
        /* friend_request_id sai định dạng */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"11\",\"data\":{\"friend_request_id\":\"abc\"}}",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"12\",\"data\":{\"friend_request_id\":0}}",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"13\",\"data\":{\"friend_request_id\":-5}}",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"14\",\"data\":{\"friend_request_id\":1.5}}",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"15\",\"data\":{\"friend_request_id\":\"\"}}",
        /* Thừa field lạ */
        "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"16\",\"data\":{\"friend_request_id\":\"1\",\"extra\":\"val\"}}"
    };

    for (size_t i = 0; i < sizeof(invalid_payloads)/sizeof(invalid_payloads[0]); i++) {
        ByteBuffer output = {0};
        buffer_init(&output, 4096);

        RouterResult res = router_handle_frame((const unsigned char *)invalid_payloads[i],
                                               strlen(invalid_payloads[i]),
                                               &output, &cache, &high_water,
                                               &db, &session_mgr, "conn-bob", 1);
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

/* 3. test_friend_request_reject_not_found: Request ID không tồn tại trả NOT_FOUND */
static void test_friend_request_reject_not_found(void)
{
    printf("3. test_friend_request_reject_not_found: request ID không tồn tại trả NOT_FOUND... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req_json = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"20\",\"data\":{\"friend_request_id\":\"999999\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-bob", 1);
    assert(res == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *error = cJSON_GetObjectItemCaseSensitive(resp, "error");
    assert(error != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(error, "code")->valuestring, "NOT_FOUND") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 4. test_friend_request_reject_forbidden_sender_or_third_party: Chỉ recipient mới được reject */
static void test_friend_request_reject_forbidden_sender_or_third_party(void)
{
    printf("4. test_friend_request_reject_forbidden_sender_or_third_party: chặn sender và bên thứ ba... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    int64_t alice_id = create_and_login_user(&db, &session_mgr, "alice", "conn-alice", 1);
    int64_t bob_id = create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);
    int64_t carol_id = create_and_login_user(&db, &session_mgr, "carol", "conn-carol", 1);
    (void)carol_id;

    int64_t req_id = 0;
    assert(friend_repo_create_request(&db, alice_id, bob_id, 1000, &req_id) == FRIEND_REPO_OK);

    char req_json[256];
    snprintf(req_json, sizeof(req_json),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"30\",\"data\":{\"friend_request_id\":\"%lld\"}}",
             (long long)req_id);

    /* 4.1 Sender (Alice) tự reject lời mời của chính mình -> FORBIDDEN */
    {
        RequestCache cache_alice;
        request_cache_init(&cache_alice);
        uint64_t hw_alice = 0;
        ByteBuffer out_alice = {0};
        buffer_init(&out_alice, 4096);

        RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                               &out_alice, &cache_alice, &hw_alice,
                                               &db, &session_mgr, "conn-alice", 1);
        assert(res == ROUTER_OK);
        cJSON *resp = cJSON_ParseWithLength((const char *)out_alice.data + 4, out_alice.length - 4);
        assert(resp != NULL);
        assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
        cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
        assert(err != NULL);
        assert(strcmp(cJSON_GetObjectItemCaseSensitive(err, "code")->valuestring, "FORBIDDEN") == 0);

        cJSON_Delete(resp);
        buffer_destroy(&out_alice);
        request_cache_destroy(&cache_alice);
    }

    /* 4.2 Bên thứ ba (Carol) thử reject thay Bob -> FORBIDDEN */
    {
        RequestCache cache_carol;
        request_cache_init(&cache_carol);
        uint64_t hw_carol = 0;
        ByteBuffer out_carol = {0};
        buffer_init(&out_carol, 4096);

        RouterResult res = router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                                               &out_carol, &cache_carol, &hw_carol,
                                               &db, &session_mgr, "conn-carol", 1);
        assert(res == ROUTER_OK);
        cJSON *resp = cJSON_ParseWithLength((const char *)out_carol.data + 4, out_carol.length - 4);
        assert(resp != NULL);
        assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
        cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
        assert(err != NULL);
        assert(strcmp(cJSON_GetObjectItemCaseSensitive(err, "code")->valuestring, "FORBIDDEN") == 0);

        cJSON_Delete(resp);
        buffer_destroy(&out_carol);
        request_cache_destroy(&cache_carol);
    }

    teardown_test_db(&db);
    puts("PASS");
}

/* 5. test_friend_request_reject_success_and_events: Reject thành công, audit log và push notification */
static void test_friend_request_reject_success_and_events(void)
{
    printf("5. test_friend_request_reject_success_and_events: reject thành công và push event... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    int64_t alice_id = create_and_login_user(&db, &session_mgr, "alice", "conn-alice", 1);
    int64_t bob_id = create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    int64_t req_id = 0;
    assert(friend_repo_create_request(&db, alice_id, bob_id, 2000, &req_id) == FRIEND_REPO_OK);

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    ByteBuffer out_bob = {0};
    buffer_init(&out_bob, 4096);

    char req_json[256];
    snprintf(req_json, sizeof(req_json),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"50\",\"data\":{\"friend_request_id\":\"%lld\"}}",
             (long long)req_id);

    assert(router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                               &out_bob, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    /* 5.1 Kiểm tra response trả về cho Bob */
    cJSON *resp = cJSON_ParseWithLength((const char *)out_bob.data + 4, out_bob.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);
    char exp_r_id[32];
    snprintf(exp_r_id, sizeof(exp_r_id), "%lld", (long long)req_id);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "friend_request_id")->valuestring, exp_r_id) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "status")->valuestring, "rejected") == 0);

    /* 5.2 Kiểm tra CSDL: friend_requests chuyển sang 'rejected' */
    FriendRequestRecord r_check = {0};
    assert(friend_repo_find_request_by_id(&db, req_id, &r_check) == FRIEND_REPO_OK);
    assert(r_check.status == FRIEND_REQUEST_STATUS_REJECTED);
    assert(r_check.has_resolved_at && r_check.resolved_at >= 2000);

    /* 5.3 Kiểm tra CSDL: bảng friendships KHÔNG có quan hệ */
    bool are_friends = false;
    assert(friend_repo_are_friends(&db, alice_id, bob_id, &are_friends) == FRIEND_REPO_OK);
    assert(!are_friends);

    /* 5.4 Kiểm tra CSDL: activity_logs có bản ghi */
    int64_t count = 0;
    assert(activity_repo_count_by_user(&db, bob_id, &count) == ACTIVITY_REPO_OK);
    assert(count == 1);

    /* 5.5 Kiểm tra push notification:
       Dự kiến chỉ có 2 notifications (friend.request.resolved tới Alice và Bob).
       Tuyệt đối KHÔNG có event friend.changed (chỉ dành cho added/removed bạn bè)! */
    assert(g_mock_receiver.count == 2);

    bool alice_got_resolved = false;
    bool bob_got_resolved = false;

    for (size_t i = 0; i < g_mock_receiver.count; i++) {
        CapturedNotification *n = &g_mock_receiver.events[i];
        assert(strcmp(n->event_type, "friend.request.resolved") == 0);
        if (n->target_user_id == alice_id) alice_got_resolved = true;
        if (n->target_user_id == bob_id) bob_got_resolved = true;
    }
    assert(alice_got_resolved && bob_got_resolved);

    cJSON_Delete(resp);
    buffer_destroy(&out_bob);
    request_cache_destroy(&cache_bob);
    clear_mock_notifications();
    router_set_notification_dispatcher(NULL, NULL);
    teardown_test_db(&db);
    puts("PASS");
}

/* 6. test_friend_request_reject_conflict_already_resolved: Chặn reject lại và kiểm tra replay cache */
static void test_friend_request_reject_conflict_already_resolved(void)
{
    printf("6. test_friend_request_reject_conflict_already_resolved: chặn reject lại... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    int64_t alice_id = create_and_login_user(&db, &session_mgr, "alice", "conn-alice", 1);
    int64_t bob_id = create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);

    int64_t req_id = 0;
    assert(friend_repo_create_request(&db, alice_id, bob_id, 3000, &req_id) == FRIEND_REPO_OK);

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    /* Lần 1: request_id = "60" -> Reject thành công */
    ByteBuffer out1 = {0};
    buffer_init(&out1, 4096);
    char req_json1[256];
    snprintf(req_json1, sizeof(req_json1),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"60\",\"data\":{\"friend_request_id\":\"%lld\"}}",
             (long long)req_id);
    assert(router_handle_frame((const unsigned char *)req_json1, strlen(req_json1),
                               &out1, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp1 = cJSON_ParseWithLength((const char *)out1.data + 4, out1.length - 4);
    assert(resp1 != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    cJSON_Delete(resp1);

    /* Lần 2: Retry cùng request_id = "60" -> Replay cache trả kết quả cũ */
    ByteBuffer out2 = {0};
    buffer_init(&out2, 4096);
    assert(router_handle_frame((const unsigned char *)req_json1, strlen(req_json1),
                               &out2, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);
    assert(out1.length == out2.length);
    assert(memcmp(out1.data, out2.data, out1.length) == 0);
    buffer_destroy(&out2);

    /* Lần 3: Gọi lại với request ID mới "61" -> CONFLICT */
    ByteBuffer out3 = {0};
    buffer_init(&out3, 4096);
    char req_json2[256];
    snprintf(req_json2, sizeof(req_json2),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"61\",\"data\":{\"friend_request_id\":\"%lld\"}}",
             (long long)req_id);
    assert(router_handle_frame((const unsigned char *)req_json2, strlen(req_json2),
                               &out3, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp3 = cJSON_ParseWithLength((const char *)out3.data + 4, out3.length - 4);
    assert(resp3 != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp3, "ok")));
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp3, "error");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(err, "code")->valuestring, "CONFLICT") == 0);

    cJSON_Delete(resp3);
    buffer_destroy(&out1);
    buffer_destroy(&out3);
    request_cache_destroy(&cache_bob);
    teardown_test_db(&db);
    puts("PASS");
}

/* 7. test_friend_request_reject_conflict_already_accepted: Lời mời đã accepted trả CONFLICT khi reject */
static void test_friend_request_reject_conflict_already_accepted(void)
{
    printf("7. test_friend_request_reject_conflict_already_accepted: lời mời accepted trả CONFLICT... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    int64_t alice_id = create_and_login_user(&db, &session_mgr, "alice", "conn-alice", 1);
    int64_t bob_id = create_and_login_user(&db, &session_mgr, "bob", "conn-bob", 1);

    int64_t req_id = 0;
    assert(friend_repo_create_request(&db, alice_id, bob_id, 4000, &req_id) == FRIEND_REPO_OK);
    assert(friend_repo_resolve_request(&db, req_id, FRIEND_REQUEST_STATUS_ACCEPTED, 4010) == FRIEND_REPO_OK);

    RequestCache cache_bob;
    request_cache_init(&cache_bob);
    uint64_t hw_bob = 0;

    ByteBuffer out_bob = {0};
    buffer_init(&out_bob, 4096);

    char req_json[256];
    snprintf(req_json, sizeof(req_json),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"70\",\"data\":{\"friend_request_id\":\"%lld\"}}",
             (long long)req_id);

    assert(router_handle_frame((const unsigned char *)req_json, strlen(req_json),
                               &out_bob, &cache_bob, &hw_bob, &db, &session_mgr, "conn-bob", 1) == ROUTER_OK);

    cJSON *resp = cJSON_ParseWithLength((const char *)out_bob.data + 4, out_bob.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *err = cJSON_GetObjectItemCaseSensitive(resp, "error");
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(err, "code")->valuestring, "CONFLICT") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&out_bob);
    request_cache_destroy(&cache_bob);
    teardown_test_db(&db);
    puts("PASS");
}

/* 8. test_friend_request_reject_over_socket: Luồng TCP socketpair gửi nhận frame hoàn chỉnh */
static void test_friend_request_reject_over_socket(void)
{
    printf("8. test_friend_request_reject_over_socket: luồng socket TCP gửi nhận frame... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    UserRecord alice, bob;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-alice", 1000, &alice) == AUTH_SERVICE_OK);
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

    /* Bob gửi request friend.request.reject qua sockets[1] */
    char payload[256];
    snprintf(payload, sizeof(payload),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.reject\",\"request_id\":\"889\",\"data\":{\"friend_request_id\":\"%lld\"}}",
             (long long)req_id);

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
    char exp_r_id[32];
    snprintf(exp_r_id, sizeof(exp_r_id), "%lld", (long long)req_id);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "friend_request_id")->valuestring, exp_r_id) == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "status")->valuestring, "rejected") == 0);

    cJSON_Delete(resp);
    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    puts("PASS");
}

int main(void)
{
    printf("=== Chạy kiểm thử Endpoint friend.request.reject (Router Handler & Friend Service) ===\n");
    test_friend_request_reject_unauthenticated();
    test_friend_request_reject_validation();
    test_friend_request_reject_not_found();
    test_friend_request_reject_forbidden_sender_or_third_party();
    test_friend_request_reject_success_and_events();
    test_friend_request_reject_conflict_already_resolved();
    test_friend_request_reject_conflict_already_accepted();
    test_friend_request_reject_over_socket();
    printf("=== Hoàn tất: 8/8 test cases của Endpoint friend.request.reject thành công! ===\n");
    return 0;
}
