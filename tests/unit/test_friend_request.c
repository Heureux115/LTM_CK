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

#define TEST_DB_PATH "/tmp/test_chat_friend_request.db"

/* Mock dispatcher để kiểm tra server push event */
typedef struct {
    int64_t last_recipient_user_id;
    ByteBuffer last_event_frame;
    bool event_received;
} MockNotificationReceiver;

static MockNotificationReceiver g_mock_receiver = {0};

static bool mock_notification_dispatcher(void *user_data, int64_t recipient_user_id, const ByteBuffer *frame_buf)
{
    MockNotificationReceiver *rec = (MockNotificationReceiver *)user_data;
    if (rec == NULL || frame_buf == NULL) {
        return false;
    }
    rec->last_recipient_user_id = recipient_user_id;
    buffer_destroy(&rec->last_event_frame);
    buffer_init(&rec->last_event_frame, frame_buf->length + 64);
    buffer_append(&rec->last_event_frame, frame_buf->data, frame_buf->length);
    rec->event_received = true;
    return true;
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

/* 1. test_friend_request_send_unauthenticated: Chưa đăng nhập bị từ chối */
static void test_friend_request_send_unauthenticated(void)
{
    printf("1. test_friend_request_send_unauthenticated: chưa đăng nhập bị chặn... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;

    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req_json = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"1\",\"data\":{\"username\":\"bob\"}}";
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

/* 2. test_friend_request_send_validation: Vi phạm định dạng hoặc thừa trường */
static void test_friend_request_send_validation(void)
{
    printf("2. test_friend_request_send_validation: kiểm tra từ chối vi phạm schema... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    /* Đăng ký và bind session cho alice */
    UserRecord alice;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-1", 1000, &alice) == AUTH_SERVICE_OK);
    assert(session_manager_bind(&session_mgr, alice.user_id, "conn-1", 1, 1000) == SESSION_OK);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;
    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    /* A. Username quá ngắn (< 3) */
    const char *req_short = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"1\",\"data\":{\"username\":\"bo\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)req_short, strlen(req_short),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-1", 1);
    assert(res == ROUTER_OK);
    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "VALIDATION_ERROR") == 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);
    buffer_init(&output, 4096);

    /* B. Data có thêm trường thừa */
    const char *req_extra = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"2\",\"data\":{\"username\":\"bob\",\"extra\":\"val\"}}";
    res = router_handle_frame((const unsigned char *)req_extra, strlen(req_extra),
                              &output, &cache, &high_water, &db, &session_mgr, "conn-1", 1);
    assert(res == ROUTER_OK);
    resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "VALIDATION_ERROR") == 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);
    buffer_init(&output, 4096);

    /* C. Username chứa ký tự đặc biệt không hợp lệ */
    const char *req_invalid = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"3\",\"data\":{\"username\":\"bob@special\"}}";
    res = router_handle_frame((const unsigned char *)req_invalid, strlen(req_invalid),
                              &output, &cache, &high_water, &db, &session_mgr, "conn-1", 1);
    assert(res == ROUTER_OK);
    resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "VALIDATION_ERROR") == 0);
    cJSON_Delete(resp);
    buffer_destroy(&output);

    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 3. test_friend_request_send_self: Cấm tự gửi lời mời cho chính mình */
static void test_friend_request_send_self(void)
{
    printf("3. test_friend_request_send_self: chặn tự kết bạn với chính mình... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    UserRecord alice;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-1", 1000, &alice) == AUTH_SERVICE_OK);
    assert(session_manager_bind(&session_mgr, alice.user_id, "conn-1", 1, 1000) == SESSION_OK);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;
    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    /* Alice gửi cho chính alice (chữ hoa ALICE cũng bị chặn) */
    const char *req = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"1\",\"data\":{\"username\":\"ALICE\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)req, strlen(req),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-1", 1);
    assert(res == ROUTER_OK);
    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "VALIDATION_ERROR") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 4. test_friend_request_send_nonexistent_user: Người dùng không tồn tại trả NOT_FOUND */
static void test_friend_request_send_nonexistent_user(void)
{
    printf("4. test_friend_request_send_nonexistent_user: user không tồn tại trả NOT_FOUND... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    UserRecord alice;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-1", 1000, &alice) == AUTH_SERVICE_OK);
    assert(session_manager_bind(&session_mgr, alice.user_id, "conn-1", 1, 1000) == SESSION_OK);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;
    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"1\",\"data\":{\"username\":\"ghost_user\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)req, strlen(req),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-1", 1);
    assert(res == ROUTER_OK);
    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp, "error"), "code")->valuestring, "NOT_FOUND") == 0);

    cJSON_Delete(resp);
    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 5. test_friend_request_send_success_and_push: Gửi thành công và push event cho người nhận online */
