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

#define TEST_DB_PATH "/tmp/test_chat_presence.db"

/* Mock dispatcher để kiểm tra server push events */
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

static int64_t register_user(Database *db, const char *username, const char *password)
{
    UserRecord u;
    AuthServiceResult res = auth_service_register(db, username, password, strlen(password),
                                                  "conn-setup", 1000, &u);
    assert(res == AUTH_SERVICE_OK);
    return u.user_id;
}

/* 1. test_presence_encoder: Kiểm tra encoder protocol_encode_presence_changed_event */
static void test_presence_encoder(void)
{
    ByteBuffer buf = {0};
    assert(buffer_init(&buf, 256) == BUFFER_OK);

    ProtocolResult res = protocol_encode_presence_changed_event(42, true, "login", 1729000000000LL, &buf);
    assert(res == PROTOCOL_OK);
    assert(buf.length > 4);

    uint32_t body_len = ((uint32_t)buf.data[0] << 24) |
                        ((uint32_t)buf.data[1] << 16) |
                        ((uint32_t)buf.data[2] << 8) |
                        (uint32_t)buf.data[3];
    assert(body_len == buf.length - 4);

    cJSON *json = cJSON_ParseWithLength((const char *)buf.data + 4, body_len);
    assert(json != NULL);

    cJSON *kind = cJSON_GetObjectItemCaseSensitive(json, "kind");
    assert(kind != NULL && strcmp(kind->valuestring, "event") == 0);

    cJSON *type = cJSON_GetObjectItemCaseSensitive(json, "type");
    assert(type != NULL && strcmp(type->valuestring, "presence.changed") == 0);

    cJSON *data = cJSON_GetObjectItemCaseSensitive(json, "data");
    assert(data != NULL);

    cJSON *uid = cJSON_GetObjectItemCaseSensitive(data, "user_id");
    assert(uid != NULL && strcmp(uid->valuestring, "42") == 0);

    cJSON *online = cJSON_GetObjectItemCaseSensitive(data, "online");
    assert(online != NULL && cJSON_IsTrue(online));

    cJSON *reason = cJSON_GetObjectItemCaseSensitive(data, "reason");
    assert(reason != NULL && strcmp(reason->valuestring, "login") == 0);

    cJSON *at = cJSON_GetObjectItemCaseSensitive(data, "at");
    assert(at != NULL && at->valuedouble == 1729000000000.0);

    cJSON_Delete(json);
    buffer_destroy(&buf);
    printf("1. test_presence_encoder: kiểm tra đóng gói frame sự kiện presence.changed... PASS\n");
}

/* 2. test_presence_on_login: Alice login -> Bob (bạn online) nhận event login, Carol (không phải bạn) không nhận */
static void test_presence_on_login(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t req_id_seq = 0;

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    int64_t carol_id = register_user(&db, "carol", "Password123");

    /* Alice là bạn của Bob; Carol không phải bạn của Alice */
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Bob và Carol đang online */
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, carol_id, "conn-carol", 1, 1000) == SESSION_OK);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    /* Alice thực hiện auth.login */
    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);
    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\",\"data\":{\"username\":\"alice\",\"password\":\"Password123\"}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)payload, strlen(payload),
        &out, &cache_alice, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    /* Bob phải nhận được đúng 1 event presence.changed với online: true, reason: login */
    assert(g_mock_receiver.count == 1);
    assert(g_mock_receiver.events[0].target_user_id == bob_id);
    assert(strcmp(g_mock_receiver.events[0].event_type, "presence.changed") == 0);

    cJSON *evt = cJSON_ParseWithLength((const char *)g_mock_receiver.events[0].frame.data + 4,
                                       g_mock_receiver.events[0].frame.length - 4);
    assert(evt != NULL);
    cJSON *data = cJSON_GetObjectItemCaseSensitive(evt, "data");
    assert(data != NULL);
    char exp_alice_id[32];
    snprintf(exp_alice_id, sizeof(exp_alice_id), "%lld", (long long)alice_id);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "user_id")->valuestring, exp_alice_id) == 0);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data, "online")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "reason")->valuestring, "login") == 0);
    cJSON_Delete(evt);

    buffer_destroy(&out);
    clear_mock_notifications();
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    printf("2. test_presence_on_login: bạn bè online nhận sự kiện khi đăng nhập... PASS\n");
}

