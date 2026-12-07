#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <errno.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "server/core/delivery.h"
#include "server/core/delivery_scheduler.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/net/connection.h"
#include "server/repos/friend_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/messages.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#define TEST_DB_PATH "data/test_delivery_retry.db"

static void cleanup_test_db(void)
{
    unlink(TEST_DB_PATH);
    unlink("data/test_delivery_retry.db-wal");
    unlink("data/test_delivery_retry.db-shm");
}

static void setup_test_db(Database *db)
{
    cleanup_test_db();
    DbResult res = db_open(TEST_DB_PATH, db);
    assert(res == DB_OK);
}

/* 1. Test slot chưa quá hạn 15s thì không retry */
static void test_delivery_retry_not_expired(void)
{
    printf("1. test_delivery_retry_not_expired: slot chưa hết 15s thì không retry... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "11111111111111111111111111111111", "Hello Bob", 1000, &msg) == MESSAGE_REPO_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 10) == BUFFER_OK);

    /* Schedule lần đầu cho Bob */
    size_t s = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(s == 1);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 1);

    /* Giả lập flush qua TCP tại mốc t = 1000ms */
    int64_t flush_time_ms = 1000;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, flush_time_ms);

    /* Tại t = 5000ms (chưa quá deadline 1000 + 15000 = 16000ms) */
    int64_t current_time_ms = 5000;
    bool fatal = false;
    size_t retried = delivery_scheduler_retry_user(&conn, bob_id, &db, current_time_ms, 8, &fatal);
    assert(retried == 0);
    assert(!fatal);
    assert(!connection_delivery_fatal_timed_out(&conn));

    /* Slot vẫn ở trạng thái AWAITING_ACK với attempts = 1 */
    DeliveryInFlightSlot slot = {0};
    assert(delivery_tracker_get_slot(&conn.delivery_tracker, msg.message_id, "direct", &slot) == DELIVERY_OK);
    assert(slot.state == DELIVERY_SLOT_AWAITING_ACK);
    assert(slot.attempts == 1);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 2. Test re-send frame và tăng attempts từ 1 lên 2 khi quá hạn 15s */
static void test_delivery_retry_resends_frame_and_increments_attempts(void)
{
    printf("2. test_delivery_retry_resends_frame_and_increments_attempts... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "22222222222222222222222222222222", "Hello Retry", 1000, &msg) == MESSAGE_REPO_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 11) == BUFFER_OK);

    assert(delivery_scheduler_schedule_user(&conn, bob_id, &db, 8) == 1);
    /* Giả lập socket flush hoàn tất đợt 1 */
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, 1000);

    /* Quá hạn 15 giây (t = 16500ms > 16000ms) */
    int64_t now_ms = 16500;
    bool fatal = false;
    size_t retried = delivery_scheduler_retry_user(&conn, bob_id, &db, now_ms, 8, &fatal);
    assert(retried == 1);
    assert(!fatal);
    assert(!conn.delivery_fatal_timeout);

    /* Output queue phải có 1 frame retry mới được thêm vào */
    assert(conn.output.length > 0);

    /* Trạng thái slot phải chuyển về QUEUED và attempts tăng lên 2 */
    DeliveryInFlightSlot slot = {0};
    assert(delivery_tracker_get_slot(&conn.delivery_tracker, msg.message_id, "direct", &slot) == DELIVERY_OK);
    assert(slot.state == DELIVERY_SLOT_QUEUED);
    assert(slot.attempts == 2);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 3. Test Kịch bản T36: Retry lần 2 sau timeout và nhận ACK thành công */
static void test_delivery_retry_flushed_and_ack_success(void)
{
    printf("3. test_delivery_retry_flushed_and_ack_success (T36)... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "33333333333333333333333333333333", "Message T36", 1000, &msg) == MESSAGE_REPO_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 12) == BUFFER_OK);

    assert(delivery_scheduler_schedule_user(&conn, bob_id, &db, 8) == 1);
    /* Giả lập flush lần 1 tại t = 1000 */
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, 1000);

    /* Timeout lần 1 -> server retry lần 2 tại t = 16500 */
    bool fatal = false;
    assert(delivery_scheduler_retry_user(&conn, bob_id, &db, 16500, 8, &fatal) == 1);
    assert(!fatal);

    /* Giả lập flush lần 2 thành công tại t = 17000 */
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, 17000);

    /* Bob gửi delivery.ack cho msg.message_id */
    assert(message_repo_mark_delivered(&db, msg.message_id, bob_id, 18000) == MESSAGE_REPO_OK);

    /* Tracker nhận ACK giải phóng slot */
    assert(delivery_tracker_on_ack(&conn.delivery_tracker, msg.message_id, "direct") == true);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 0);

    /* CSDL đã commit delivered_at > 0 */
    DirectMessageRecord check_msg = {0};
    assert(message_repo_find_by_id(&db, msg.message_id, &check_msg) == MESSAGE_REPO_OK);
    assert(check_msg.delivered_at == 18000);

    /* Tua thời gian tiếp đến t = 35000: Không còn retry nào */
    assert(delivery_scheduler_retry_user(&conn, bob_id, &db, 35000, 8, &fatal) == 0);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 4. Test backpressure >= 256 KiB tạm dừng retry */