static void test_friend_request_send_success_and_push(void)
{
    printf("5. test_friend_request_send_success_and_push: gửi thành công và push event... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    /* Tạo Alice và Bob */
    UserRecord alice, bob;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-1", 1000, &alice) == AUTH_SERVICE_OK);
    assert(auth_service_register(&db, "bob", "Password123", 11, "conn-2", 1001, &bob) == AUTH_SERVICE_OK);

    /* Cả 2 đều online */
    assert(session_manager_bind(&session_mgr, alice.user_id, "conn-1", 1, 1000) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob.user_id, "conn-2", 1, 1001) == SESSION_OK);

    /* Cài đặt mock dispatcher */
    memset(&g_mock_receiver, 0, sizeof(g_mock_receiver));
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;
    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    const char *req = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"1\",\"data\":{\"username\":\"bob\"}}";
    RouterResult res = router_handle_frame((const unsigned char *)req, strlen(req),
                                           &output, &cache, &high_water, &db, &session_mgr, "conn-1", 1);
    assert(res == ROUTER_OK);

    /* 1. Kiểm tra Response gửi lại cho Alice */
    cJSON *resp = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);
    cJSON *req_obj = cJSON_GetObjectItemCaseSensitive(data, "request");
    assert(req_obj != NULL);

    cJSON *friend_req_id = cJSON_GetObjectItemCaseSensitive(req_obj, "friend_request_id");
    assert(friend_req_id != NULL && cJSON_IsString(friend_req_id));
    char saved_req_id[32];
    snprintf(saved_req_id, sizeof(saved_req_id), "%s", friend_req_id->valuestring);
    int64_t fid = atoll(saved_req_id);
    assert(fid > 0);

    cJSON *sender = cJSON_GetObjectItemCaseSensitive(req_obj, "sender");
    assert(sender != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(sender, "username")->valuestring, "alice") == 0);

    cJSON *recipient = cJSON_GetObjectItemCaseSensitive(req_obj, "recipient");
    assert(recipient != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(recipient, "username")->valuestring, "bob") == 0);

    cJSON *status = cJSON_GetObjectItemCaseSensitive(req_obj, "status");
    assert(status != NULL && strcmp(status->valuestring, "pending") == 0);
    cJSON_Delete(resp);

    /* 2. Kiểm tra CSDL đã lưu friend_request pending */
    FriendRequestRecord stored_req;
    assert(friend_repo_find_request_by_id(&db, fid, &stored_req) == FRIEND_REPO_OK);
    assert(stored_req.sender_id == alice.user_id);
    assert(stored_req.recipient_id == bob.user_id);
    assert(stored_req.status == FRIEND_REQUEST_STATUS_PENDING);

    /* 3. Kiểm tra Audit log đã ghi nhận */
    int64_t log_count = 0;
    assert(activity_repo_count_by_user(&db, alice.user_id, &log_count) == ACTIVITY_REPO_OK);
    /* 1 log register + 1 log friend.request.send = 2 */
    assert(log_count == 2);

    /* 4. Kiểm tra Push event tới Bob (conn-2) */
    assert(g_mock_receiver.event_received);
    assert(g_mock_receiver.last_recipient_user_id == bob.user_id);
    cJSON *event = cJSON_ParseWithLength((const char *)g_mock_receiver.last_event_frame.data + 4,
                                         g_mock_receiver.last_event_frame.length - 4);
    assert(event != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(event, "kind")->valuestring, "event") == 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(event, "type")->valuestring, "friend.request.received") == 0);
    cJSON *event_data = cJSON_GetObjectItemCaseSensitive(event, "data");
    assert(event_data != NULL);
    cJSON *event_req = cJSON_GetObjectItemCaseSensitive(event_data, "request");
    assert(event_req != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(event_req, "friend_request_id")->valuestring, saved_req_id) == 0);
    cJSON_Delete(event);

    buffer_destroy(&g_mock_receiver.last_event_frame);
    router_set_notification_dispatcher(NULL, NULL);
    buffer_destroy(&output);
    request_cache_destroy(&cache);
    teardown_test_db(&db);
    puts("PASS");
}