/* 3. test_presence_on_logout: Alice logout -> Bob nhận event offline, reason: logout */
static void test_presence_on_logout(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t req_id_seq = 0;

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Cả Alice và Bob đều đang online */
    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    /* Alice gọi auth.logout */
    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);
    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.logout\",\"request_id\":\"1\",\"data\":{}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)payload, strlen(payload),
        &out, &cache_alice, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_CLOSE_AFTER_FLUSH);

    /* Bob nhận event presence.changed với online: false, reason: logout */
    assert(g_mock_receiver.count == 1);
    assert(g_mock_receiver.events[0].target_user_id == bob_id);

    cJSON *evt = cJSON_ParseWithLength((const char *)g_mock_receiver.events[0].frame.data + 4,
                                       g_mock_receiver.events[0].frame.length - 4);
    assert(evt != NULL);
    cJSON *data = cJSON_GetObjectItemCaseSensitive(evt, "data");
    assert(data != NULL);
    char exp_alice_id[32];
    snprintf(exp_alice_id, sizeof(exp_alice_id), "%lld", (long long)alice_id);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "user_id")->valuestring, exp_alice_id) == 0);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(data, "online")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "reason")->valuestring, "logout") == 0);
    cJSON_Delete(evt);

    buffer_destroy(&out);
    clear_mock_notifications();
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    printf("3. test_presence_on_logout: bạn bè online nhận sự kiện khi đăng xuất... PASS\n");
}

/* 4. test_presence_on_connection_close: Alice gọi connection.close -> Bob nhận event offline, reason: quit */
static void test_presence_on_connection_close(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t req_id_seq = 0;

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    assert(session_manager_bind(&session_mgr, alice_id, "conn-alice", 1, 1000) == SESSION_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    /* Alice gửi connection.close */
    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);
    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"connection.close\",\"request_id\":\"1\",\"data\":{}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)payload, strlen(payload),
        &out, &cache_alice, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_CLOSE_AFTER_FLUSH);

    /* Bob nhận event presence.changed với online: false, reason: quit */
    assert(g_mock_receiver.count == 1);
    assert(g_mock_receiver.events[0].target_user_id == bob_id);

    cJSON *evt = cJSON_ParseWithLength((const char *)g_mock_receiver.events[0].frame.data + 4,
                                       g_mock_receiver.events[0].frame.length - 4);
    assert(evt != NULL);
    cJSON *data = cJSON_GetObjectItemCaseSensitive(evt, "data");
    assert(data != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(data, "online")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "reason")->valuestring, "quit") == 0);
    cJSON_Delete(evt);

    buffer_destroy(&out);
    clear_mock_notifications();
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    printf("4. test_presence_on_connection_close: bạn bè online nhận sự kiện khi client đóng kết nối... PASS\n");
}

/* 5. test_presence_on_abrupt_disconnect: Alice ngắt kết nối đột ngột -> connection_destroy phát offline (reason: eof) */
static void test_presence_on_abrupt_disconnect(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    Connection conn_alice = {0};
    assert(connection_init(&conn_alice, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn_alice, &db);
    connection_set_session_manager(&conn_alice, &session_mgr);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&session_mgr, alice_id, conn_id, conn_alice.generation, 1000) == SESSION_OK);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    /* Giả lập Alice bị ngắt kết nối đột ngột: socket đóng, connection_destroy được gọi */
    conn_alice.peer_eof = true;
    connection_destroy(&conn_alice);
    close(sockets[1]);

    /* Bob phải nhận được event presence.changed offline với reason eof */
    assert(g_mock_receiver.count == 1);
    assert(g_mock_receiver.events[0].target_user_id == bob_id);

    cJSON *evt = cJSON_ParseWithLength((const char *)g_mock_receiver.events[0].frame.data + 4,
                                       g_mock_receiver.events[0].frame.length - 4);
    assert(evt != NULL);
    cJSON *data = cJSON_GetObjectItemCaseSensitive(evt, "data");
    assert(data != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(data, "online")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(data, "reason")->valuestring, "eof") == 0);
    cJSON_Delete(evt);

    clear_mock_notifications();
    teardown_test_db(&db);
    printf("5. test_presence_on_abrupt_disconnect: bạn bè online nhận sự kiện khi ngắt kết nối đột ngột... PASS\n");
}

/* 6. test_presence_offline_friends_skipped: Bạn bè offline không nhận event và không gây lỗi */
static void test_presence_offline_friends_skipped(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t req_id_seq = 0;

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t david_id = register_user(&db, "david", "Password123");
    assert(friend_repo_create_friendship(&db, alice_id, david_id, 1000) == FRIEND_REPO_OK);

    /* David hoàn toàn offline (không bind vào session_mgr) */
    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    /* Alice login */
    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);
    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\",\"data\":{\"username\":\"alice\",\"password\":\"Password123\"}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)payload, strlen(payload),
        &out, &cache_alice, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    /* Không có notification nào được gửi vì David offline */
    assert(g_mock_receiver.count == 0);

    buffer_destroy(&out);
    clear_mock_notifications();
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    printf("6. test_presence_offline_friends_skipped: bỏ qua bạn bè đang offline an toàn... PASS\n");
}