static void test_delivery_retry_backpressure_pauses_retry(void)
{
    printf("4. test_delivery_retry_backpressure_pauses_retry... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "44444444444444444444444444444444", "Backpressure test", 1000, &msg) == MESSAGE_REPO_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 13) == BUFFER_OK);

    /* Cấp phát buffer lên hard-cap (1 MiB) */
    buffer_destroy(&conn.output);
    assert(buffer_init(&conn.output, CHAT_DELIVERY_OUTPUT_HARD_CAP_BYTES) == BUFFER_OK);

    assert(delivery_scheduler_schedule_user(&conn, bob_id, &db, 8) == 1);
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, 1000);

    /* Làm nghẽn output queue >= 256 KiB */
    unsigned char dummy[1024];
    memset(dummy, 'X', sizeof(dummy));
    while (conn.output.length < CHAT_DELIVERY_OUTPUT_HIGH_WATER_BYTES) {
        assert(buffer_append(&conn.output, dummy, sizeof(dummy)) == BUFFER_OK);
    }

    /* Đã quá hạn 15s (t = 16500) nhưng output queue nghẽn -> hoãn retry */
    bool fatal = false;
    size_t retried = delivery_scheduler_retry_user(&conn, bob_id, &db, 16500, 8, &fatal);
    assert(retried == 0);
    assert(!fatal);

    /* Xả output queue */
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;

    /* Bây giờ retry tiếp tục thành công */
    retried = delivery_scheduler_retry_user(&conn, bob_id, &db, 16500, 8, &fatal);
    assert(retried == 1);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 5. Test tự động giải phóng slot nếu tin nhắn đã được CSDL ghi nhận delivered_at */
static void test_delivery_retry_clears_slot_if_db_already_delivered(void)
{
    printf("5. test_delivery_retry_clears_slot_if_db_already_delivered... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "55555555555555555555555555555555", "Delivered check", 1000, &msg) == MESSAGE_REPO_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 14) == BUFFER_OK);

    assert(delivery_scheduler_schedule_user(&conn, bob_id, &db, 8) == 1);
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, 1000);

    /* Giả lập trong CSDL tin nhắn đã được ACK bởi một kênh khác */
    assert(message_repo_mark_delivered(&db, msg.message_id, bob_id, 5000) == MESSAGE_REPO_OK);

    /* Hết hạn 15s -> scheduler kiểm tra DB và tự động giải phóng slot, không gửi retry */
    bool fatal = false;
    size_t retried = delivery_scheduler_retry_user(&conn, bob_id, &db, 16500, 8, &fatal);
    assert(retried == 0);
    assert(!fatal);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 0);
    assert(conn.output.length == 0);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 6. Test Kịch bản T37: Hết hạn sau 3 lần gửi (attempts=3) kích hoạt fatal timeout */
static void test_delivery_fatal_timeout_after_3_attempts(void)
{
    printf("6. test_delivery_fatal_timeout_after_3_attempts (T37)... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "66666666666666666666666666666666", "Fatal T37 test", 1000, &msg) == MESSAGE_REPO_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 15) == BUFFER_OK);

    /* Lần 1: Schedule gửi tin đầu tiên (attempts = 1) */
    assert(delivery_scheduler_schedule_user(&conn, bob_id, &db, 8) == 1);
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, 1000);

    /* Quá hạn lần 1 tại t = 16500 -> Retry lần 2 (attempts = 2) */
    bool fatal = false;
    assert(delivery_scheduler_retry_user(&conn, bob_id, &db, 16500, 8, &fatal) == 1);
    assert(!fatal);
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, 17000);

    /* Quá hạn lần 2 tại t = 32500 -> Retry lần 3 (attempts = 3) */
    assert(delivery_scheduler_retry_user(&conn, bob_id, &db, 32500, 8, &fatal) == 1);
    assert(!fatal);
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;
    delivery_tracker_mark_flushed(&conn.delivery_tracker, 33000);

    /* Quá hạn lần 3 tại t = 48500 (15s sau lần 3) mà Bob vẫn KHÔNG ACK -> Fatal Timeout! */
    size_t s = delivery_scheduler_retry_user(&conn, bob_id, &db, 48500, 8, &fatal);
    assert(s == 0);
    assert(fatal == true);
    assert(conn.delivery_fatal_timeout == true);
    assert(connection_delivery_fatal_timed_out(&conn) == true);

    /* Tin nhắn trong CSDL KHÔNG bị xóa, delivered_at vẫn là NULL (pending để giao lại khi reconnect) */
    DirectMessageRecord check_msg = {0};
    assert(message_repo_find_by_id(&db, msg.message_id, &check_msg) == MESSAGE_REPO_OK);
    assert(check_msg.delivered_at == 0);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 7. Test delivery_scheduler_tick ưu tiên retry tin quá hạn trước khi gửi tin pending mới */
static void test_delivery_scheduler_tick_prioritizes_retry(void)
{
    printf("7. test_delivery_scheduler_tick_prioritizes_retry... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Chèn 3 tin nhắn cho Bob */
    DirectMessageRecord m1 = {0}, m2 = {0}, m3 = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "77777777777777777777777777770001", "Old Msg 1", 1000, &m1) == MESSAGE_REPO_OK);
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "77777777777777777777777777770002", "Pending Msg 2", 1001, &m2) == MESSAGE_REPO_OK);
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "77777777777777777777777777770003", "Pending Msg 3", 1002, &m3) == MESSAGE_REPO_OK);

    SessionManager sm;
    session_manager_init(&sm);

    Connection conns[1] = {0};
    assert(connection_init(&conns[0], 16) == BUFFER_OK);
    assert(session_manager_bind(&sm, bob_id, "conn-16", conns[0].generation, 1000) == SESSION_OK);

    /* Thiết lập tin m1 đã gửi trước đó và đang AWAITING_ACK quá hạn */
    delivery_tracker_add(&conns[0].delivery_tracker, m1.message_id, "direct", 1);
    /* Giả lập deadline ACK của m1 đã qua */
    conns[0].delivery_tracker.slots[0].state = DELIVERY_SLOT_AWAITING_ACK;
    conns[0].delivery_tracker.slots[0].ack_deadline_ms = 1000;
    conns[0].delivery_cursor_message_id = m1.message_id;

    size_t conn_count = 1;
    DeliverySchedulerContext ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm,
        .db = &db
    };

    /* Chạy tick: scheduler sẽ retry m1 trước, sau đó schedule m2 và m3 */
    size_t total = delivery_scheduler_tick(&ctx);
    /* m1 được retry + m2, m3 pending mới được schedule -> tổng = 3 */
    assert(total == 3);

    /* Slot 0 (m1) đã được retry: attempts = 2 */
    DeliveryInFlightSlot s1 = {0};
    assert(delivery_tracker_get_slot(&conns[0].delivery_tracker, m1.message_id, "direct", &s1) == DELIVERY_OK);
    assert(s1.attempts == 2);

    /* Slot cho m2 và m3 có attempts = 1 */
    DeliveryInFlightSlot s2 = {0}, s3 = {0};
    assert(delivery_tracker_get_slot(&conns[0].delivery_tracker, m2.message_id, "direct", &s2) == DELIVERY_OK);
    assert(s2.attempts == 1);
    assert(delivery_tracker_get_slot(&conns[0].delivery_tracker, m3.message_id, "direct", &s3) == DELIVERY_OK);
    assert(s3.attempts == 1);

    connection_destroy(&conns[0]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 8. Test luồng TCP socketpair gửi nhận retry frame và ACK qua wire protocol */
static void test_delivery_retry_over_socket(void)
{
    printf("8. test_delivery_retry_over_socket: TCP socketpair retry & ACK... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "88888888888888888888888888888888", "Socket Retry Msg", 1000, &msg) == MESSAGE_REPO_OK);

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

    /* 1. Schedule đợt đầu */
    assert(delivery_scheduler_schedule_user(&conn, bob_id, &db, 8) == 1);
    /* Flush frame 1 qua socket */
    assert(connection_flush(&conn) == true);
    assert(conn.output.length == 0);

    /* 2. Client đọc frame 1 từ sockets[1] nhưng không gửi ACK */
    unsigned char frame1_buf[4096];
    ssize_t n1 = recv(sockets[1], frame1_buf, sizeof(frame1_buf), 0);
    assert(n1 > 0);

    /* 3. Server quá hạn 15s -> Retry lần 2 */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 + 20000; /* +20s */

    bool fatal = false;
    assert(delivery_scheduler_retry_user(&conn, bob_id, &db, now_ms, 8, &fatal) == 1);
    assert(!fatal);

    /* Flush frame retry qua socket */
    assert(connection_flush(&conn) == true);

    /* 4. Client nhận frame retry từ sockets[1] */
    unsigned char frame2_buf[4096];
    ssize_t n2 = recv(sockets[1], frame2_buf, sizeof(frame2_buf), 0);
    assert(n2 > 0);

    /* 5. Client gửi delivery.ack cho server */
    char ack_req[256];
    snprintf(ack_req, sizeof(ack_req),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"100\","
             "\"data\":{\"messages\":[{\"scope\":\"direct\",\"message_id\":\"%lld\"}]}}",
             (long long)msg.message_id);

    uint32_t body_len = (uint32_t)strlen(ack_req);
    uint32_t net_len = htonl(body_len);
    assert(send(sockets[1], &net_len, 4, 0) == 4);
    assert(send(sockets[1], ack_req, body_len, 0) == (ssize_t)body_len);

    /* Server đọc và xử lý frame ACK */
    size_t processed = 0;
    assert(connection_receive(&conn, &processed) == CONNECTION_RECEIVE_OK);
    assert(processed == 1);

    /* CSDL đã commit delivered_at > 0 */
    DirectMessageRecord check_msg = {0};
    assert(message_repo_find_by_id(&db, msg.message_id, &check_msg) == MESSAGE_REPO_OK);
    assert(check_msg.delivered_at > 0);

    connection_destroy(&conn);
    close(sockets[1]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

int main(void)
{
    puts("=== Chạy kiểm thử Module Delivery Retry & ACK Timer (M6.3) ===");
    test_delivery_retry_not_expired();
    test_delivery_retry_resends_frame_and_increments_attempts();
    test_delivery_retry_flushed_and_ack_success();
    test_delivery_retry_backpressure_pauses_retry();
    test_delivery_retry_clears_slot_if_db_already_delivered();
    test_delivery_fatal_timeout_after_3_attempts();
    test_delivery_scheduler_tick_prioritizes_retry();
    test_delivery_retry_over_socket();
    puts("=== Hoàn tất: 8/8 test cases của Module Delivery Retry (M6.3) thành công! ===");
    return 0;
}
