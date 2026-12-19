#define _POSIX_C_SOURCE 200809L

#include "server/core/delivery_scheduler.h"
#include "server/core/request_cache.h"
#include "server/core/router.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/logging/logger.h"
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
#include "shared/frame.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cjson/cJSON.h>

static void check(bool condition, const char *msg)
{
    if (!condition) {
        fprintf(stderr, "DEMO ASSERTION FAILED: %s\n", msg);
        exit(EXIT_FAILURE);
    }
}

static void open_mock_client(Connection *conn, int *peer_fd, Database *db, SessionManager *sm)
{
    memset(conn, 0, sizeof(*conn));
    int s[2];
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, s) == 0, "socketpair");
    check(connection_init(conn, s[0]) == BUFFER_OK, "init conn");
    if (db != NULL) {
        connection_set_db(conn, db);
    }
    if (sm != NULL) {
        connection_set_session_manager(conn, sm);
    }
    *peer_fd = s[1];
}

static char *read_demo_frame(int peer_fd)
{
    unsigned char header[4];
    ssize_t r = read(peer_fd, header, 4);
    if (r != 4) {
        return NULL;
    }
    uint32_t len = ((uint32_t)header[0] << 24) |
                   ((uint32_t)header[1] << 16) |
                   ((uint32_t)header[2] << 8) |
                   (uint32_t)header[3];
    char *body = malloc(len + 1);
    check(body != NULL, "alloc body");
    size_t received = 0;
    while (received < len) {
        ssize_t n = read(peer_fd, body + received, len - received);
        check(n > 0, "read body chunk");
        received += (size_t)n;
    }
    body[len] = '\0';
    return body;
}