/* 7. test_presence_unfriended_does_not_receive: Đã hủy bạn bè thì không nhận được presence */
static void test_presence_unfriended_does_not_receive(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);
    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t req_id_seq = 0;

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);
    assert(session_manager_bind(&session_mgr, bob_id, "conn-bob", 1, 1000) == SESSION_OK);

    /* Alice và Bob hủy bạn */
    assert(friend_repo_remove_friendship(&db, alice_id, bob_id) == FRIEND_REPO_OK);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    /* Alice login */
    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);
    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\",\"data\":{\"username\":\"alice\",\"password\":\"Password123\"}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)payload, strlen(payload),
        &out, &cache_alice, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    /* Bob không còn là bạn bè nên không nhận được sự kiện */
    assert(g_mock_receiver.count == 0);

    buffer_destroy(&out);
    clear_mock_notifications();
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    printf("7. test_presence_unfriended_does_not_receive: người đã hủy bạn không nhận sự kiện... PASS\n");
}

/* 8. test_presence_over_socket: Luồng TCP socket gửi nhận frame presence.changed thực tế */
static void test_presence_over_socket(void)
{
    Database db = {0};
    setup_test_db(&db);
    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    int64_t alice_id = register_user(&db, "alice", "Password123");
    int64_t bob_id = register_user(&db, "bob", "Password123");
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Socketpair của Bob */
    int bob_sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, bob_sockets) == 0);

    Connection conn_bob = {0};
    assert(connection_init(&conn_bob, bob_sockets[0]) == BUFFER_OK);
    char bob_conn_id[32];
    snprintf(bob_conn_id, sizeof(bob_conn_id), "conn-%d", bob_sockets[0]);
    assert(session_manager_bind(&session_mgr, bob_id, bob_conn_id, conn_bob.generation, 1000) == SESSION_OK);

    clear_mock_notifications();
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    /* Alice đăng nhập qua router */
    RequestCache cache_alice;
    request_cache_init(&cache_alice);
    uint64_t req_id_seq = 0;
    ByteBuffer out = {0};
    assert(buffer_init(&out, 1024) == BUFFER_OK);
    const char *payload = "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"1\",\"data\":{\"username\":\"alice\",\"password\":\"Password123\"}}";
    RouterResult res = router_handle_frame(
        (const unsigned char *)payload, strlen(payload),
        &out, &cache_alice, &req_id_seq, &db, &session_mgr, "conn-alice", 1);
    assert(res == ROUTER_OK);

    /* Enqueue frame mà mock nhận được vào connection của Bob và flush qua socket */
    assert(g_mock_receiver.count == 1);
    assert(buffer_append(&conn_bob.output, g_mock_receiver.events[0].frame.data,
                         g_mock_receiver.events[0].frame.length) == BUFFER_OK);
    assert(connection_flush(&conn_bob));

    /* Bob đọc frame từ socket của mình */
    unsigned char recv_buf[1024];
    ssize_t n_read = read(bob_sockets[1], recv_buf, sizeof(recv_buf));
    assert(n_read >= 4);

    uint32_t resp_len = ((uint32_t)recv_buf[0] << 24) |
                        ((uint32_t)recv_buf[1] << 16) |
                        ((uint32_t)recv_buf[2] << 8) |
                        (uint32_t)recv_buf[3];
    assert(resp_len == (uint32_t)(n_read - 4));

    cJSON *evt_json = cJSON_ParseWithLength((const char *)recv_buf + 4, resp_len);
    assert(evt_json != NULL);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(evt_json, "type")->valuestring, "presence.changed") == 0);
    cJSON *evt_data = cJSON_GetObjectItemCaseSensitive(evt_json, "data");
    assert(evt_data != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(evt_data, "online")));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(evt_data, "reason")->valuestring, "login") == 0);

    cJSON_Delete(evt_json);
    buffer_destroy(&out);
    clear_mock_notifications();
    connection_destroy(&conn_bob);
    close(bob_sockets[1]);
    request_cache_destroy(&cache_alice);
    teardown_test_db(&db);
    printf("8. test_presence_over_socket: luồng socket TCP gửi nhận frame sự kiện... PASS\n");
}

int main(void)
{
    printf("=== Chạy kiểm thử Module Presence & Sự kiện presence.changed (M4.8) ===\n");
    test_presence_encoder();
    test_presence_on_login();
    test_presence_on_logout();
    test_presence_on_connection_close();
    test_presence_on_abrupt_disconnect();
    test_presence_offline_friends_skipped();
    test_presence_unfriended_does_not_receive();
    test_presence_over_socket();
    printf("=== Hoàn tất: 8/8 test cases của Module Presence (M4.8) thành công! ===\n");
    return 0;
}
