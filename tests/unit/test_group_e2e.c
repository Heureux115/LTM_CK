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
#include "server/repos/activity_repo.h"
#include "server/repos/friend_repo.h"
#include "server/repos/group_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/auth.h"
#include "server/services/groups.h"
#include "server/services/messages.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#define TEST_DB_PATH "data/test_group_e2e.db"

static void cleanup_test_db(void)
{
    unlink(TEST_DB_PATH);
    unlink("data/test_group_e2e.db-wal");
    unlink("data/test_group_e2e.db-shm");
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

/* Helper đọc non-blocking nếu có frame đang chờ */
static size_t try_read_client_frame(int sock, char *out_body, size_t max_body)
{
    uint32_t net_len = 0;
    ssize_t n = recv(sock, &net_len, 4, MSG_DONTWAIT);
    if (n <= 0) return 0;
    uint32_t body_len = ntohl(net_len);
    if (body_len >= max_body) return 0;

    size_t total = 0;
    while (total < body_len) {
        ssize_t r = recv(sock, out_body + total, body_len - total, 0);
        if (r <= 0) break;
        total += (size_t)r;
    }
    out_body[total] = '\0';
    return total;
}

/* Helper dispatcher đẩy notification tới connection output buffer tương ứng */
typedef struct {
    Connection *connections;
    size_t *connection_count;
    SessionManager *session_mgr;
} TestNotificationContext;

static bool test_server_dispatch_notification(void *user_data, int64_t recipient_user_id, const ByteBuffer *frame_buf)
{
    TestNotificationContext *ctx = (TestNotificationContext *)user_data;
    if (ctx == NULL || ctx->connections == NULL || ctx->session_mgr == NULL ||
        ctx->connection_count == NULL || frame_buf == NULL || frame_buf->data == NULL) {
        return false;
    }
    SessionEntry session;
    if (session_manager_find_by_user(ctx->session_mgr, recipient_user_id, &session) != SESSION_OK) {
        return false;
    }
    for (size_t i = 0; i < *ctx->connection_count; ++i) {
        Connection *c = &ctx->connections[i];
        char conn_id[32];
        snprintf(conn_id, sizeof(conn_id), "conn-%d", c->fd);
        if (strcmp(conn_id, session.connection_id) == 0 && c->generation == session.generation) {
            if (c->peer_eof || c->close_after_flush) {
                return false;
            }
            if (buffer_append(&c->output, frame_buf->data, frame_buf->length) == BUFFER_OK) {
                return true;
            }
        }
    }
    return false;
}

/* 1. Kịch bản D11, T49, T51: Alice gửi nhóm gồm Bob online và Carol offline -> Carol nhận replay sau khi login,
 * bảo toàn membership snapshot khi Carol bị remove và Dave join */
static void test_group_e2e_t49_t51_fanout_offline_replay_and_membership_snapshot(void)
{
    printf("1. test_group_e2e_t49_t51_fanout_offline_replay_and_membership_snapshot... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager sm;
    session_manager_init(&sm);

    int64_t alice_id = 0, bob_id = 0, carol_id = 0, dave_id = 0;
    assert(user_repo_create(&db, "alice", "hash123", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash123", 1000, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "carol", "hash123", 1000, &carol_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "dave", "hash123", 1000, &dave_id) == USER_REPO_OK);

    ChatGroupRecord grp = {0};
    assert(group_repo_create_group(&db, "AlphaTeam", "public", alice_id, 1000, &grp) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, carol_id, 1002) == GROUP_REPO_OK);

    /* Setup kết nối cho Bob (online), Carol và Dave offline */
    int bob_sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, bob_sockets) == 0);

    Connection conns[2] = {0};
    assert(connection_init(&conns[0], bob_sockets[0]) == BUFFER_OK);
    connection_set_db(&conns[0], &db);
    connection_set_session_manager(&conns[0], &sm);

    char bob_conn_id[32];
    snprintf(bob_conn_id, sizeof(bob_conn_id), "conn-%d", bob_sockets[0]);
    assert(session_manager_bind(&sm, bob_id, bob_conn_id, conns[0].generation, 1010) == SESSION_OK);

    size_t conn_count = 1;
    TestNotificationContext notif_ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm
    };
    router_set_notification_dispatcher(test_server_dispatch_notification, &notif_ctx);

    /* Alice gửi tin nhắn nhóm khi Bob online và Carol offline */
    GroupMessageRecord gmsg1 = {0};
    int64_t recips[64];
    size_t rcount = 0;
    GroupServiceResult sres1 = group_service_send_message(&db, alice_id, grp.group_id,
                                                         "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa01",
                                                         "Hello Alpha team!",
                                                         "conn-alice", 1020, &gmsg1,
                                                         recips, 64, &rcount);
    assert(sres1 == GROUP_SERVICE_OK);
    assert(rcount == 2); /* Bob và Carol */

    /* Push event cho Bob: đẩy event group.message tới Bob online */
    ByteBuffer grp_evt = {0};
    assert(buffer_init(&grp_evt, 512) == BUFFER_OK);
    assert(protocol_encode_group_message_event(gmsg1.message_id, gmsg1.client_msg_id,
                                              grp.group_id, grp.name, alice_id, "alice",
                                              "Hello Alpha team!", 1020, &grp_evt) == PROTOCOL_OK);
    assert(test_server_dispatch_notification(&notif_ctx, bob_id, &grp_evt) == true);
    buffer_destroy(&grp_evt);

    /* Xả output cho Bob và đọc frame từ socket */
    assert(connection_flush(&conns[0]) == true);
    char buf[4096];
    assert(read_client_frame(bob_sockets[1], buf, sizeof(buf)) > 0);
    cJSON *event1 = cJSON_Parse(buf);
    assert(event1 != NULL);
    assert(strcmp(cJSON_GetObjectItem(event1, "type")->valuestring, "group.message") == 0);
    cJSON *d1 = cJSON_GetObjectItem(event1, "data");
    assert(strcmp(cJSON_GetObjectItem(d1, "text")->valuestring, "Hello Alpha team!") == 0);
    cJSON_Delete(event1);

    /* Bob gửi delivery.ack cho group message 1 */
    assert(message_repo_mark_group_delivered(&db, gmsg1.message_id, bob_id, 1025) == MESSAGE_REPO_OK);

    /* Trong DB: Carol vẫn có pending receipt cho gmsg1 */
    GroupMessageRecord pending_carol[4];
    size_t pcount = 0;
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, pending_carol, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 1);
    assert(pending_carol[0].message_id == gmsg1.message_id);

    /* Thay đổi thành viên (T51): Alice remove Carol khỏi nhóm, sau đó add Dave */
    assert(group_repo_remove_member(&db, grp.group_id, carol_id) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, dave_id, 1030) == GROUP_REPO_OK);

    /* Carol kết nối và login (kết nối thứ 2) */
    int carol_sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, carol_sockets) == 0);
    assert(connection_init(&conns[1], carol_sockets[0]) == BUFFER_OK);
    connection_set_db(&conns[1], &db);
    connection_set_session_manager(&conns[1], &sm);

    char carol_conn_id[32];
    snprintf(carol_conn_id, sizeof(carol_conn_id), "conn-%d", carol_sockets[0]);
    assert(session_manager_bind(&sm, carol_id, carol_conn_id, conns[1].generation, 1040) == SESSION_OK);
    conn_count = 2;

    DeliverySchedulerContext sched_ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm,
        .db = &db
    };

    /* Scheduler tick: Carol dù bị xóa khỏi nhóm vẫn nhận lại tin cũ theo receipt snapshot (Q07) */
    size_t scheduled = delivery_scheduler_tick(&sched_ctx);
    assert(scheduled >= 1);
    assert(connection_flush(&conns[1]) == true);

    assert(read_client_frame(carol_sockets[1], buf, sizeof(buf)) > 0);
    cJSON *carol_event = cJSON_Parse(buf);
    assert(carol_event != NULL);
    assert(strcmp(cJSON_GetObjectItem(carol_event, "type")->valuestring, "group.message") == 0);
    cJSON *cd = cJSON_GetObjectItem(carol_event, "data");
    assert(strcmp(cJSON_GetObjectItem(cd, "text")->valuestring, "Hello Alpha team!") == 0);
    cJSON_Delete(carol_event);

    /* Carol ACK tin nhắn nhóm */
    char ack_payload[256];
    snprintf(ack_payload, sizeof(ack_payload),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"77\","
             "\"data\":{\"messages\":[{\"scope\":\"group\",\"message_id\":\"%lld\"}]}}",
             (long long)gmsg1.message_id);
    send_client_frame(carol_sockets[1], ack_payload);

    size_t processed = 0;
    assert(connection_receive(&conns[1], &processed) == CONNECTION_RECEIVE_OK);
    assert(processed == 1);

    /* Carol hết pending trong DB */
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, pending_carol, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 0);

    /* Dave kiểm tra pending: Dave gia nhập sau gmsg1 nên KHÔNG có receipt cho gmsg1 */
    GroupMessageRecord pending_dave[4];
    assert(message_repo_list_pending_group_after(&db, dave_id, 0, 10, pending_dave, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 0);

    /* Alice gửi tin nhắn thứ hai: gmsg2 */
    GroupMessageRecord gmsg2 = {0};
    GroupServiceResult sres2 = group_service_send_message(&db, alice_id, grp.group_id,
                                                         "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa02",
                                                         "Welcome Dave to the team!",
                                                         "conn-alice", 1050, &gmsg2,
                                                         recips, 64, &rcount);
    assert(sres2 == GROUP_SERVICE_OK);
    assert(rcount == 2); /* Bob và Dave */

    /* Carol (đã rời nhóm) không có receipt cho gmsg2 */
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, pending_carol, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 0);

    /* Dave có receipt cho gmsg2 */
    assert(message_repo_list_pending_group_after(&db, dave_id, 0, 10, pending_dave, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 1);
    assert(pending_dave[0].message_id == gmsg2.message_id);

    router_set_notification_dispatcher(NULL, NULL);
    connection_destroy(&conns[0]);
    connection_destroy(&conns[1]);
    close(bob_sockets[1]);
    close(carol_sockets[1]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 2. Kịch bản D10, T52, T38: ACK Bob không ảnh hưởng Carol, người ngoài không ACK hộ;
 * Direct và Group cùng numeric ID cô lập scope; server restart recovery bền vững */
static void test_group_e2e_t52_t38_ack_isolation_and_server_restart_recovery(void)
{
    printf("2. test_group_e2e_t52_t38_ack_isolation_and_server_restart_recovery... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0, carol_id = 0, dave_id = 0;
    assert(user_repo_create(&db, "alice", "hash123", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash123", 1000, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "carol", "hash123", 1000, &carol_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "dave", "hash123", 1000, &dave_id) == USER_REPO_OK);
    assert(friend_repo_create_friendship(&db, alice_id, bob_id, 1000) == FRIEND_REPO_OK);

    /* Tạo tin Direct Message ID=1 giữa Alice và Bob */
    DirectMessageRecord dm1 = {0};
    assert(message_repo_insert_direct(&db, alice_id, bob_id,
                                      "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb01", "Direct msg 1", 1000, &dm1) == MESSAGE_REPO_OK);
    assert(dm1.message_id == 1);

    /* Tạo nhóm và tạo tin Group Message ID=1 */
    ChatGroupRecord grp = {0};
    assert(group_repo_create_group(&db, "BetaGroup", "public", alice_id, 1000, &grp) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, carol_id, 1002) == GROUP_REPO_OK);

    GroupMessageRecord gm1 = {0};
    int64_t recips[64];
    size_t rcount = 0;
    assert(group_service_send_message(&db, alice_id, grp.group_id,
                                      "cccccccccccccccccccccccccccccc01", "Group msg 1",
                                      "conn-alice", 1010, &gm1,
                                      recips, 64, &rcount) == GROUP_SERVICE_OK);
    assert(gm1.message_id == 1);

    /* 1. Bob ACK group message 1: chỉ cập nhật receipt của Bob trong nhóm, Carol vẫn pending */
    assert(message_repo_mark_group_delivered(&db, 1, bob_id, 1020) == MESSAGE_REPO_OK);

    GroupMessageRecord pending[4];
    size_t pcount = 0;
    assert(message_repo_list_pending_group_after(&db, bob_id, 0, 10, pending, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 0);
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, pending, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 1);
    assert(pending[0].message_id == 1);

    /* Direct message 1 vẫn chưa delivered */
    DirectMessageRecord dm_check = {0};
    assert(message_repo_find_by_id(&db, 1, &dm_check) == MESSAGE_REPO_OK);
    assert(dm_check.delivered_at == 0);

    /* 2. Người ngoài Dave thử ACK group message 1 -> FORBIDDEN */
    MessageAckItem invalid_ack = {.message_id = 1};
    snprintf(invalid_ack.scope, sizeof(invalid_ack.scope), "group");
    MessageAckItem out_ack[1];
    size_t out_ack_count = 0;
    assert(message_service_ack_delivery(&db, dave_id, &invalid_ack, 1, "conn-dave", 1025, out_ack, &out_ack_count) == MESSAGE_SERVICE_FORBIDDEN);

    /* 3. Cô lập scope giữa direct và group cùng ID 1 */
    MessageAckItem dm_ack = {.message_id = 1};
    snprintf(dm_ack.scope, sizeof(dm_ack.scope), "direct");
    assert(message_service_ack_delivery(&db, bob_id, &dm_ack, 1, "conn-bob", 1030, out_ack, &out_ack_count) == MESSAGE_SERVICE_OK);
    assert(message_repo_find_by_id(&db, 1, &dm_check) == MESSAGE_REPO_OK);
    assert(dm_check.delivered_at == 1030);

    /* Carol vẫn pending tin group 1 */
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, pending, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 1);

    /* 4. Giả lập Server Restart: đóng toàn bộ kết nối DB, hủy session trong RAM */
    db_close(&db);

    /* Khởi động lại Server: mở lại DB */
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    SessionManager sm2;
    session_manager_init(&sm2);

    /* Bob kết nối lại */
    int b_socks[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b_socks) == 0);
    Connection b_conn = {0};
    assert(connection_init(&b_conn, b_socks[0]) == BUFFER_OK);
    connection_set_db(&b_conn, &db);
    connection_set_session_manager(&b_conn, &sm2);
    char b_conn_id[32];
    snprintf(b_conn_id, sizeof(b_conn_id), "conn-%d", b_socks[0]);
    assert(session_manager_bind(&sm2, bob_id, b_conn_id, b_conn.generation, 2000) == SESSION_OK);

    Connection conns2[2] = {b_conn};
    size_t count2 = 1;
    DeliverySchedulerContext sched2 = {
        .connections = conns2,
        .connection_count = &count2,
        .session_mgr = &sm2,
        .db = &db
    };

    /* Bob không nhận lại tin nào vì cả direct 1 và group 1 đều đã ACK */
    size_t b_sched = delivery_scheduler_tick(&sched2);
    assert(b_sched == 0);

    /* Carol kết nối lại */
    int c_socks[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c_socks) == 0);
    Connection c_conn = {0};
    assert(connection_init(&c_conn, c_socks[0]) == BUFFER_OK);
    connection_set_db(&c_conn, &db);
    connection_set_session_manager(&c_conn, &sm2);
    char c_conn_id[32];
    snprintf(c_conn_id, sizeof(c_conn_id), "conn-%d", c_socks[0]);
    assert(session_manager_bind(&sm2, carol_id, c_conn_id, c_conn.generation, 2010) == SESSION_OK);

    conns2[1] = c_conn;
    count2 = 2;

    /* Scheduler phát hiện Carol có tin group pending và replay cho Carol */
    size_t c_sched = delivery_scheduler_tick(&sched2);
    assert(c_sched == 1);
    assert(connection_flush(&conns2[1]) == true);

    char frame_buf[4096];
    assert(read_client_frame(c_socks[1], frame_buf, sizeof(frame_buf)) > 0);
    cJSON *replayed = cJSON_Parse(frame_buf);
    assert(replayed != NULL);
    assert(strcmp(cJSON_GetObjectItem(replayed, "type")->valuestring, "group.message") == 0);
    cJSON_Delete(replayed);

    /* Carol ACK group message 1 qua socket */
    char ack_msg[256];
    snprintf(ack_msg, sizeof(ack_msg),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"99\","
             "\"data\":{\"messages\":[{\"scope\":\"group\",\"message_id\":\"1\"}]}}");
    send_client_frame(c_socks[1], ack_msg);

    size_t p2 = 0;
    assert(connection_receive(&conns2[1], &p2) == CONNECTION_RECEIVE_OK);
    assert(p2 == 1);

    /* Carol hết pending */
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, pending, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 0);

    connection_destroy(&conns2[0]);
    connection_destroy(&conns2[1]);
    close(b_socks[1]);
    close(c_socks[1]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 3. Kịch bản D09, T61: Public group: Bob member và Dave non-member biết group_id mời Carol;
 * thử self-invite, duplicate invite; Dave không có quyền gửi tin, xem members, xóa người */
static void test_group_e2e_t61_d09_public_group_outsider_invite_and_boundaries(void)
{
    printf("3. test_group_e2e_t61_d09_public_group_outsider_invite_and_boundaries... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0, carol_id = 0, dave_id = 0;
    assert(user_repo_create(&db, "alice", "hash123", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash123", 1000, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "carol", "hash123", 1000, &carol_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "dave", "hash123", 1000, &dave_id) == USER_REPO_OK);

    /* Alice tạo nhóm public */
    ChatGroupRecord grp = {0};
    assert(group_repo_create_group(&db, "PublicHub", "public", alice_id, 1000, &grp) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);

    /* 1. Dave (non-member) thử tự mời chính mình -> VALIDATION_ERROR */
    GroupInvitationRecord inv1 = {0};
    UserRecord urec = {0};
    GroupServiceResult r1 = group_service_send_invitation(&db, dave_id, grp.group_id, "dave",
                                                         "conn-dave", 1005, &inv1, &urec);
    assert(r1 == GROUP_SERVICE_VALIDATION_ERROR);

    /* 2. Dave (non-member) biết group_id mời Carol vào public group -> thành công theo spec */
    GroupInvitationRecord inv2 = {0};
    GroupServiceResult r2 = group_service_send_invitation(&db, dave_id, grp.group_id, "carol",
                                                         "conn-dave", 1010, &inv2, &urec);
    assert(r2 == GROUP_SERVICE_OK);
    assert(inv2.invitation_id > 0);

    /* 3. Bob (member) thử mời Carol tiếp khi đã pending -> CONFLICT */
    GroupInvitationRecord inv3 = {0};
    GroupServiceResult r3 = group_service_send_invitation(&db, bob_id, grp.group_id, "carol",
                                                         "conn-bob", 1015, &inv3, &urec);
    assert(r3 == GROUP_SERVICE_CONFLICT);

    /* 4. Carol chưa accept -> chưa nằm trong danh sách thành viên */
    GroupMemberRecord members[10];
    size_t mcount = 0;
    bool has_more = false;
    assert(group_repo_list_members(&db, grp.group_id, 0, 10, members, &mcount, &has_more) == GROUP_REPO_OK);
    assert(mcount == 2); /* Chỉ Alice và Bob */

    /* 5. Dave (outsider) thử gửi tin nhóm -> FORBIDDEN */
    GroupMessageRecord msg_dummy = {0};
    int64_t dummy_recips[64];
    size_t dummy_rcount = 0;
    GroupServiceResult r4 = group_service_send_message(&db, dave_id, grp.group_id,
                                                      "dddddddddddddddddddddddddddddd01",
                                                      "Outsider spam", "conn-dave", 1020, &msg_dummy,
                                                      dummy_recips, 64, &dummy_rcount);
    assert(r4 == GROUP_SERVICE_FORBIDDEN);

    /* 6. Dave (outsider) thử xem member list -> group_service_list_members kiểm tra quyền -> FORBIDDEN */
    GroupServiceResult r5 = group_service_list_members(&db, dave_id, grp.group_id, 0, 10,
                                                      members, &mcount, &has_more);
    assert(r5 == GROUP_SERVICE_FORBIDDEN);

    /* 7. Dave (outsider) thử remove Carol -> FORBIDDEN */
    UserRecord rem_user = {0};
    size_t rem_count = 0;
    GroupServiceResult r6 = group_service_remove_member(&db, dave_id, grp.group_id, carol_id,
                                                       "conn-dave", 1025, &rem_user, &rem_count);
    assert(r6 == GROUP_SERVICE_FORBIDDEN);

    /* 8. Bob (member thường, không phải owner) thử remove Alice hoặc Carol -> FORBIDDEN */
    GroupServiceResult r7 = group_service_remove_member(&db, bob_id, grp.group_id, alice_id,
                                                       "conn-bob", 1030, &rem_user, &rem_count);
    assert(r7 == GROUP_SERVICE_FORBIDDEN);

    /* 9. Carol accept lời mời -> trở thành member */
    ChatGroupRecord accepted_grp = {0};
    GroupInvitationRecord accepted_inv = {0};
    size_t new_member_count = 0;
    assert(group_service_accept_invitation(&db, carol_id, inv2.invitation_id,
                                          "conn-carol", 1035, &accepted_grp,
                                          &accepted_inv, &new_member_count) == GROUP_SERVICE_OK);

    assert(group_repo_list_members(&db, grp.group_id, 0, 10, members, &mcount, &has_more) == GROUP_REPO_OK);
    assert(mcount == 3);

    /* 10. Chỉ Alice (owner) có quyền xóa thành viên */
    assert(group_service_remove_member(&db, alice_id, grp.group_id, carol_id,
                                       "conn-alice", 1040, &rem_user, &rem_count) == GROUP_SERVICE_OK);

    assert(group_repo_list_members(&db, grp.group_id, 0, 10, members, &mcount, &has_more) == GROUP_REPO_OK);
    assert(mcount == 2);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 4. Kịch bản T62, T64: Chuyển owner thành công -> owner cũ rời nhóm không đóng nhóm (closed=false);
 * kịch bản leave trước chuyển owner sau làm đóng nhóm */
static void test_group_e2e_t62_t64_owner_transfer_concurrency_and_leave(void)
{
    printf("4. test_group_e2e_t62_t64_owner_transfer_concurrency_and_leave... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0, carol_id = 0, dave_id = 0;
    assert(user_repo_create(&db, "alice", "hash123", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash123", 1000, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "carol", "hash123", 1000, &carol_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "dave", "hash123", 1000, &dave_id) == USER_REPO_OK);

    /* Nhóm 1: Alice (owner) và Bob (member) */
    ChatGroupRecord grp1 = {0};
    assert(group_repo_create_group(&db, "TransferAlpha", "private", alice_id, 1000, &grp1) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp1.group_id, bob_id, 1001) == GROUP_REPO_OK);

    /* Alice chuyển owner cho Bob */
    ChatGroupRecord updated_grp1 = {0};
    assert(group_service_transfer_ownership(&db, alice_id, grp1.group_id, bob_id,
                                           "conn-alice", 1010, &updated_grp1) == GROUP_SERVICE_OK);
    assert(updated_grp1.owner_id == bob_id);

    /* Sau transfer: Alice vẫn là member, Bob là owner */
    ChatGroupRecord check_grp1 = {0};
    assert(group_repo_find_by_id(&db, grp1.group_id, &check_grp1) == GROUP_REPO_OK);
    assert(check_grp1.owner_id == bob_id);

    /* Alice (nay là member thường) rời nhóm: closed = false, nhóm vẫn hoạt động */
    bool is_closed = false;
    ChatGroupRecord leave_grp = {0};
    GroupMemberRecord snapshot_members[50];
    size_t snap_count = 0;
    size_t new_count = 0;
    assert(group_service_leave(&db, alice_id, grp1.group_id,
                               "conn-alice", 1020, &is_closed,
                               &leave_grp, snapshot_members, &snap_count, &new_count) == GROUP_SERVICE_OK);
    assert(is_closed == false);

    assert(group_repo_find_by_id(&db, grp1.group_id, &check_grp1) == GROUP_REPO_OK);
    assert(check_grp1.closed_at == 0);
    assert(check_grp1.owner_id == bob_id);

    /* Bob là owner có toàn quyền: mời Carol vào nhóm */
    GroupInvitationRecord b_inv = {0};
    UserRecord recip_u = {0};
    assert(group_service_send_invitation(&db, bob_id, grp1.group_id, "carol",
                                         "conn-bob", 1030, &b_inv, &recip_u) == GROUP_SERVICE_OK);

    /* Alice đã rời nhóm -> không thể gửi tin mới */
    GroupMessageRecord a_msg = {0};
    int64_t dummy_recips[64];
    size_t dummy_rcount = 0;
    assert(group_service_send_message(&db, alice_id, grp1.group_id,
                                      "eeeeeeeeeeeeeeeeeeeeeeeeeeeeee01", "Alice after leave",
                                      "conn-alice", 1035, &a_msg,
                                      dummy_recips, 64, &dummy_rcount) == GROUP_SERVICE_FORBIDDEN);

    /* Nhóm 2 (T64): Charlie (owner) và Dave (member). Charlie gọi leave trước khi transfer */
    int64_t charlie_id = 0;
    assert(user_repo_create(&db, "charlie", "hash123", 1000, &charlie_id) == USER_REPO_OK);

    ChatGroupRecord grp2 = {0};
    assert(group_repo_create_group(&db, "ConcurrencyBeta", "public", charlie_id, 1000, &grp2) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp2.group_id, dave_id, 1001) == GROUP_REPO_OK);

    /* Charlie (owner) rời nhóm trước -> nhóm bị đóng luôn (closed=true) */
    bool c_closed = false;
    assert(group_service_leave(&db, charlie_id, grp2.group_id,
                               "conn-charlie", 1040, &c_closed,
                               &leave_grp, snapshot_members, &snap_count, &new_count) == GROUP_SERVICE_OK);
    assert(c_closed == true);

    /* Thử transfer quyền trên nhóm đã đóng -> GROUP_CLOSED */
    ChatGroupRecord grp_fail = {0};
    GroupServiceResult tr_res = group_service_transfer_ownership(&db, charlie_id, grp2.group_id, dave_id,
                                                                 "conn-charlie", 1045, &grp_fail);
    assert(tr_res == GROUP_SERVICE_GROUP_CLOSED);

    /* Dave thử transfer quyền -> FORBIDDEN hoặc GROUP_CLOSED */
    GroupServiceResult tr_res2 = group_service_transfer_ownership(&db, dave_id, grp2.group_id, dave_id,
                                                                  "conn-dave", 1050, &grp_fail);
    assert(tr_res2 == GROUP_SERVICE_FORBIDDEN || tr_res2 == GROUP_SERVICE_GROUP_CLOSED);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 5. Kịch bản T63, D10: Carol offline lúc owner xóa nhóm -> server restart -> Carol khôi phục qua
 * group.closed.list; tin cũ trước khi xóa vẫn giao và ACK bình thường; tin mới bị chặn GROUP_CLOSED */
static void test_group_e2e_t63_d10_offline_group_deletion_and_recovery(void)
{
    printf("5. test_group_e2e_t63_d10_offline_group_deletion_and_recovery... ");
    Database db = {0};
    setup_test_db(&db);

    int64_t alice_id = 0, bob_id = 0, carol_id = 0, dave_id = 0;
    assert(user_repo_create(&db, "alice", "hash123", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash123", 1000, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "carol", "hash123", 1000, &carol_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "dave", "hash123", 1000, &dave_id) == USER_REPO_OK);

    ChatGroupRecord grp = {0};
    assert(group_repo_create_group(&db, "OmegaClosed", "public", alice_id, 1000, &grp) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1001) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, carol_id, 1002) == GROUP_REPO_OK);

    /* Alice gửi tin nhắn trước khi nhóm bị xóa */
    GroupMessageRecord prior_msg = {0};
    int64_t recips[64];
    size_t rcount = 0;
    assert(group_service_send_message(&db, alice_id, grp.group_id,
                                      "ffffffffffffffffffffffffffffff01", "Message prior to closure",
                                      "conn-alice", 1010, &prior_msg,
                                      recips, 64, &rcount) == GROUP_SERVICE_OK);

    /* Bob ACK tin nhắn, Carol đang offline nên chưa ACK */
    assert(message_repo_mark_group_delivered(&db, prior_msg.message_id, bob_id, 1015) == MESSAGE_REPO_OK);

    /* Alice (owner) rời nhóm làm đóng nhóm: closed_at được gán, pending invitations bị canceled */
    bool closed = false;
    ChatGroupRecord leave_grp = {0};
    GroupMemberRecord snapshot_members[50];
    size_t snap_count = 0;
    size_t new_count = 0;
    assert(group_service_leave(&db, alice_id, grp.group_id,
                               "conn-alice", 1020, &closed,
                               &leave_grp, snapshot_members, &snap_count, &new_count) == GROUP_SERVICE_OK);
    assert(closed == true);

    /* Giả lập Server restart */
    db_close(&db);
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    /* Carol login và gọi group.closed.list */
    ChatGroupRecord closed_groups[10];
    size_t c_count = 0;
    bool has_more = false;
    assert(group_service_list_closed_groups(&db, carol_id, 0, 10,
                                           closed_groups, &c_count, &has_more) == GROUP_SERVICE_OK);
    assert(c_count == 1);
    assert(closed_groups[0].group_id == grp.group_id);
    assert(strcmp(closed_groups[0].name, "OmegaClosed") == 0);
    assert(closed_groups[0].owner_id == alice_id);
    assert(closed_groups[0].closed_at > 0);

    /* Người ngoài Dave (chưa từng là member) gọi group.closed.list -> không thấy nhóm OmegaClosed */
    assert(group_service_list_closed_groups(&db, dave_id, 0, 10,
                                           closed_groups, &c_count, &has_more) == GROUP_SERVICE_OK);
    assert(c_count == 0);

    /* Gửi tin mới vào nhóm đã đóng: thành viên cũ Carol gửi -> GROUP_CLOSED */
    GroupMessageRecord new_msg = {0};
    int64_t dummy_recips[64];
    size_t dummy_rcount = 0;
    GroupServiceResult r_new = group_service_send_message(&db, carol_id, grp.group_id,
                                                         "ffffffffffffffffffffffffffffff02", "Post closure message",
                                                         "conn-carol", 1030, &new_msg,
                                                         dummy_recips, 64, &dummy_rcount);
    assert(r_new == GROUP_SERVICE_GROUP_CLOSED);

    /* Người ngoài Dave gửi -> FORBIDDEN (không tiết lộ trạng thái nhóm cho người ngoài) */
    GroupServiceResult r_dave = group_service_send_message(&db, dave_id, grp.group_id,
                                                          "ffffffffffffffffffffffffffffff03", "Dave post closure",
                                                          "conn-dave", 1035, &new_msg,
                                                          dummy_recips, 64, &dummy_rcount);
    assert(r_dave == GROUP_SERVICE_FORBIDDEN);

    /* Replay backlog: Carol kết nối lại và nhận tin cũ prior_msg theo snapshot (Q07) */
    SessionManager sm;
    session_manager_init(&sm);

    int c_socks[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c_socks) == 0);
    Connection c_conn = {0};
    assert(connection_init(&c_conn, c_socks[0]) == BUFFER_OK);
    connection_set_db(&c_conn, &db);
    connection_set_session_manager(&c_conn, &sm);
    char c_conn_id[32];
    snprintf(c_conn_id, sizeof(c_conn_id), "conn-%d", c_socks[0]);
    assert(session_manager_bind(&sm, carol_id, c_conn_id, c_conn.generation, 1040) == SESSION_OK);

    Connection conns[1] = {c_conn};
    size_t count = 1;
    DeliverySchedulerContext sctx = {
        .connections = conns,
        .connection_count = &count,
        .session_mgr = &sm,
        .db = &db
    };

    size_t scheduled = delivery_scheduler_tick(&sctx);
    assert(scheduled == 1);
    assert(connection_flush(&conns[0]) == true);

    char frame_buf[4096];
    assert(read_client_frame(c_socks[1], frame_buf, sizeof(frame_buf)) > 0);
    cJSON *ev = cJSON_Parse(frame_buf);
    assert(ev != NULL);
    assert(strcmp(cJSON_GetObjectItem(ev, "type")->valuestring, "group.message") == 0);
    cJSON *data = cJSON_GetObjectItem(ev, "data");
    assert(strcmp(cJSON_GetObjectItem(data, "text")->valuestring, "Message prior to closure") == 0);
    cJSON_Delete(ev);

    /* Carol gửi ACK cho tin cũ prior_msg thành công */
    char ack_buf[256];
    snprintf(ack_buf, sizeof(ack_buf),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"123\","
             "\"data\":{\"messages\":[{\"scope\":\"group\",\"message_id\":\"%lld\"}]}}",
             (long long)prior_msg.message_id);
    send_client_frame(c_socks[1], ack_buf);

    size_t processed = 0;
    assert(connection_receive(&conns[0], &processed) == CONNECTION_RECEIVE_OK);
    assert(processed == 1);

    /* DB xác nhận Carol đã nhận tin cũ */
    GroupMessageRecord pending[2];
    size_t pcount = 0;
    assert(message_repo_list_pending_group_after(&db, carol_id, 0, 10, pending, &pcount) == MESSAGE_REPO_OK);
    assert(pcount == 0);

    connection_destroy(&conns[0]);
    close(c_socks[1]);
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

/* 6. Kịch bản Socketpair E2E Toàn diện: 3 client TCP kết nối thực hiện toàn bộ luồng tạo nhóm,
 * mời, chấp nhận, gửi tin nhóm, nhận server push và auto ACK qua socket binary protocol */
static void test_group_e2e_socketpair_full_flow(void)
{
    printf("6. test_group_e2e_socketpair_full_flow... ");
    Database db = {0};
    setup_test_db(&db);

    SessionManager sm;
    session_manager_init(&sm);

    /* Tạo 3 cặp socketpair cho Alice, Bob, Carol */
    int alice_sock[2], bob_sock[2], carol_sock[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, alice_sock) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, bob_sock) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, carol_sock) == 0);

    Connection conns[3] = {0};
    assert(connection_init(&conns[0], alice_sock[0]) == BUFFER_OK);
    assert(connection_init(&conns[1], bob_sock[0]) == BUFFER_OK);
    assert(connection_init(&conns[2], carol_sock[0]) == BUFFER_OK);

    for (int i = 0; i < 3; ++i) {
        connection_set_db(&conns[i], &db);
        connection_set_session_manager(&conns[i], &sm);
    }

    size_t conn_count = 3;
    TestNotificationContext notif_ctx = {
        .connections = conns,
        .connection_count = &conn_count,
        .session_mgr = &sm
    };
    router_set_notification_dispatcher(test_server_dispatch_notification, &notif_ctx);

    /* 1. Đăng ký & Đăng nhập 3 tài khoản qua socket */
    const char *users[3] = {"alice", "bob", "carol"};
    int client_socks[3] = {alice_sock[1], bob_sock[1], carol_sock[1]};
    int64_t user_ids[3] = {0};

    char buf[4096];
    for (int i = 0; i < 3; ++i) {
        /* Register */
        char reg_json[256];
        snprintf(reg_json, sizeof(reg_json),
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.register\",\"request_id\":\"1\","
                 "\"data\":{\"username\":\"%s\",\"password\":\"Pass123456\"}}", users[i]);
        send_client_frame(client_socks[i], reg_json);

        size_t processed = 0;
        assert(connection_receive(&conns[i], &processed) == CONNECTION_RECEIVE_OK);
        assert(connection_flush(&conns[i]) == true);
        assert(read_client_frame(client_socks[i], buf, sizeof(buf)) > 0);

        cJSON *reg_res = cJSON_Parse(buf);
        assert(reg_res != NULL && cJSON_IsTrue(cJSON_GetObjectItem(reg_res, "ok")));
        cJSON *uobj = cJSON_GetObjectItem(cJSON_GetObjectItem(reg_res, "data"), "user");
        user_ids[i] = atoll(cJSON_GetObjectItem(uobj, "user_id")->valuestring);
        cJSON_Delete(reg_res);

        /* Login */
        char login_json[256];
        snprintf(login_json, sizeof(login_json),
                 "{\"v\":1,\"kind\":\"request\",\"type\":\"auth.login\",\"request_id\":\"2\","
                 "\"data\":{\"username\":\"%s\",\"password\":\"Pass123456\"}}", users[i]);
        send_client_frame(client_socks[i], login_json);

        assert(connection_receive(&conns[i], &processed) == CONNECTION_RECEIVE_OK);
        assert(connection_flush(&conns[i]) == true);
        assert(read_client_frame(client_socks[i], buf, sizeof(buf)) > 0);
        cJSON *log_res = cJSON_Parse(buf);
        assert(log_res != NULL && cJSON_IsTrue(cJSON_GetObjectItem(log_res, "ok")));
        cJSON_Delete(log_res);
    }

    /* 2. Alice tạo nhóm qua socket */
    send_client_frame(alice_sock[1],
                      "{\"v\":1,\"kind\":\"request\",\"type\":\"group.create\",\"request_id\":\"3\","
                      "\"data\":{\"name\":\"SocketTrio\",\"visibility\":\"public\"}}");
    size_t processed = 0;
    assert(connection_receive(&conns[0], &processed) == CONNECTION_RECEIVE_OK);
    assert(connection_flush(&conns[0]) == true);
    assert(read_client_frame(alice_sock[1], buf, sizeof(buf)) > 0);

    cJSON *cgrp_res = cJSON_Parse(buf);
    assert(cgrp_res != NULL && cJSON_IsTrue(cJSON_GetObjectItem(cgrp_res, "ok")));
    cJSON *grp_obj = cJSON_GetObjectItem(cJSON_GetObjectItem(cgrp_res, "data"), "group");
    int64_t group_id = atoll(cJSON_GetObjectItem(grp_obj, "group_id")->valuestring);
    cJSON_Delete(cgrp_res);

    /* 3. Alice mời Bob và Carol qua socket */
    char inv_bob[256], inv_carol[256];
    snprintf(inv_bob, sizeof(inv_bob),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"4\","
             "\"data\":{\"group_id\":\"%lld\",\"username\":\"bob\"}}", (long long)group_id);
    snprintf(inv_carol, sizeof(inv_carol),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"5\","
             "\"data\":{\"group_id\":\"%lld\",\"username\":\"carol\"}}", (long long)group_id);

    send_client_frame(alice_sock[1], inv_bob);
    assert(connection_receive(&conns[0], &processed) == CONNECTION_RECEIVE_OK);
    assert(connection_flush(&conns[0]) == true);
    assert(read_client_frame(alice_sock[1], buf, sizeof(buf)) > 0);
    cJSON *ib_res = cJSON_Parse(buf);
    cJSON *inv_b_obj = cJSON_GetObjectItem(cJSON_GetObjectItem(ib_res, "data"), "invitation");
    int64_t inv_b_id = atoll(cJSON_GetObjectItem(inv_b_obj, "invitation_id")->valuestring);
    cJSON_Delete(ib_res);

    send_client_frame(alice_sock[1], inv_carol);
    assert(connection_receive(&conns[0], &processed) == CONNECTION_RECEIVE_OK);
    assert(connection_flush(&conns[0]) == true);
    assert(read_client_frame(alice_sock[1], buf, sizeof(buf)) > 0);
    cJSON *ic_res = cJSON_Parse(buf);
    cJSON *inv_c_obj = cJSON_GetObjectItem(cJSON_GetObjectItem(ic_res, "data"), "invitation");
    int64_t inv_c_id = atoll(cJSON_GetObjectItem(inv_c_obj, "invitation_id")->valuestring);
    cJSON_Delete(ic_res);

    /* Bob và Carol nhận push event group.invite.received */
    assert(connection_flush(&conns[1]) == true);
    assert(read_client_frame(bob_sock[1], buf, sizeof(buf)) > 0);
    cJSON *bev = cJSON_Parse(buf);
    assert(bev != NULL && strcmp(cJSON_GetObjectItem(bev, "type")->valuestring, "group.invite.received") == 0);
    cJSON_Delete(bev);

    assert(connection_flush(&conns[2]) == true);
    assert(read_client_frame(carol_sock[1], buf, sizeof(buf)) > 0);
    cJSON *cev = cJSON_Parse(buf);
    assert(cev != NULL && strcmp(cJSON_GetObjectItem(cev, "type")->valuestring, "group.invite.received") == 0);
    cJSON_Delete(cev);

    /* 4. Bob và Carol accept lời mời qua socket */
    char acc_bob[256], acc_carol[256];
    snprintf(acc_bob, sizeof(acc_bob),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.accept\",\"request_id\":\"10\","
             "\"data\":{\"invitation_id\":\"%lld\"}}", (long long)inv_b_id);
    snprintf(acc_carol, sizeof(acc_carol),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.accept\",\"request_id\":\"11\","
             "\"data\":{\"invitation_id\":\"%lld\"}}", (long long)inv_c_id);

    send_client_frame(bob_sock[1], acc_bob);
    assert(connection_receive(&conns[1], &processed) == CONNECTION_RECEIVE_OK);
    assert(connection_flush(&conns[1]) == true);
    assert(read_client_frame(bob_sock[1], buf, sizeof(buf)) > 0);

    send_client_frame(carol_sock[1], acc_carol);
    assert(connection_receive(&conns[2], &processed) == CONNECTION_RECEIVE_OK);
    assert(connection_flush(&conns[2]) == true);
    assert(read_client_frame(carol_sock[1], buf, sizeof(buf)) > 0);

    /* Tiêu thụ các event broadcast phát sinh từ accept (group.member.changed, v.v.) */
    connection_flush(&conns[0]);
    while (try_read_client_frame(alice_sock[1], buf, sizeof(buf)) > 0) {}
    connection_flush(&conns[1]);
    while (try_read_client_frame(bob_sock[1], buf, sizeof(buf)) > 0) {}
    connection_flush(&conns[2]);
    while (try_read_client_frame(carol_sock[1], buf, sizeof(buf)) > 0) {}

    /* 5. Alice gửi tin nhắn nhóm: group.send */
    char gsend_json[512];
    snprintf(gsend_json, sizeof(gsend_json),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"group.send\",\"request_id\":\"20\","
             "\"data\":{\"group_id\":\"%lld\",\"client_msg_id\":\"11112222333344445555666677778888\","
             "\"text\":\"Welcome everyone to SocketTrio!\"}}", (long long)group_id);
    send_client_frame(alice_sock[1], gsend_json);

    assert(connection_receive(&conns[0], &processed) == CONNECTION_RECEIVE_OK);
    assert(connection_flush(&conns[0]) == true);
    assert(read_client_frame(alice_sock[1], buf, sizeof(buf)) > 0);

    cJSON *send_resp = cJSON_Parse(buf);
    assert(send_resp != NULL && cJSON_IsTrue(cJSON_GetObjectItem(send_resp, "ok")));
    cJSON *sdata = cJSON_GetObjectItem(send_resp, "data");
    assert(strcmp(cJSON_GetObjectItem(sdata, "status")->valuestring, "stored") == 0);
    int64_t gmid = atoll(cJSON_GetObjectItem(sdata, "message_id")->valuestring);
    cJSON_Delete(send_resp);

    /* Bob và Carol nhận push event group.message */
    assert(connection_flush(&conns[1]) == true);
    assert(read_client_frame(bob_sock[1], buf, sizeof(buf)) > 0);
    cJSON *b_gmsg = cJSON_Parse(buf);
    assert(b_gmsg != NULL && strcmp(cJSON_GetObjectItem(b_gmsg, "type")->valuestring, "group.message") == 0);
    cJSON *b_gdata = cJSON_GetObjectItem(b_gmsg, "data");
    assert(strcmp(cJSON_GetObjectItem(b_gdata, "text")->valuestring, "Welcome everyone to SocketTrio!") == 0);
    cJSON_Delete(b_gmsg);

    assert(connection_flush(&conns[2]) == true);
    assert(read_client_frame(carol_sock[1], buf, sizeof(buf)) > 0);
    cJSON *c_gmsg = cJSON_Parse(buf);
    assert(c_gmsg != NULL && strcmp(cJSON_GetObjectItem(c_gmsg, "type")->valuestring, "group.message") == 0);
    cJSON *c_gdata = cJSON_GetObjectItem(c_gmsg, "data");
    assert(strcmp(cJSON_GetObjectItem(c_gdata, "text")->valuestring, "Welcome everyone to SocketTrio!") == 0);
    cJSON_Delete(c_gmsg);

    /* 6. Bob và Carol gửi delivery.ack qua socket */
    char ack_b[256], ack_c[256];
    snprintf(ack_b, sizeof(ack_b),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"31\","
             "\"data\":{\"messages\":[{\"scope\":\"group\",\"message_id\":\"%lld\"}]}}", (long long)gmid);
    snprintf(ack_c, sizeof(ack_c),
             "{\"v\":1,\"kind\":\"request\",\"type\":\"delivery.ack\",\"request_id\":\"32\","
             "\"data\":{\"messages\":[{\"scope\":\"group\",\"message_id\":\"%lld\"}]}}", (long long)gmid);

    send_client_frame(bob_sock[1], ack_b);
    assert(connection_receive(&conns[1], &processed) == CONNECTION_RECEIVE_OK);
    assert(connection_flush(&conns[1]) == true);
    assert(read_client_frame(bob_sock[1], buf, sizeof(buf)) > 0);

    send_client_frame(carol_sock[1], ack_c);
    assert(connection_receive(&conns[2], &processed) == CONNECTION_RECEIVE_OK);
    assert(connection_flush(&conns[2]) == true);
    assert(read_client_frame(carol_sock[1], buf, sizeof(buf)) > 0);

    /* Xác nhận cả Bob và Carol đã hoàn tất ACK trong DB */
    GroupMessageRecord pending[2];
    size_t pc = 0;
    assert(message_repo_list_pending_group_after(&db, user_ids[1], 0, 10, pending, &pc) == MESSAGE_REPO_OK);
    assert(pc == 0);
    assert(message_repo_list_pending_group_after(&db, user_ids[2], 0, 10, pending, &pc) == MESSAGE_REPO_OK);
    assert(pc == 0);

    router_set_notification_dispatcher(NULL, NULL);
    for (int i = 0; i < 3; ++i) {
        connection_destroy(&conns[i]);
        close(client_socks[i]);
    }
    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

int main(void)
{
    puts("=== Chạy kiểm thử Tích hợp End-to-End Group Offline Replay & Messaging (M7.4) ===");
    test_group_e2e_t49_t51_fanout_offline_replay_and_membership_snapshot();
    test_group_e2e_t52_t38_ack_isolation_and_server_restart_recovery();
    test_group_e2e_t61_d09_public_group_outsider_invite_and_boundaries();
    test_group_e2e_t62_t64_owner_transfer_concurrency_and_leave();
    test_group_e2e_t63_d10_offline_group_deletion_and_recovery();
    test_group_e2e_socketpair_full_flow();
    puts("=== Hoàn tất: 6/6 kịch bản End-to-End của Module Group Chat (M7.4) thành công! ===");
    return 0;
}
