#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "server/core/delivery_scheduler.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/net/connection.h"
#include "server/repos/friend_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "shared/frame.h"
#include "shared/protocol.h"

static const char *TEST_DB_PATH = "data/test_delivery_scheduler.db";

static void cleanup_test_db(void)
{
    unlink(TEST_DB_PATH);
    char wal_path[128];
    snprintf(wal_path, sizeof(wal_path), "%s-wal", TEST_DB_PATH);
    unlink(wal_path);
    char shm_path[128];
    snprintf(shm_path, sizeof(shm_path), "%s-shm", TEST_DB_PATH);
    unlink(shm_path);
}

static void test_delivery_scheduler_unauthenticated_or_closed_skipped(void)
{
    printf("1. test_delivery_scheduler_unauthenticated_or_closed_skipped... ");
    cleanup_test_db();
    Database db = {0};
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 10) == BUFFER_OK);

    /* Tham số không hợp lệ */
    assert(delivery_scheduler_schedule_user(NULL, 1, &db, 8) == 0);
    assert(delivery_scheduler_schedule_user(&conn, 0, &db, 8) == 0);
    assert(delivery_scheduler_schedule_user(&conn, 1, NULL, 8) == 0);

    /* Connection đóng */
    conn.close_after_flush = true;
    assert(delivery_scheduler_schedule_user(&conn, 1, &db, 8) == 0);
    conn.close_after_flush = false;

    conn.peer_eof = true;
    assert(delivery_scheduler_schedule_user(&conn, 1, &db, 8) == 0);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_delivery_scheduler_empty_pending(void)
{
    printf("2. test_delivery_scheduler_empty_pending: không có tin pending thì không schedule... ");
    cleanup_test_db();
    Database db = {0};
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 11) == BUFFER_OK);

    /* User 1 không có tin nhắn nào trong DB */
    size_t scheduled = delivery_scheduler_schedule_user(&conn, 1, &db, 8);
    assert(scheduled == 0);
    assert(conn.output.length == 0);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 0);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_delivery_scheduler_schedule_pending_success(void)
{
    printf("3. test_delivery_scheduler_schedule_pending_success: offline replay thành công... ");
    cleanup_test_db();
    Database db = {0};
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    /* Tạo hai user Alice và Bob */
    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Alice gửi 3 tin nhắn cho Bob khi Bob đang offline */
    DirectMessageRecord msg1 = {0}, msg2 = {0}, msg3 = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "11111111111111111111111111111111", "Hello Bob 1", 1001, &msg1) == MESSAGE_REPO_OK);
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "22222222222222222222222222222222", "Hello Bob 2", 1002, &msg2) == MESSAGE_REPO_OK);
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "33333333333333333333333333333333", "Hello Bob 3", 1003, &msg3) == MESSAGE_REPO_OK);

    /* Bob kết nối vào server */
    Connection conn = {0};
    assert(connection_init(&conn, 12) == BUFFER_OK);

    size_t scheduled = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(scheduled == 3);
    assert(conn.output.length > 0);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 3);
    assert(delivery_tracker_has_message(&conn.delivery_tracker, msg1.message_id, "direct"));
    assert(delivery_tracker_has_message(&conn.delivery_tracker, msg2.message_id, "direct"));
    assert(delivery_tracker_has_message(&conn.delivery_tracker, msg3.message_id, "direct"));

    /* Kiểm tra frame trong output là đúng chuẩn direct.message */
    FrameView view = {0};
    assert(frame_peek(&conn.output, &view) == FRAME_OK);
    assert(view.length > 0);

    cJSON *doc = cJSON_ParseWithLength((const char *)view.body, view.length);
    assert(doc != NULL);
    const cJSON *kind = cJSON_GetObjectItemCaseSensitive(doc, "kind");
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(doc, "type");
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(doc, "data");
    assert(kind != NULL && strcmp(kind->valuestring, "event") == 0);
    assert(type != NULL && strcmp(type->valuestring, "direct.message") == 0);
    assert(data != NULL && cJSON_IsObject(data));
    const cJSON *mid = cJSON_GetObjectItemCaseSensitive(data, "message_id");
    assert(mid != NULL && cJSON_IsString(mid));
    cJSON_Delete(doc);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_delivery_scheduler_quota_8_per_user(void)
{
    printf("4. test_delivery_scheduler_quota_8_per_user: giới hạn tối đa 8 tin/lượt... ");
    cleanup_test_db();
    Database db = {0};
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Chèn 15 tin nhắn pending */
    for (int i = 0; i < 15; ++i) {
        char cid[33];
        snprintf(cid, sizeof(cid), "1000000000000000000000000000%04x", (unsigned)i);
        DirectMessageRecord rec = {0};
        assert(message_repo_insert_direct(&db, alice_id, bob_id, cid, "test quota", 1000 + i, &rec) == MESSAGE_REPO_OK);
    }

    Connection conn = {0};
    assert(connection_init(&conn, 13) == BUFFER_OK);

    /* Lượt 1: chỉ schedule đúng 8 tin */
    size_t s1 = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(s1 == 8);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 8);

    /* Lượt 2: tiếp tục schedule tối đa 8 tin (còn lại 7 tin trong DB) */
    size_t s2 = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(s2 == 7);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 15);

    /* Lượt 3: hết tin pending -> schedule 0 */
    size_t s3 = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(s3 == 0);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 15);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_delivery_scheduler_inflight_32_cap(void)
{
    printf("5. test_delivery_scheduler_inflight_32_cap: trần 32 in-flight và mở slot khi ACK... ");
    cleanup_test_db();
    Database db = {0};
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Chèn 40 tin nhắn pending vào DB */
    DirectMessageRecord first_msgs[40];
    for (int i = 0; i < 40; ++i) {
        char cid[33];
        snprintf(cid, sizeof(cid), "2000000000000000000000000000%04x", (unsigned)i);
        assert(message_repo_insert_direct(&db, alice_id, bob_id, cid, "cap body", 1000 + i, &first_msgs[i]) == MESSAGE_REPO_OK);
    }

    Connection conn = {0};
    assert(connection_init(&conn, 14) == BUFFER_OK);

    /* Quét 4 lần x 8 = 32 tin -> lấp đầy cửa sổ in-flight */
    for (int batch = 0; batch < 4; ++batch) {
        size_t s = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
        assert(s == 8);
    }
    assert(delivery_tracker_count(&conn.delivery_tracker) == 32);
    assert(delivery_tracker_is_full(&conn.delivery_tracker));

    /* Lần gọi thứ 5: cửa sổ in-flight đã đầy -> không gửi thêm tin thứ 33 */
    size_t s_overflow = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(s_overflow == 0);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 32);

    /* Client gửi ACK cho 5 tin đầu tiên */
    for (int i = 0; i < 5; ++i) {
        assert(message_repo_mark_delivered(&db, first_msgs[i].message_id, bob_id, 2000) == MESSAGE_REPO_OK);
        assert(delivery_tracker_on_ack(&conn.delivery_tracker, first_msgs[i].message_id, "direct"));
    }
    assert(delivery_tracker_count(&conn.delivery_tracker) == 27);
    assert(delivery_tracker_available_slots(&conn.delivery_tracker) == 5);

    /* Scheduler chạy lại: mở đúng 5 slot cho 5 tin tiếp theo! */
    size_t s_freed = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(s_freed == 5);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 32);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_delivery_scheduler_backpressure_high_water(void)
{
    printf("6. test_delivery_scheduler_backpressure_high_water: dừng replay khi output >= 256 KiB... ");
    cleanup_test_db();
    Database db = {0};
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg1 = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "99999999999999999999999999999999", "Pending Msg", 1000, &msg1) == MESSAGE_REPO_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 15) == BUFFER_OK);

    /* Cấp phát lại output buffer lên hard cap (1 MiB) để chứa được dữ liệu vượt ngưỡng high-water (256 KiB) */
    buffer_destroy(&conn.output);
    assert(buffer_init(&conn.output, CHAT_DELIVERY_OUTPUT_HARD_CAP_BYTES) == BUFFER_OK);

    /* Giả lập output queue của Bob đang bị nghẽn (chứa >= 256 KiB dữ liệu) */
    unsigned char dummy[1024];
    memset(dummy, 'A', sizeof(dummy));
    while (conn.output.length < CHAT_DELIVERY_OUTPUT_HIGH_WATER_BYTES) {
        assert(buffer_append(&conn.output, dummy, sizeof(dummy)) == BUFFER_OK);
    }
    assert(conn.output.length >= CHAT_DELIVERY_OUTPUT_HIGH_WATER_BYTES);

    /* Scheduler kiểm tra backpressure: dừng replay, trả về 0 */
    size_t s = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(s == 0);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 0);

    /* Giả lập output đã được flush xuống dưới ngưỡng high-water */
    buffer_consume(&conn.output, conn.output.length);
    conn.output_offset = 0;
    assert(conn.output.length == 0);

    /* Bây giờ scheduler tiếp tục giao tin bình thường */
    s = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(s == 1);
    assert(delivery_tracker_count(&conn.delivery_tracker) == 1);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_delivery_scheduler_skip_already_inflight(void)
{
    printf("7. test_delivery_scheduler_skip_already_inflight: không phát lặp tin đang in-flight... ");
    cleanup_test_db();
    Database db = {0};
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    DirectMessageRecord msg1 = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "88888888888888888888888888888888", "Pending Msg", 1000, &msg1) == MESSAGE_REPO_OK);

    Connection conn = {0};
    assert(connection_init(&conn, 16) == BUFFER_OK);

    /* Thêm trước msg1 vào in-flight tracker */
    assert(delivery_tracker_add(&conn.delivery_tracker, msg1.message_id, "direct", 1) == DELIVERY_OK);

    /* Scheduler quét DB: thấy msg1 vẫn pending trong DB nhưng đã in-flight -> bỏ qua */
    size_t s = delivery_scheduler_schedule_user(&conn, bob_id, &db, 8);
    assert(s == 0);
    assert(conn.output.length == 0);

    connection_destroy(&conn);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_delivery_scheduler_tick_fairness_and_loop_budget(void)
{
    printf("8. test_delivery_scheduler_tick_fairness_and_loop_budget: công bằng giữa các user... ");
    cleanup_test_db();
    Database db = {0};
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0, carol_id = 0;
    assert(user_repo_create(&db, "alice", "hash12345", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash12345", 1000, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "carol", "hash12345", 1000, &carol_id) == USER_REPO_OK);

    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, carol_id, 1000) == FRIEND_REPO_OK);

    /* Chèn 10 tin pending cho Bob và 10 tin pending cho Carol */
    for (int i = 0; i < 10; ++i) {
        char cid_b[33], cid_c[33];
        snprintf(cid_b, sizeof(cid_b), "3000000000000000000000000000%04x", (unsigned)i);
        snprintf(cid_c, sizeof(cid_c), "4000000000000000000000000000%04x", (unsigned)i);
        DirectMessageRecord r1 = {0}, r2 = {0};
        assert(message_repo_insert_direct(&db, alice_id, bob_id, cid_b, "body b", 1000 + i, &r1) == MESSAGE_REPO_OK);
        assert(message_repo_insert_direct(&db, alice_id, carol_id, cid_c, "body c", 1000 + i, &r2) == MESSAGE_REPO_OK);
    }

    /* Thiết lập SessionManager và 2 Connection */
    SessionManager sm;
    session_manager_init(&sm);

    Connection conns[2] = {0};
    assert(connection_init(&conns[0], 20) == BUFFER_OK);
    assert(connection_init(&conns[1], 21) == BUFFER_OK);

    assert(session_manager_bind(&sm, bob_id, "conn-20", conns[0].generation, 1000) == SESSION_OK);
    assert(session_manager_bind(&sm, carol_id, "conn-21", conns[1].generation, 1000) == SESSION_OK);

    size_t conn_count = 2;
    DeliverySchedulerContext ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm,
        .db = &db
    };

    /* Chạy một tick scheduler */
    size_t total = delivery_scheduler_tick(&ctx);
    /* Bob nhận tối đa 8 tin, Carol nhận tối đa 8 tin -> Tổng = 16 tin */
    assert(total == 16);
    assert(delivery_tracker_count(&conns[0].delivery_tracker) == 8);
    assert(delivery_tracker_count(&conns[1].delivery_tracker) == 8);

    connection_destroy(&conns[0]);
    connection_destroy(&conns[1]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

int main(void)
{
    puts("=== Chạy kiểm thử Module Delivery Scheduler (M6.2) ===");
    test_delivery_scheduler_unauthenticated_or_closed_skipped();
    test_delivery_scheduler_empty_pending();
    test_delivery_scheduler_schedule_pending_success();
    test_delivery_scheduler_quota_8_per_user();
    test_delivery_scheduler_inflight_32_cap();
    test_delivery_scheduler_backpressure_high_water();
    test_delivery_scheduler_skip_already_inflight();
    test_delivery_scheduler_tick_fairness_and_loop_budget();
    puts("=== Hoàn tất: 8/8 test cases của Module Delivery Scheduler (M6.2) thành công! ===");
    return EXIT_SUCCESS;
}
