#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cjson/cJSON.h>

#include "server/core/delivery.h"
#include "server/core/delivery_scheduler.h"
#include "server/core/router.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/net/connection.h"
#include "server/repos/friend_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/auth.h"
#include "server/services/messages.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#define TEST_DB_PATH "data/test_delivery_e2e.db"

static void cleanup_test_db(void)
{
    unlink(TEST_DB_PATH);
    unlink("data/test_delivery_e2e.db-wal");
    unlink("data/test_delivery_e2e.db-shm");
}

static void setup_test_db(Database *db)
{
    cleanup_test_db();
    DbResult res = db_open(TEST_DB_PATH, db);
    assert(res == DB_OK);
}

/* Helper gửi frame JSON qua socket */
static void send_client_frame(int sock, const char *json_str)
{
    uint32_t body_len = (uint32_t)strlen(json_str);
    uint32_t net_len = htonl(body_len);
    assert(send(sock, &net_len, 4, 0) == 4);
    assert(send(sock, json_str, body_len, 0) == (ssize_t)body_len);
}

/* Helper đọc 1 frame hoàn chỉnh từ socket */
static size_t read_client_frame(int sock, char *out_body, size_t max_body)
{
    uint32_t net_len = 0;
    ssize_t n = recv(sock, &net_len, 4, 0);
    if (n <= 0) return 0;
    uint32_t body_len = ntohl(net_len);
    assert(body_len < max_body);

    size_t total = 0;
    while (total < body_len) {
        ssize_t r = recv(sock, out_body + total, body_len - total, 0);
        assert(r > 0);
        total += (size_t)r;
    }
    out_body[total] = '\0';
    return total;
}