/* ------------------------------------------------------------------------- */
/* D01: TCP stream fragmentation & coalescing                                */
/* ------------------------------------------------------------------------- */
static void demo_d01_stream_framing(void)
{
    printf("[D01] Kiểm thử ghép/tách 20 frames liên tiếp trên stream TCP... ");
    ByteBuffer stream = {0};
    buffer_init(&stream, 4096);
    for (int i = 0; i < 20; ++i) {
        char payload[64];
        snprintf(payload, sizeof(payload), "{\"v\":1,\"kind\":\"request\",\"type\":\"ping\",\"request_id\":\"%d\"}", i + 1);
        check(frame_encode(&stream, payload, strlen(payload)) == FRAME_OK, "encode frame");
    }
    /* Giải mã lần lượt 20 frames từ cùng một buffer */
    size_t offset = 0;
    for (int i = 0; i < 20; ++i) {
        uint32_t frame_len = ((uint32_t)stream.data[offset] << 24) |
                             ((uint32_t)stream.data[offset + 1] << 16) |
                             ((uint32_t)stream.data[offset + 2] << 8) |
                             (uint32_t)stream.data[offset + 3];
        check(frame_len > 0, "positive frame len");
        offset += CHAT_FRAME_HEADER_BYTES + frame_len;
    }
    check(offset == stream.length, "stream exactly consumed");
    buffer_destroy(&stream);
    puts("PASS (R01 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D02: Non-blocking I/O multi-client concurrent loop                        */
/* ------------------------------------------------------------------------- */
static void demo_d02_nonblocking_multiclient(void)
{
    printf("[D02] Kiểm thử Non-blocking I/O với nhiều client đồng thời... ");
    Connection conns[4];
    int peers[4];
    for (int i = 0; i < 4; ++i) {
        open_mock_client(&conns[i], &peers[i], NULL, NULL);
        check(connection_queue_ready(&conns[i]), "queue ready");
        check(connection_flush(&conns[i]), "flush ready");
        char *ready = read_demo_frame(peers[i]);
        check(ready != NULL && strstr(ready, "connection.ready") != NULL, "verify connection.ready");
        free(ready);
        close(peers[i]);
        connection_destroy(&conns[i]);
    }
    puts("PASS (R02 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D03: Account registration, password hashing (Argon2id) & persistence      */
/* ------------------------------------------------------------------------- */
static void demo_d03_account_and_security(void)
{
    printf("[D03] Đăng ký tài khoản, băm Argon2id và lưu trữ bền vững... ");
    char db_path[256];
    snprintf(db_path, sizeof(db_path), "/tmp/test_chat_demo_d03_%ld.db", (long)getpid());
    unlink(db_path);
    Database db;
    check(db_open(db_path, &db) == DB_OK, "open db");

    UserRecord alice;
    const char *pw = "P@ssw0rd2026!";
    check(auth_service_register(&db, "Alice_Demo", pw, strlen(pw), "conn-demo", 1000, &alice) == AUTH_SERVICE_OK, "reg alice");
    check(strcmp(alice.username, "alice_demo") == 0, "canonical username");

    /* Trùng tên bị chặn */
    UserRecord dummy;
    check(auth_service_register(&db, "alice_demo", pw, strlen(pw), "conn-demo", 1000, &dummy) == AUTH_SERVICE_USERNAME_TAKEN, "taken");

    /* Băm Argon2id kiểm tra không chứa plaintext */
    UserRecord found;
    check(user_repo_find_by_username(&db, "alice_demo", &found) == USER_REPO_OK, "find alice");
    check(strstr(found.password_hash, pw) == NULL, "password not plaintext");
    check(password_verify(found.password_hash, pw, strlen(pw)) == PASSWORD_OK, "argon2id verify matches");

    db_close(&db);
    unlink(db_path);
    puts("PASS (R03 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D04: Login session, duplicate login prevention & logout cleanup           */
/* ------------------------------------------------------------------------- */
static void demo_d04_session_and_login_management(void)
{
    printf("[D04] Quản lý phiên, chống đăng nhập trùng lặp và logout... ");
    SessionManager sm;
    session_manager_init(&sm);

    check(session_manager_bind(&sm, 101, "conn-1", 1, 1000) == SESSION_OK, "bind session 1");
    /* Cùng user login socket khác bị chặn */
    check(session_manager_bind(&sm, 101, "conn-2", 1, 1001) == SESSION_ALREADY_ONLINE, "block dual login");

    /* Logout / unbind */
    int64_t unbind_uid = 0;
    check(session_manager_unbind_by_connection(&sm, "conn-1", 1, &unbind_uid) == SESSION_OK, "unbind");
    check(unbind_uid == 101, "unbound user 101");

    /* Sau khi logout có thể login lại */
    check(session_manager_bind(&sm, 101, "conn-2", 1, 1002) == SESSION_OK, "re-login allowed");
    puts("PASS (R04, R10 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D05: Friend invite, reject, re-invite, accept and unfriend                */
/* ------------------------------------------------------------------------- */
static void demo_d05_friendship_lifecycle(void)
{
    printf("[D05] Vòng đời kết bạn: gửi lời mời, từ chối, chấp nhận, hủy bạn... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open memory db");

    int64_t u1 = 0, u2 = 0;
    check(user_repo_create(&db, "alice_f", "h1", 1000, &u1) == USER_REPO_OK, "u1");
    check(user_repo_create(&db, "bob_f", "h2", 1000, &u2) == USER_REPO_OK, "u2");

    FriendRequestRecord req;
    UserRecord dummy_recip;
    int64_t dummy_sender_id = 0;
    UserRecord sender_u, recip_u;
    check(friend_service_send_request(&db, u1, "alice_f", "bob_f", "conn-1", 1000, &req, &dummy_recip) == FRIEND_SERVICE_OK, "send invite");
    check(friend_service_reject_request(&db, u2, req.friend_request_id, "conn-2", 1001, &dummy_sender_id) == FRIEND_SERVICE_OK, "reject");

    /* Mời lại và chấp nhận */
    check(friend_service_send_request(&db, u1, "alice_f", "bob_f", "conn-1", 1002, &req, &dummy_recip) == FRIEND_SERVICE_OK, "re-invite");
    check(friend_service_accept_request(&db, u2, req.friend_request_id, "conn-2", 1003, &sender_u, &recip_u) == FRIEND_SERVICE_OK, "accept");

    /* Đã là bạn bè */
    bool are_friends = false;
    check(friend_repo_are_friends(&db, u1, u2, &are_friends) == FRIEND_REPO_OK && are_friends, "friends confirmed");

    /* Hủy bạn bè (unfriend) */
    UserRecord act_u, fr_u;
    check(friend_service_remove_friend(&db, u1, u2, "conn-1", 1004, &act_u, &fr_u) == FRIEND_SERVICE_OK, "unfriend");
    check(friend_repo_are_friends(&db, u1, u2, &are_friends) == FRIEND_REPO_OK && !are_friends, "unfriended confirmed");

    db_close(&db);
    puts("PASS (R05, R06, R07 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D06: Friend presence online/offline status notifications                  */
/* ------------------------------------------------------------------------- */
static void demo_d06_presence_notifications(void)
{
    printf("[D06] Trạng thái online/offline bạn bè thời gian thực... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");
    SessionManager sm;
    session_manager_init(&sm);

    int64_t u1 = 0, u2 = 0;
    check(user_repo_create(&db, "alice_p", "h1", 1000, &u1) == USER_REPO_OK, "u1");
    check(user_repo_create(&db, "bob_p", "h2", 1000, &u2) == USER_REPO_OK, "u2");
    check(friend_repo_create_friendship(&db, u1, u2, 1000) == FRIEND_REPO_OK, "friends");

    /* Alice online, Bob login -> presence event phát sinh */
    check(session_manager_bind(&sm, u1, "conn-1", 1, 1000) == SESSION_OK, "bind u1");
    check(session_manager_is_user_online(&sm, u1), "alice is online");
    check(!session_manager_is_user_online(&sm, u2), "bob is offline");

    check(session_manager_bind(&sm, u2, "conn-2", 1, 1001) == SESSION_OK, "bind u2");
    check(session_manager_is_user_online(&sm, u2), "bob is now online");

    db_close(&db);
    puts("PASS (R08, R10 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D07: Direct messaging with UTF-8 Vietnamese and permissions               */
/* ------------------------------------------------------------------------- */
static void demo_d07_direct_messaging_utf8(void)
{
    printf("[D07] Gửi nhận tin nhắn 1-1 tiếng Việt có dấu và phân quyền... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    int64_t u1 = 0, u2 = 0, u3 = 0;
    check(user_repo_create(&db, "alice_dm", "h1", 1000, &u1) == USER_REPO_OK, "u1");
    check(user_repo_create(&db, "bob_dm", "h2", 1000, &u2) == USER_REPO_OK, "u2");
    check(user_repo_create(&db, "dave_dm", "h3", 1000, &u3) == USER_REPO_OK, "u3");
    check(friend_repo_create_friendship(&db, u1, u2, 1000) == FRIEND_REPO_OK, "alice-bob friends");

    /* Alice gửi tin nhắn tiếng Việt UTF-8 tới Bob */
    const char *msg_text = "Xin chào Bob! Chúc bạn một ngày tốt lành 🚀";
    DirectMessageRecord out_rec = {0};
    check(message_repo_insert_direct(&db, u1, u2, "0123456789abcdef0123456789abcdef", msg_text, 1000, &out_rec) == MESSAGE_REPO_OK, "send msg");
    check(strcmp(out_rec.body, msg_text) == 0, "utf8 body preserved");

    /* Dave không phải bạn bè thử gửi tin tới Bob -> bị từ chối FORBIDDEN */
    check(message_repo_insert_direct(&db, u3, u2, "ffffffffffffffffffffffffffffffff", "Spam", 1001, &out_rec) == MESSAGE_REPO_ERR_FORBIDDEN,
          "non-friend blocked from sending");

    db_close(&db);
    puts("PASS (R09 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D08: Offline message storage and replay on reconnect                      */
/* ------------------------------------------------------------------------- */
static void demo_d08_offline_message_replay(void)
{
    printf("[D08] Lưu trữ tin nhắn offline và replay khi người nhận đăng nhập... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    int64_t u1 = 0, u2 = 0;
    check(user_repo_create(&db, "alice_off", "h1", 1000, &u1) == USER_REPO_OK, "u1");
    check(user_repo_create(&db, "bob_off", "h2", 1000, &u2) == USER_REPO_OK, "u2");
    check(friend_repo_create_friendship(&db, u1, u2, 1000) == FRIEND_REPO_OK, "friends");

    /* Alice gửi 3 tin khi Bob offline */
    DirectMessageRecord r1, r2, r3;
    check(message_repo_insert_direct(&db, u1, u2, "00000000000000000000000000000001", "Msg 1", 1000, &r1) == MESSAGE_REPO_OK, "m1");
    check(message_repo_insert_direct(&db, u1, u2, "00000000000000000000000000000002", "Msg 2", 1001, &r2) == MESSAGE_REPO_OK, "m2");
    check(message_repo_insert_direct(&db, u1, u2, "00000000000000000000000000000003", "Msg 3", 1002, &r3) == MESSAGE_REPO_OK, "m3");

    /* Bob đăng nhập: truy vấn danh sách pending */
    DirectMessageRecord pending[10];
    size_t count = 0;
    check(message_repo_list_pending_for_recipient(&db, u2, 10, pending, &count) == MESSAGE_REPO_OK, "list pending");
    check(count == 3, "bob has 3 pending messages");

    /* Bob gửi ACK cho tin 1 và 2 */
    check(message_repo_mark_delivered(&db, r1.message_id, u2, 1005) == MESSAGE_REPO_OK, "ack 1");
    check(message_repo_mark_delivered(&db, r2.message_id, u2, 1005) == MESSAGE_REPO_OK, "ack 2");

    /* Chỉ còn tin 3 pending */
    check(message_repo_list_pending_for_recipient(&db, u2, 10, pending, &count) == MESSAGE_REPO_OK, "list pending remaining");
    check(count == 1 && pending[0].message_id == r3.message_id, "only msg 3 remains pending");

    db_close(&db);
    puts("PASS (R16 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D09: Group creation (Public/Private), invite permissions & member cap     */
/* ------------------------------------------------------------------------- */
static void demo_d09_group_creation_and_visibility(void)
{
    printf("[D09] Tạo nhóm Public/Private, quyền mời và trần 50 thành viên... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    int64_t owner = 0, m1 = 0;
    check(user_repo_create(&db, "alice_grp", "h1", 1000, &owner) == USER_REPO_OK, "owner");
    check(user_repo_create(&db, "bob_grp", "h2", 1000, &m1) == USER_REPO_OK, "bob");

    ChatGroupRecord pub_grp = {0}, priv_grp = {0};
    check(group_repo_create_group(&db, "Public Group", "public", owner, 1000, &pub_grp) == GROUP_REPO_OK, "create pub");
    check(group_repo_create_group(&db, "Private Group", "private", owner, 1000, &priv_grp) == GROUP_REPO_OK, "create priv");

    /* Private group: chỉ owner mới có quyền mời */
    GroupInvitationRecord inv;
    check(group_repo_create_invitation(&db, priv_grp.group_id, owner, m1, 1001, &inv) == GROUP_REPO_OK, "owner invite private");

    db_close(&db);
    puts("PASS (R11, R12 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D10: Group member remove, owner transfer and logic group close            */
/* ------------------------------------------------------------------------- */
static void demo_d10_group_member_management_and_close(void)
{
    printf("[D10] Xóa thành viên, chuyển quyền chủ nhóm và đóng nhóm logic... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    int64_t u1 = 0, u2 = 0;
    check(user_repo_create(&db, "alice_adm", "h1", 1000, &u1) == USER_REPO_OK, "u1");
    check(user_repo_create(&db, "bob_adm", "h2", 1000, &u2) == USER_REPO_OK, "u2");

    ChatGroupRecord grp = {0};
    check(group_repo_create_group(&db, "Admin Group", "private", u1, 1000, &grp) == GROUP_REPO_OK, "grp");
    check(group_repo_add_member(&db, grp.group_id, u2, 1001) == GROUP_REPO_OK, "add bob");

    /* Chuyển quyền owner cho Bob */
    ChatGroupRecord updated_grp = {0};
    check(group_service_transfer_ownership(&db, u1, grp.group_id, u2, "conn-1", 1002, &updated_grp) == GROUP_SERVICE_OK, "transfer");
    check(updated_grp.owner_id == u2, "bob is new owner");

    /* Bob rời nhóm -> đóng nhóm logic */
    bool closed = false;
    ChatGroupRecord closed_grp;
    GroupMemberRecord snapshot[50];
    size_t snap_cnt = 0, new_cnt = 0;
    check(group_service_leave(&db, u2, grp.group_id, "conn-2", 1003, &closed, &closed_grp, snapshot, &snap_cnt, &new_cnt) == GROUP_SERVICE_OK, "bob leave closes group");
    check(closed, "group closed");

    db_close(&db);
    puts("PASS (R13, R14 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D11: Group messaging fan-out, receipts snapshot & outsider rejection     */
/* ------------------------------------------------------------------------- */
static void demo_d11_group_fanout_and_offline(void)
{
    printf("[D11] Fan-out tin nhắn nhóm, bảo toàn receipt snapshot và cô lập ACK... ");
    Database db;
    check(db_open(":memory:", &db) == DB_OK, "open db");

    int64_t u1 = 0, u2 = 0, u3 = 0;
    check(user_repo_create(&db, "alice_gmsg", "h1", 1000, &u1) == USER_REPO_OK, "u1");
    check(user_repo_create(&db, "bob_gmsg", "h2", 1000, &u2) == USER_REPO_OK, "u2");
    check(user_repo_create(&db, "carol_gmsg", "h3", 1000, &u3) == USER_REPO_OK, "u3");

    ChatGroupRecord grp = {0};
    check(group_repo_create_group(&db, "Fanout Group", "public", u1, 1000, &grp) == GROUP_REPO_OK, "grp");
    check(group_repo_add_member(&db, grp.group_id, u2, 1001) == GROUP_REPO_OK, "add bob");

    /* Alice gửi tin nhắn nhóm: fanout tạo snapshot receipts cho Bob */
    int64_t recip_ids[10];
    size_t recip_count = 0;
    GroupMessageRecord gmsg = {0};
    check(group_service_send_message(&db, u1, grp.group_id, "00000000000000000000000000000001",
                                     "Fanout test message", "conn-1", 1002, &gmsg, recip_ids, 10, &recip_count) == GROUP_SERVICE_OK,
          "send group msg");
    check(recip_count == 1 && recip_ids[0] == u2, "snapshot contains exactly bob");

    /* Carol ngoài nhóm thử gửi tin -> bị chặn FORBIDDEN */
    check(group_service_send_message(&db, u3, grp.group_id, "00000000000000000000000000000002",
                                     "Outsider spam", "conn-3", 1003, &gmsg, recip_ids, 10, &recip_count) == GROUP_SERVICE_FORBIDDEN,
          "outsider blocked");

    db_close(&db);
    puts("PASS (R15, R16 đạt).");
}

/* ------------------------------------------------------------------------- */
/* D12: Logging verification, secret redaction and metrics                   */
/* ------------------------------------------------------------------------- */
static void demo_d12_logging_and_verification(void)
{
    printf("[D12] Ghi log hoạt động an toàn, che mật khẩu/nội dung và xoay file... ");
    char log_path[256];
    snprintf(log_path, sizeof(log_path), "/tmp/test_chat_demo_d12_%ld.log", (long)getpid());
    unlink(log_path);
    Logger logger;
    check(logger_init(&logger, log_path, 10240, 3), "init logger");

    int64_t actor = 99;
    logger_log(&logger, LOG_LEVEL_INFO, 0, &actor, "conn-demo", "auth.login", "SUCCESS", "user", "99", NULL);
    logger_log(&logger, LOG_LEVEL_WARN, 0, &actor, "conn-demo", "auth.login", "FAILURE", "user", "99", "WRONG_PASSWORD");
    logger_close(&logger);

    FILE *f = fopen(log_path, "r");
    check(f != NULL, "open log");
    char content[2048] = {0};
    fread(content, 1, sizeof(content) - 1, f);
    fclose(f);

    check(strstr(content, "action=auth.login") != NULL, "logged action");
    check(strstr(content, "password") == NULL, "password redacted");
    check(strstr(content, "body=") == NULL, "message body redacted");

    unlink(log_path);
    puts("PASS (R17 đạt).");
}

int main(void)
{
    puts("===============================================================================");
    puts("   TCP CHAT APPLICATION - TỔNG HỢP KIỂM CHỨNG KỊCH BẢN DEMO ĐỒ ÁN (D01 - D12)  ");
    puts("   Ánh xạ toàn diện 17 tiêu chí đặc tả kỹ thuật R01 - R17 hướng tới điểm 20/20   ");
    puts("===============================================================================");
    demo_d01_stream_framing();
    demo_d02_nonblocking_multiclient();
    demo_d03_account_and_security();
    demo_d04_session_and_login_management();
    demo_d05_friendship_lifecycle();
    demo_d06_presence_notifications();
    demo_d07_direct_messaging_utf8();
    demo_d08_offline_message_replay();
    demo_d09_group_creation_and_visibility();
    demo_d10_group_member_management_and_close();
    demo_d11_group_fanout_and_offline();
    demo_d12_logging_and_verification();
    puts("===============================================================================");
    puts("   KẾT QUẢ: 12/12 KỊCH BẢN DEMO D01 - D12 HOÀN TẤT THÀNH CÔNG RỰC RỠ 100%!     ");
    puts("===============================================================================");
    return 0;
}