/* 6. test_friend_request_send_conflict_pending_and_already_friends: Chặn trùng và cross-invite */
static void test_friend_request_send_conflict_pending_and_already_friends(void)
{
    printf("6. test_friend_request_send_conflict_pending_and_already_friends: chặn trùng lặp, cross-invite, và bạn bè... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    UserRecord alice, bob;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-1", 1000, &alice) == AUTH_SERVICE_OK);
    assert(auth_service_register(&db, "bob", "Password123", 11, "conn-2", 1001, &bob) == AUTH_SERVICE_OK);

    assert(session_manager_bind(&session_mgr, alice.user_id, "conn-1", 1, 1000) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob.user_id, "conn-2", 1, 1001) == SESSION_OK);

    RequestCache cache_alice, cache_bob;
    request_cache_init(&cache_alice);
    request_cache_init(&cache_bob);
    uint64_t hw_alice = 0, hw_bob = 0;
    ByteBuffer output = {0};
    buffer_init(&output, 4096);

    /* 1. Alice gửi cho Bob lần đầu (request_id = 1) -> Thành công */
    const char *req1 = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"1\",\"data\":{\"username\":\"bob\"}}";
    assert(router_handle_frame((const unsigned char *)req1, strlen(req1),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-1", 1) == ROUTER_OK);
    cJSON *resp1 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp1 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp1, "ok")));
    cJSON_Delete(resp1);
    buffer_destroy(&output);
    buffer_init(&output, 4096);

    /* 2. Replay cache: Alice gửi lại với cùng request_id "1" -> Trả cached response (ok: true) */
    assert(router_handle_frame((const unsigned char *)req1, strlen(req1),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-1", 1) == ROUTER_OK);
    cJSON *resp_cache = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp_cache != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp_cache, "ok")));
    cJSON_Delete(resp_cache);
    buffer_destroy(&output);
    buffer_init(&output, 4096);

    /* 3. Alice gửi cho Bob với request_id mới "2" -> CONFLICT (đã có pending) */
    const char *req2 = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"2\",\"data\":{\"username\":\"bob\"}}";
    assert(router_handle_frame((const unsigned char *)req2, strlen(req2),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-1", 1) == ROUTER_OK);
    cJSON *resp2 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp2 != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp2, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp2, "error"), "code")->valuestring, "CONFLICT") == 0);
    cJSON_Delete(resp2);
    buffer_destroy(&output);
    buffer_init(&output, 4096);

    /* 4. Bob gửi ngược lại cho Alice (cross-invite) -> CONFLICT */
    const char *req_bob = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"1\",\"data\":{\"username\":\"alice\"}}";
    assert(router_handle_frame((const unsigned char *)req_bob, strlen(req_bob),
                               &output, &cache_bob, &hw_bob, &db, &session_mgr, "conn-2", 1) == ROUTER_OK);
    cJSON *resp_cross = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp_cross != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp_cross, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp_cross, "error"), "code")->valuestring, "CONFLICT") == 0);
    cJSON_Delete(resp_cross);
    buffer_destroy(&output);
    buffer_init(&output, 4096);

    /* 5. Thiết lập quan hệ bạn bè giữa Alice và Bob (giả lập sau khi accept) */
    assert(friend_repo_create_friendship(&db, alice.user_id, bob.user_id, 2000) == FRIEND_REPO_OK);

    /* 6. Alice gửi lời mời khi đã là bạn bè -> CONFLICT */
    const char *req3 = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"3\",\"data\":{\"username\":\"bob\"}}";
    assert(router_handle_frame((const unsigned char *)req3, strlen(req3),
                               &output, &cache_alice, &hw_alice, &db, &session_mgr, "conn-1", 1) == ROUTER_OK);
    cJSON *resp3 = cJSON_ParseWithLength((const char *)output.data + 4, output.length - 4);
    assert(resp3 != NULL && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resp3, "ok")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(resp3, "error"), "code")->valuestring, "CONFLICT") == 0);
    cJSON_Delete(resp3);

    buffer_destroy(&output);
    request_cache_destroy(&cache_alice);
    request_cache_destroy(&cache_bob);
    teardown_test_db(&db);
    puts("PASS");
}

/* 7. test_friend_request_send_over_socket: Luồng TCP socket gửi nhận frame hoàn chỉnh */
static void test_friend_request_send_over_socket(void)
{
    printf("7. test_friend_request_send_over_socket: luồng socket TCP gửi nhận frame... ");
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
    assert(session_manager_bind(&session_mgr, alice.user_id, conn_id, conn.generation, 1000) == SESSION_OK);

    /* Client gửi frame friend.request.send qua sockets[1] */
    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"friend.request.send\",\"request_id\":\"1\",\"data\":{\"username\":\"bob\"}}";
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
    unsigned char recv_raw[512];
    ssize_t read_bytes = read(sockets[1], recv_raw, sizeof(recv_raw));
    assert(read_bytes > 4);

    cJSON *resp = cJSON_ParseWithLength((const char *)recv_raw + 4, read_bytes - 4);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(resp, "ok")));
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    assert(data != NULL);
    cJSON *req = cJSON_GetObjectItemCaseSensitive(data, "request");
    assert(req != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(req, "recipient"), "username")->valuestring, "bob") == 0);

    cJSON_Delete(resp);
    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    puts("PASS");
}

int main(void)
{
    puts("=== Chạy kiểm thử Endpoint friend.request.send (Router Handler & Friend Service) ===");
    test_friend_request_send_unauthenticated();
    test_friend_request_send_validation();
    test_friend_request_send_self();
    test_friend_request_send_nonexistent_user();
    test_friend_request_send_success_and_push();
    test_friend_request_send_conflict_pending_and_already_friends();
    test_friend_request_send_over_socket();
    puts("=== Hoàn tất: 7/7 test cases của Endpoint friend.request.send thành công! ===");
    return 0;
}