/* 1. Test Kịch bản T34: Bob offline, Alice gửi 3 tin, Bob login nhận đúng 3 tin tăng dần, ACK xong pending về 0 */
static void test_delivery_e2e_t34_offline_messages_replay(void)
{
    printf("1. test_delivery_e2e_t34_offline_messages_replay... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Alice gửi 3 tin nhắn cho Bob khi Bob offline */
    DirectMessageRecord m1 = {0}, m2 = {0}, m3 = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "10000000000000000000000000000001", "Msg 1", 1000, &m1) == MESSAGE_REPO_OK);
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "10000000000000000000000000000002", "Msg 2", 1001, &m2) == MESSAGE_REPO_OK);
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "10000000000000000000000000000003", "Msg 3", 1002, &m3) == MESSAGE_REPO_OK);

    /* Bob kết nối và login */
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    SessionManager sm;
    session_manager_init(&sm);

    Connection conn = {0};
    assert(connection_init(&conn, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &sm);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&sm, bob_id, conn_id, conn.generation, 1000) == SESSION_OK);

    Connection conns[1] = {conn};
    size_t conn_count = 1;
    DeliverySchedulerContext ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm,
        .db = &db
    };

    /* Scheduler tick: phát hiện Bob có 3 tin pending và đóng gói vào output queue */
    size_t scheduled = delivery_scheduler_tick(&ctx);
    assert(scheduled == 3);
    assert(delivery_tracker_count(&conns[0].delivery_tracker) == 3);

    /* Flush output qua socket */
    assert(connection_flush(&conns[0]) == true);
    assert(conns[0].output.length == 0);

    /* Bob ở client socket đọc tuần tự 3 frame và kiểm tra thứ tự ID tăng dần */
    char buf[4096];
    int64_t received_ids[3];
    for (int i = 0; i < 3; ++i) {
        assert(read_client_frame(sockets[1], buf, sizeof(buf)) > 0);
        cJSON *root = cJSON_Parse(buf);
        assert(root != NULL);
        assert(strcmp(cJSON_GetObjectItem(root, "type")->valuestring, "direct.message") == 0);
        cJSON *data = cJSON_GetObjectItem(root, "data");
        received_ids[i] = atoll(cJSON_GetObjectItem(data, "message_id")->valuestring);
        cJSON_Delete(root);
    }
    assert(received_ids[0] == m1.message_id);
    assert(received_ids[1] == m2.message_id);
    assert(received_ids[2] == m3.message_id);

    /* Bob gửi batch ACK cho cả 3 tin */
    char ack_req[512];
    snprintf(ack_req, sizeof(ack_req),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"10\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"},"
                                     "{\"scope\":\"direct\",\"message_id\":\"%lld\"},"
                                     "{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)m1.message_id, (long long)m2.message_id, (long long)m3.message_id);
    send_client_frame(sockets[1], ack_req);

    size_t processed = 0;
    assert(connection_receive(&conns[0], &processed) == CONNECTION_RECEIVE_OK);
    assert(processed == 1);

    /* Cả 3 tin đều có delivered_at > 0 trong CSDL */
    DirectMessageRecord check_msg;
    assert(message_repo_find_by_id(&db, m1.message_id, &check_msg) == MESSAGE_REPO_OK && check_msg.delivered_at > 0);
    assert(message_repo_find_by_id(&db, m2.message_id, &check_msg) == MESSAGE_REPO_OK && check_msg.delivered_at > 0);
    assert(message_repo_find_by_id(&db, m3.message_id, &check_msg) == MESSAGE_REPO_OK && check_msg.delivered_at > 0);

    /* Pending của Bob về 0 */
    size_t pending_left = 0;
    DirectMessageRecord pbuf[8];
    assert(message_repo_list_pending_for_recipient(&db, bob_id, 8, pbuf, &pending_left) == MESSAGE_REPO_OK);
    assert(pending_left == 0);

    connection_destroy(&conns[0]);
    close(sockets[1]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 2. Test Kịch bản T35: Tin commit khi online nhưng Bob rớt trước ACK; Alice unfriend Bob; Bob login nhận replay */
static void test_delivery_e2e_t35_unfriend_preserves_pending(void)
{
    printf("2. test_delivery_e2e_t35_unfriend_preserves_pending... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "20000000000000000000000000000001", "Msg Before Unfriend", 1000, &msg) == MESSAGE_REPO_OK);

    /* Alice unfriend Bob */
    assert(friend_repo_remove_friendship(&db, alice_id, bob_id) == FRIEND_REPO_OK);

    /* Bob login */
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    SessionManager sm;
    session_manager_init(&sm);

    Connection conns[1] = {0};
    assert(connection_init(&conns[0], sockets[0]) == BUFFER_OK);
    connection_set_db(&conns[0], &db);
    connection_set_session_manager(&conns[0], &sm);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&sm, bob_id, conn_id, conns[0].generation, 1000) == SESSION_OK);

    size_t conn_count = 1;
    DeliverySchedulerContext ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm,
        .db = &db
    };

    /* Scheduler tick: tin cũ vẫn pending và được replay cho Bob */
    size_t scheduled = delivery_scheduler_tick(&ctx);
    assert(scheduled == 1);
    assert(connection_flush(&conns[0]) == true);

    char buf[4096];
    assert(read_client_frame(sockets[1], buf, sizeof(buf)) > 0);
    cJSON *root = cJSON_Parse(buf);
    assert(root != NULL);
    assert(strcmp(cJSON_GetObjectItem(root, "type")->valuestring, "direct.message") == 0);
    cJSON *data = cJSON_GetObjectItem(root, "data");
    assert(atoll(cJSON_GetObjectItem(data, "message_id")->valuestring) == msg.message_id);
    cJSON_Delete(root);

    /* Bob gửi ACK thành công */
    char ack_req[256];
    snprintf(ack_req, sizeof(ack_req),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"20\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)msg.message_id);
    send_client_frame(sockets[1], ack_req);

    size_t processed = 0;
    assert(connection_receive(&conns[0], &processed) == CONNECTION_RECEIVE_OK);
    assert(processed == 1);

    DirectMessageRecord check_msg;
    assert(message_repo_find_by_id(&db, msg.message_id, &check_msg) == MESSAGE_REPO_OK);
    assert(check_msg.delivered_at > 0);

    /* Thử gửi tin mới bị chặn FORBIDDEN vì đã hủy kết bạn */
    DirectMessageRecord m_fail;
    assert(message_service_send_direct(&db, bob_id, "bob", alice_id,
                                       "20000000000000000000000000000002", "New blocked",
                                       conn_id, 3000, &m_fail) == MESSAGE_SERVICE_FORBIDDEN);

    connection_destroy(&conns[0]);
    close(sockets[1]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 3. Test Kịch bản T36 & T37: Timeout replay và fatal ACK timeout ngắt kết nối */
static void test_delivery_e2e_t36_t37_timeout_retry_and_fatal_disconnect(void)
{
    printf("3. test_delivery_e2e_t36_t37_timeout_retry_and_fatal_disconnect... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "30000000000000000000000000000001", "Timeout Msg", 1000, &msg) == MESSAGE_REPO_OK);

    Connection conns[1] = {0};
    assert(connection_init(&conns[0], 25) == BUFFER_OK);

    /* Lần 1: Schedule gửi tin */
    assert(delivery_scheduler_schedule_user(&conns[0], bob_id, &db, 8) == 1);
    buffer_consume(&conns[0].output, conns[0].output.length);
    conns[0].output_offset = 0;
    delivery_tracker_mark_flushed(&conns[0].delivery_tracker, 1000);

    /* Quá hạn lần 1 -> Retry lần 2 (T36) */
    bool fatal = false;
    assert(delivery_scheduler_retry_user(&conns[0], bob_id, &db, 16500, 8, &fatal) == 1);
    assert(!fatal);
    buffer_consume(&conns[0].output, conns[0].output.length);
    conns[0].output_offset = 0;
    delivery_tracker_mark_flushed(&conns[0].delivery_tracker, 17000);

    /* Quá hạn lần 2 -> Retry lần 3 */
    assert(delivery_scheduler_retry_user(&conns[0], bob_id, &db, 32500, 8, &fatal) == 1);
    assert(!fatal);
    buffer_consume(&conns[0].output, conns[0].output.length);
    conns[0].output_offset = 0;
    delivery_tracker_mark_flushed(&conns[0].delivery_tracker, 33000);

    /* Quá hạn lần 3 (sau 3 lần gửi vẫn không nhận được ACK -> T37 Fatal Timeout) */
    assert(delivery_scheduler_retry_user(&conns[0], bob_id, &db, 48500, 8, &fatal) == 0);
    assert(fatal == true);
    assert(connection_delivery_fatal_timed_out(&conns[0]) == true);

    /* Tin nhắn trong CSDL KHÔNG bị xóa, vẫn còn pending để giao lại khi reconnect */
    DirectMessageRecord check_msg;
    assert(message_repo_find_by_id(&db, msg.message_id, &check_msg) == MESSAGE_REPO_OK);
    assert(check_msg.delivered_at == 0);

    connection_destroy(&conns[0]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 4. Test Kịch bản T38: Server restart sau commit trước push & scenario crash trước ACK commit */
static void test_delivery_e2e_t38_server_restart_recovery(void)
{
    printf("4. test_delivery_e2e_t38_server_restart_recovery... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Tin 1 đã được gửi và ACK commit thành công */
    DirectMessageRecord m1 = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "40000000000000000000000000000001", "Committed Msg", 1000, &m1) == MESSAGE_REPO_OK);
    assert(message_repo_mark_delivered(&db, m1.message_id, bob_id, 1500) == MESSAGE_REPO_OK);

    /* Tin 2 đã được lưu vào CSDL nhưng server bị crash trước khi push hoặc trước khi ACK */
    DirectMessageRecord m2 = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "40000000000000000000000000000002", "Uncommitted Msg", 2000, &m2) == MESSAGE_REPO_OK);

    /* Giả lập crash: đóng database, xóa toàn bộ RAM state */
    db_close(&db);

    /* Server khởi động lại (restart recovery): mở lại database */
    DbResult dres = db_open(TEST_DB_PATH, &db);
    assert(dres == DB_OK);

    SessionManager sm;
    session_manager_init(&sm);

    Connection conns[1] = {0};
    assert(connection_init(&conns[0], 26) == BUFFER_OK);
    connection_set_db(&conns[0], &db);
    connection_set_session_manager(&conns[0], &sm);

    assert(session_manager_bind(&sm, bob_id, "conn-26", conns[0].generation, 3000) == SESSION_OK);

    size_t conn_count = 1;
    DeliverySchedulerContext ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm,
        .db = &db
    };

    /* Sau restart, scheduler quét pending: CHỈ replay tin 2, tin 1 đã ACK không replay */
    size_t scheduled = delivery_scheduler_tick(&ctx);
    assert(scheduled == 1);
    assert(delivery_tracker_count(&conns[0].delivery_tracker) == 1);

    DeliveryInFlightSlot slot = {0};
    assert(delivery_tracker_get_slot(&conns[0].delivery_tracker, m2.message_id, "direct", &slot) == DELIVERY_OK);
    assert(slot.message_id == m2.message_id);

    /* Tin 1 không có trong in-flight tracker */
    assert(delivery_tracker_has_message(&conns[0].delivery_tracker, m1.message_id, "direct") == false);

    connection_destroy(&conns[0]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 5. Test Kịch bản T39: Backlog lớn (40 tin pending), quota 8 tin/lượt, in-flight trần 32 */
static void test_delivery_e2e_t39_large_backlog_and_quota(void)
{
    printf("5. test_delivery_e2e_t39_large_backlog_and_quota... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Tạo 40 tin pending trong CSDL cho Bob */
    for (int i = 0; i < 40; ++i) {
        char cid[33];
        snprintf(cid, sizeof(cid), "5000000000000000000000000000%04x", (unsigned)i);
        DirectMessageRecord r = {0};
        assert(message_repo_insert_direct(&db, alice_id, bob_id, cid, "Backlog msg", 1000 + i, &r) == MESSAGE_REPO_OK);
    }

    SessionManager sm;
    session_manager_init(&sm);

    Connection conns[1] = {0};
    assert(connection_init(&conns[0], 27) == BUFFER_OK);
    connection_set_db(&conns[0], &db);
    connection_set_session_manager(&conns[0], &sm);

    assert(session_manager_bind(&sm, bob_id, "conn-27", conns[0].generation, 1000) == SESSION_OK);

    size_t conn_count = 1;
    DeliverySchedulerContext ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm,
        .db = &db
    };

    /* Lượt 1: Chỉ giao tối đa 8 tin */
    size_t s1 = delivery_scheduler_tick(&ctx);
    assert(s1 == 8);
    assert(delivery_tracker_count(&conns[0].delivery_tracker) == 8);

    /* Bob ACK 8 tin đầu */
    for (int i = 0; i < 8; ++i) {
        int64_t mid = (int64_t)(i + 1);
        assert(message_repo_mark_delivered(&db, mid, bob_id, 2000) == MESSAGE_REPO_OK);
        assert(delivery_tracker_on_ack(&conns[0].delivery_tracker, mid, "direct") == true);
    }
    assert(delivery_tracker_count(&conns[0].delivery_tracker) == 0);

    /* Lượt 2: Giao tiếp 8 tin tiếp theo */
    size_t s2 = delivery_scheduler_tick(&ctx);
    assert(s2 == 8);
    assert(delivery_tracker_count(&conns[0].delivery_tracker) == 8);

    connection_destroy(&conns[0]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 6. Test Kịch bản T11 / D08: Demo Offline Messaging luồng socket hoàn chỉnh */
static void test_delivery_e2e_t11_d08_demo_flow(void)
{
    printf("6. test_delivery_e2e_t11_d08_demo_flow... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager sm;
    session_manager_init(&sm);

    UserRecord alice, bob;
    assert(auth_service_register(&db, "alice", "Password123", 11, "conn-test", 1000, &alice) == AUTH_SERVICE_OK);
    assert(auth_service_register(&db, "bob", "Password123", 11, "conn-test", 1001, &bob) == AUTH_SERVICE_OK);
    assert(friend_repo_create_friendship(&db, alice.user_id, bob.user_id, 1002) == FRIEND_REPO_OK);

    /* Alice online gửi tin khi Bob offline */
    DirectMessageRecord stored_msg = {0};
    MessageServiceResult sres = message_service_send_direct(&db, alice.user_id, "alice", bob.user_id,
                                                           "60000000000000000000000000000001",
                                                           "Hello Bob, are you there?",
                                                           "conn-alice", 1005, &stored_msg);
    assert(sres == MESSAGE_SERVICE_OK);
    /* Tin nhắn được lưu bền vững vào CSDL, delivered_at = 0 */
    assert(stored_msg.delivered_at == 0);

    /* Bob online (kết nối socket TCP và login) */
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);

    Connection conns[1] = {0};
    assert(connection_init(&conns[0], sockets[0]) == BUFFER_OK);
    connection_set_db(&conns[0], &db);
    connection_set_session_manager(&conns[0], &sm);

    char bob_conn_id[32];
    snprintf(bob_conn_id, sizeof(bob_conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&sm, bob.user_id, bob_conn_id, conns[0].generation, 1010) == SESSION_OK);

    size_t conn_count = 1;
    DeliverySchedulerContext ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm,
        .db = &db
    };

    /* Server event loop tick: tự động đẩy event direct.message tới Bob */
    size_t scheduled = delivery_scheduler_tick(&ctx);
    assert(scheduled == 1);
    assert(connection_flush(&conns[0]) == true);

    /* Bob nhận event từ socket */
    char frame_buf[4096];
    assert(read_client_frame(sockets[1], frame_buf, sizeof(frame_buf)) > 0);
    cJSON *event = cJSON_Parse(frame_buf);
    assert(event != NULL);
    assert(strcmp(cJSON_GetObjectItem(event, "type")->valuestring, "direct.message") == 0);
    cJSON *data = cJSON_GetObjectItem(event, "data");
    assert(strcmp(cJSON_GetObjectItem(data, "text")->valuestring, "Hello Bob, are you there?") == 0);
    cJSON_Delete(event);

    /* Bob tự động phản hồi ACK */
    char ack_payload[256];
    snprintf(ack_payload, sizeof(ack_payload),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"88\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)stored_msg.message_id);
    send_client_frame(sockets[1], ack_payload);

    size_t processed = 0;
    assert(connection_receive(&conns[0], &processed) == CONNECTION_RECEIVE_OK);
    assert(processed == 1);

    /* Tin nhắn được cập nhật delivered_at trong CSDL */
    DirectMessageRecord final_msg;
    assert(message_repo_find_by_id(&db, stored_msg.message_id, &final_msg) == MESSAGE_REPO_OK);
    assert(final_msg.delivered_at > 0);

    connection_destroy(&conns[0]);
    close(sockets[1]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

int main(void)
{
    puts("=== Chạy kiểm thử Tích hợp End-to-End Delivery Replay & Offline Messaging (M6.4) ===");
    test_delivery_e2e_t34_offline_messages_replay();
    test_delivery_e2e_t35_unfriend_preserves_pending();
    test_delivery_e2e_t36_t37_timeout_retry_and_fatal_disconnect();
    test_delivery_e2e_t38_server_restart_recovery();
    test_delivery_e2e_t39_large_backlog_and_quota();
    test_delivery_e2e_t11_d08_demo_flow();
    puts("=== Hoàn tất: 6/6 kịch bản End-to-End của Module Delivery (M6.4) thành công! ===");
    return 0;
}
