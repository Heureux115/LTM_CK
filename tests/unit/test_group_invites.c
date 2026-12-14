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
#include "server/repos/group_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/auth.h"
#include "server/services/groups.h"
#include "server/services/password.h"
#include "shared/buffer.h"
#include "shared/frame.h"
#include "shared/protocol.h"

#define TEST_DB_PATH "/tmp/test_chat_group_invites.db"

typedef struct {
    int64_t last_recipient_user_id;
    ByteBuffer last_event_frame;
    bool event_received;
    int event_count;
    char last_event_type[64];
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
    rec->event_count++;

    if (frame_buf->length >= 4) {
        cJSON *j = cJSON_ParseWithLength((const char *)frame_buf->data + 4, frame_buf->length - 4);
        if (j != NULL) {
            cJSON *t = cJSON_GetObjectItem(j, "type");
            if (t != NULL && cJSON_IsString(t)) {
                snprintf(rec->last_event_type, sizeof(rec->last_event_type), "%s", t->valuestring);
            }
            cJSON_Delete(j);
        }
    }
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

static int64_t create_test_user(Database *db, const char *username)
{
    UserRecord user = {0};
    AuthServiceResult ares = auth_service_register(db, username, "Password123", 11, "conn-reg", 1000, &user);
    assert(ares == AUTH_SERVICE_OK);
    return user.user_id;
}

static cJSON *dispatch_json(Database *db, SessionManager *sm, int64_t auth_user_id,
                            const char *conn_id, const char *json_str)
{
    RequestCache cache;
    request_cache_init(&cache);
    uint64_t high_water = 0;
    ByteBuffer out = {0};
    buffer_init(&out, 4096);

    if (auth_user_id > 0) {
        session_manager_bind(sm, auth_user_id, conn_id, 1, 1000);
    }

    RouterResult rres = router_handle_frame(
        (const unsigned char *)json_str, strlen(json_str),
        &out, &cache, &high_water, db, sm, conn_id, 1);
    if (rres != ROUTER_OK) {
        printf("\nROUTER FAILED: rres=%d json=%s\n", (int)rres, json_str);
    }
    assert(rres == ROUTER_OK);

    cJSON *resp = NULL;
    if (out.length >= 4) {
        resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    }
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    return resp;
}

/* 1. Test group.create: auth check, validation, public & private creation */
static void test_group_create(void)
{
    printf("1. test_group_create: tạo nhóm, phân quyền auth, validation... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t u1 = create_test_user(&db, "user_one");

    /* 1.1 Chưa đăng nhập -> AUTH_REQUIRED */
    cJSON *resp = dispatch_json(&db, &sm, 0, "conn1",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.create\",\"request_id\":\"1\","
        "\"data\":{\"name\":\"Dev Team\",\"visibility\":\"public\"}}");
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "AUTH_REQUIRED") == 0);
    cJSON_Delete(resp);

    /* 1.2 Thiếu visibility -> VALIDATION_ERROR */
    resp = dispatch_json(&db, &sm, u1, "conn1",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.create\",\"request_id\":\"2\","
        "\"data\":{\"name\":\"Dev Team\"}}");
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "VALIDATION_ERROR") == 0);
    cJSON_Delete(resp);

    /* 1.3 Tên rỗng -> VALIDATION_ERROR */
    resp = dispatch_json(&db, &sm, u1, "conn1",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.create\",\"request_id\":\"3\","
        "\"data\":{\"name\":\"   \",\"visibility\":\"public\"}}");
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "VALIDATION_ERROR") == 0);
    cJSON_Delete(resp);

    /* 1.4 Tạo nhóm public hợp lệ */
    resp = dispatch_json(&db, &sm, u1, "conn1",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.create\",\"request_id\":\"4\","
        "\"data\":{\"name\":\"Backend Devs\",\"visibility\":\"public\"}}");
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *data = cJSON_GetObjectItem(resp, "data");
    cJSON *grp = cJSON_GetObjectItem(data, "group");
    assert(grp != NULL);
    assert(strcmp(cJSON_GetObjectItem(grp, "name")->valuestring, "Backend Devs") == 0);
    assert(strcmp(cJSON_GetObjectItem(grp, "visibility")->valuestring, "public") == 0);
    assert(cJSON_GetObjectItem(grp, "member_count")->valueint == 1);
    char u1_str[32];
    snprintf(u1_str, sizeof(u1_str), "%lld", (long long)u1);
    assert(strcmp(cJSON_GetObjectItem(grp, "owner_user_id")->valuestring, u1_str) == 0);
    cJSON_Delete(resp);

    /* 1.5 Tạo nhóm private hợp lệ */
    resp = dispatch_json(&db, &sm, u1, "conn1",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.create\",\"request_id\":\"5\","
        "\"data\":{\"name\":\"Secret Club\",\"visibility\":\"private\"}}");
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    grp = cJSON_GetObjectItem(cJSON_GetObjectItem(resp, "data"), "group");
    assert(strcmp(cJSON_GetObjectItem(grp, "visibility")->valuestring, "private") == 0);
    cJSON_Delete(resp);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 2. Test group.invite.send: permissions between public and private groups */
static void test_group_invite_send_permissions(void)
{
    printf("2. test_group_invite_send_permissions: quyền mời theo visibility public/private... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t stranger = create_test_user(&db, "stranger_user");
    create_test_user(&db, "target_user");

    /* Tạo 1 nhóm private */
    ChatGroupRecord priv_grp = {0};
    group_repo_create_group(&db, "Private Core", "private", owner, 1000, &priv_grp);

    /* Người lạ (non-owner) cố mời vào nhóm private -> FORBIDDEN */
    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\",\"username\":\"target_user\"}}", (long long)priv_grp.group_id);
    cJSON *resp = dispatch_json(&db, &sm, stranger, "conn_s", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp);

    /* Owner mời vào nhóm private -> OK */
    resp = dispatch_json(&db, &sm, owner, "conn_o", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *inv = cJSON_GetObjectItem(cJSON_GetObjectItem(resp, "data"), "invitation");
    assert(inv != NULL);
    assert(strcmp(cJSON_GetObjectItem(inv, "status")->valuestring, "pending") == 0);
    cJSON_Delete(resp);

    /* Tạo 1 nhóm public */
    ChatGroupRecord pub_grp = {0};
    group_repo_create_group(&db, "Public Space", "public", owner, 1000, &pub_grp);

    /* Người lạ (non-member) biết group_id mời vào nhóm public -> OK! */
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"2\","
        "\"data\":{\"group_id\":\"%lld\",\"username\":\"target_user\"}}", (long long)pub_grp.group_id);
    resp = dispatch_json(&db, &sm, stranger, "conn_s", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON_Delete(resp);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 3. Test group.invite.send: validation and conflict rules */
static void test_group_invite_send_validation_and_conflicts(void)
{
    printf("3. test_group_invite_send_validation_and_conflicts: tự mời, đã là member, đã pending, nhóm đóng... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t target = create_test_user(&db, "target_user");

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Dev Lab", "public", owner, 1000, &grp);

    /* 3.1 Tự mời chính mình -> VALIDATION_ERROR */
    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\",\"username\":\"owner_user\"}}", (long long)grp.group_id);
    cJSON *resp = dispatch_json(&db, &sm, owner, "conn1", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "VALIDATION_ERROR") == 0);
    cJSON_Delete(resp);

    /* 3.2 Username không tồn tại -> NOT_FOUND */
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"2\","
        "\"data\":{\"group_id\":\"%lld\",\"username\":\"non_existent_user\"}}", (long long)grp.group_id);
    resp = dispatch_json(&db, &sm, owner, "conn1", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "NOT_FOUND") == 0);
    cJSON_Delete(resp);

    /* 3.3 Mời thành công lần 1 */
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"3\","
        "\"data\":{\"group_id\":\"%lld\",\"username\":\"target_user\"}}", (long long)grp.group_id);
    resp = dispatch_json(&db, &sm, owner, "conn1", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON_Delete(resp);

    /* 3.4 Mời lại người đang pending -> CONFLICT */
    resp = dispatch_json(&db, &sm, owner, "conn1", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "CONFLICT") == 0);
    cJSON_Delete(resp);

    /* 3.5 Thêm target làm member trực tiếp, sau đó thử mời -> CONFLICT */
    ChatGroupRecord grp2 = {0};
    group_repo_create_group(&db, "Dev Lab 2", "public", owner, 1000, &grp2);
    group_repo_add_member(&db, grp2.group_id, target, 1000);

    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"4\","
        "\"data\":{\"group_id\":\"%lld\",\"username\":\"target_user\"}}", (long long)grp2.group_id);
    resp = dispatch_json(&db, &sm, owner, "conn1", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "CONFLICT") == 0);
    cJSON_Delete(resp);

    /* 3.6 Mời vào nhóm đã đóng -> GROUP_CLOSED */
    group_repo_close_group(&db, grp2.group_id, 2000);
    int64_t target3 = create_test_user(&db, "target_user_three");
    (void)target3;
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"5\","
        "\"data\":{\"group_id\":\"%lld\",\"username\":\"target_user_three\"}}", (long long)grp2.group_id);
    resp = dispatch_json(&db, &sm, owner, "conn1", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "GROUP_CLOSED") == 0);
    cJSON_Delete(resp);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 4. Test group.invite.send: member cap limit 50 */
static void test_group_invite_send_member_cap(void)
{
    printf("4. test_group_invite_send_member_cap: trần 50 thành viên -> LIMIT_EXCEEDED... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t owner = create_test_user(&db, "owner_user");
    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Big Group", "public", owner, 1000, &grp);

    /* Thêm 49 thành viên nữa vào để đạt đủ 50 */
    for (int i = 2; i <= 50; i++) {
        char uname[32];
        snprintf(uname, sizeof(uname), "user_num_%02d", i);
        int64_t uid = create_test_user(&db, uname);
        GroupRepoResult add_res = group_repo_add_member(&db, grp.group_id, uid, 1000 + i);
        assert(add_res == GROUP_REPO_OK);
    }

    create_test_user(&db, "excess_user");

    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\",\"username\":\"excess_user\"}}", (long long)grp.group_id);
    cJSON *resp = dispatch_json(&db, &sm, owner, "conn1", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "LIMIT_EXCEEDED") == 0);
    cJSON_Delete(resp);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 5. Test group.invite.send: server push event group.invite.received */
static void test_group_invite_send_push_notification(void)
{
    printf("5. test_group_invite_send_push_notification: đẩy event group.invite.received tới invitee... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    memset(&g_mock_receiver, 0, sizeof(g_mock_receiver));
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t invitee = create_test_user(&db, "invitee_user");

    /* Invitee đang online */
    session_manager_bind(&sm, invitee, "conn_invitee", 1, 1000);

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Push Team", "public", owner, 1000, &grp);

    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\",\"username\":\"invitee_user\"}}", (long long)grp.group_id);

    cJSON *resp = dispatch_json(&db, &sm, owner, "conn_owner", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON_Delete(resp);

    /* Kiểm tra mock receiver nhận được event */
    assert(g_mock_receiver.event_received);
    assert(g_mock_receiver.last_recipient_user_id == invitee);

    /* Parse frame của event */
    assert(g_mock_receiver.last_event_frame.length >= 4);
    cJSON *ev_json = cJSON_ParseWithLength(
        (const char *)g_mock_receiver.last_event_frame.data + 4,
        g_mock_receiver.last_event_frame.length - 4);
    assert(ev_json != NULL);
    assert(strcmp(cJSON_GetObjectItem(ev_json, "type")->valuestring, "group.invite.received") == 0);
    cJSON *data = cJSON_GetObjectItem(ev_json, "data");
    cJSON *inv = cJSON_GetObjectItem(data, "invitation");
    assert(inv != NULL);
    assert(strcmp(cJSON_GetObjectItem(inv, "group_name")->valuestring, "Push Team") == 0);
    assert(strcmp(cJSON_GetObjectItem(inv, "status")->valuestring, "pending") == 0);

    cJSON_Delete(ev_json);
    buffer_destroy(&g_mock_receiver.last_event_frame);
    router_set_notification_dispatcher(NULL, NULL);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 6. Test group.invite.list: phân trang cursor lời mời pending */
static void test_group_invite_list_and_pagination(void)
{
    printf("6. test_group_invite_list_and_pagination: xem danh sách lời mời pending và phân trang... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t invitee = create_test_user(&db, "invitee_user");

    /* Tạo 5 nhóm và gửi 5 lời mời tới invitee */
    for (int i = 1; i <= 5; i++) {
        char gname[32];
        snprintf(gname, sizeof(gname), "Group_%d", i);
        ChatGroupRecord grp = {0};
        group_repo_create_group(&db, gname, "public", owner, 1000 + i, &grp);
        GroupInvitationRecord inv = {0};
        group_repo_create_invitation(&db, grp.group_id, owner, invitee, 1000 + i, &inv);
    }

    /* 6.1 Trang 1 với limit = 2 */
    cJSON *resp = dispatch_json(&db, &sm, invitee, "conn_inv",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.list\",\"request_id\":\"1\","
        "\"data\":{\"limit\":2}}");
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *data = cJSON_GetObjectItem(resp, "data");
    cJSON *items = cJSON_GetObjectItem(data, "items");
    assert(cJSON_GetArraySize(items) == 2);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(data, "has_more")));
    char next_id_buf[64] = {0};
    snprintf(next_id_buf, sizeof(next_id_buf), "%s", cJSON_GetObjectItem(data, "next_after_id")->valuestring);
    cJSON_Delete(resp);

    /* 6.2 Trang 2 với after_id */
    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.list\",\"request_id\":\"2\","
        "\"data\":{\"limit\":2,\"after_id\":\"%s\"}}", next_id_buf);
    resp = dispatch_json(&db, &sm, invitee, "conn_inv", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    data = cJSON_GetObjectItem(resp, "data");
    items = cJSON_GetObjectItem(data, "items");
    assert(cJSON_GetArraySize(items) == 2);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(data, "has_more")));
    snprintf(next_id_buf, sizeof(next_id_buf), "%s", cJSON_GetObjectItem(data, "next_after_id")->valuestring);
    cJSON_Delete(resp);

    /* 6.3 Trang 3 với after_id tiếp theo */
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.list\",\"request_id\":\"3\","
        "\"data\":{\"limit\":2,\"after_id\":\"%s\"}}", next_id_buf);
    resp = dispatch_json(&db, &sm, invitee, "conn_inv", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    data = cJSON_GetObjectItem(resp, "data");
    items = cJSON_GetObjectItem(data, "items");
    assert(cJSON_GetArraySize(items) == 1);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(data, "has_more")));
    cJSON_Delete(resp);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 7. Test group.invite.accept: luồng chấp nhận lời mời và server push */
static void test_group_invite_accept_flow(void)
{
    printf("7. test_group_invite_accept_flow: chấp nhận lời mời, gia nhập nhóm, server push... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    memset(&g_mock_receiver, 0, sizeof(g_mock_receiver));
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t invitee = create_test_user(&db, "invitee_user");
    int64_t stranger = create_test_user(&db, "stranger_user");

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Alpha Team", "public", owner, 1000, &grp);
    GroupInvitationRecord inv = {0};
    group_repo_create_invitation(&db, grp.group_id, owner, invitee, 1000, &inv);

    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.accept\",\"request_id\":\"1\","
        "\"data\":{\"invitation_id\":\"%lld\"}}", (long long)inv.invitation_id);

    /* 7.1 Người lạ không phải invitee cố accept -> FORBIDDEN */
    cJSON *resp = dispatch_json(&db, &sm, stranger, "conn_s", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp);

    /* 7.2 Invitee accept hợp lệ */
    g_mock_receiver.event_count = 0;
    resp = dispatch_json(&db, &sm, invitee, "conn_i", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *data = cJSON_GetObjectItem(resp, "data");
    cJSON *grp_obj = cJSON_GetObjectItem(data, "group");
    assert(grp_obj != NULL);
    assert(cJSON_GetObjectItem(grp_obj, "member_count")->valueint == 2);
    cJSON_Delete(resp);

    /* Kiểm tra DB: invitee đã là member của nhóm */
    bool is_m = false;
    group_repo_is_member(&db, grp.group_id, invitee, &is_m);
    assert(is_m);

    /* Kiểm tra push event: đã phát event */
    assert(g_mock_receiver.event_count > 0);

    /* 7.3 Accept lại lời mời đã resolved -> CONFLICT */
    resp = dispatch_json(&db, &sm, invitee, "conn_i", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "CONFLICT") == 0);
    cJSON_Delete(resp);

    buffer_destroy(&g_mock_receiver.last_event_frame);
    router_set_notification_dispatcher(NULL, NULL);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 8. Test group.invite.reject: luồng từ chối lời mời */
static void test_group_invite_reject_flow(void)
{
    printf("8. test_group_invite_reject_flow: từ chối lời mời và server push... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    memset(&g_mock_receiver, 0, sizeof(g_mock_receiver));
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t invitee = create_test_user(&db, "invitee_user");
    int64_t stranger = create_test_user(&db, "stranger_user");

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Beta Team", "public", owner, 1000, &grp);
    GroupInvitationRecord inv = {0};
    group_repo_create_invitation(&db, grp.group_id, owner, invitee, 1000, &inv);

    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.reject\",\"request_id\":\"1\","
        "\"data\":{\"invitation_id\":\"%lld\"}}", (long long)inv.invitation_id);

    /* 8.1 Người lạ cố reject -> FORBIDDEN */
    cJSON *resp = dispatch_json(&db, &sm, stranger, "conn_s", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp);

    /* 8.2 Invitee reject hợp lệ */
    g_mock_receiver.event_count = 0;
    resp = dispatch_json(&db, &sm, invitee, "conn_i", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *data = cJSON_GetObjectItem(resp, "data");
    assert(strcmp(cJSON_GetObjectItem(data, "status")->valuestring, "rejected") == 0);
    cJSON_Delete(resp);

    /* Kiểm tra DB: invitee KHÔNG phải là member */
    bool is_m = false;
    group_repo_is_member(&db, grp.group_id, invitee, &is_m);
    assert(!is_m);

    /* Kiểm tra status trong DB là rejected */
    GroupInvitationRecord updated_inv = {0};
    group_repo_find_invitation_by_id(&db, inv.invitation_id, &updated_inv);
    assert(strcmp(updated_inv.status, "rejected") == 0);

    /* 8.3 Reject lại lần nữa -> CONFLICT */
    resp = dispatch_json(&db, &sm, invitee, "conn_i", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "CONFLICT") == 0);
    cJSON_Delete(resp);

    buffer_destroy(&g_mock_receiver.last_event_frame);
    router_set_notification_dispatcher(NULL, NULL);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 9. Test group.invites over TCP socketpair: complete binary frame round-trip */
static void test_group_invites_over_socket(void)
{
    printf("9. test_group_invites_over_socket: kiểm thử qua TCP socketpair... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t owner = create_test_user(&db, "owner_user");
    create_test_user(&db, "invitee_user");

    int sockets[2];
    int sp_res = socketpair(AF_UNIX, SOCK_STREAM, 0, sockets);
    assert(sp_res == 0);

    Connection conn = {0};
    assert(connection_init(&conn, sockets[0]) == BUFFER_OK);
    connection_set_db(&conn, &db);
    connection_set_session_manager(&conn, &sm);

    char conn_id[32];
    snprintf(conn_id, sizeof(conn_id), "conn-%d", sockets[0]);
    assert(session_manager_bind(&sm, owner, conn_id, conn.generation, 1000) == SESSION_OK);

    /* Client gửi group.create qua socket */
    const char *create_json =
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.create\",\"request_id\":\"1\","
        "\"data\":{\"name\":\"Socket Group\",\"visibility\":\"public\"}}";
    ByteBuffer send_buf = {0};
    buffer_init(&send_buf, 512);
    frame_encode(&send_buf, create_json, strlen(create_json));
    ssize_t sent = write(sockets[1], send_buf.data, send_buf.length);
    assert(sent == (ssize_t)send_buf.length);
    buffer_destroy(&send_buf);

    /* Server đọc và xử lý */
    size_t frames = 0;
    ConnectionReceiveResult recv_res = connection_receive(&conn, &frames);
    assert(recv_res == CONNECTION_RECEIVE_OK);
    assert(frames == 1);
    assert(connection_flush(&conn));

    /* Client đọc response từ socket */
    unsigned char resp_raw[1024];
    ssize_t recvd = read(sockets[1], resp_raw, sizeof(resp_raw));
    assert(recvd > 4);

    cJSON *resp_json = cJSON_ParseWithLength((const char *)resp_raw + 4, recvd - 4);
    assert(resp_json != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp_json, "ok")));
    cJSON *grp = cJSON_GetObjectItem(cJSON_GetObjectItem(resp_json, "data"), "group");
    assert(strcmp(cJSON_GetObjectItem(grp, "name")->valuestring, "Socket Group") == 0);
    const char *gid_str = cJSON_GetObjectItem(grp, "group_id")->valuestring;
    assert(gid_str != NULL);

    /* Client gửi tiếp group.invite.send qua socket */
    char invite_json[512];
    snprintf(invite_json, sizeof(invite_json),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.invite.send\",\"request_id\":\"2\","
        "\"data\":{\"group_id\":\"%s\",\"username\":\"invitee_user\"}}", gid_str);
    buffer_init(&send_buf, 512);
    frame_encode(&send_buf, invite_json, strlen(invite_json));
    sent = write(sockets[1], send_buf.data, send_buf.length);
    assert(sent == (ssize_t)send_buf.length);
    buffer_destroy(&send_buf);

    recv_res = connection_receive(&conn, &frames);
    assert(recv_res == CONNECTION_RECEIVE_OK);
    assert(frames == 1);
    assert(connection_flush(&conn));

    recvd = read(sockets[1], resp_raw, sizeof(resp_raw));
    assert(recvd > 4);
    cJSON *inv_resp_json = cJSON_ParseWithLength((const char *)resp_raw + 4, recvd - 4);
    assert(inv_resp_json != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(inv_resp_json, "ok")));

    cJSON_Delete(inv_resp_json);
    cJSON_Delete(resp_json);
    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    printf("PASS\n");
}

int main(void)
{
    printf("=== Chạy kiểm thử Endpoints Group Invitations & Lifecycle (test_group_invites) ===\n");
    test_group_create();
    test_group_invite_send_permissions();
    test_group_invite_send_validation_and_conflicts();
    test_group_invite_send_member_cap();
    test_group_invite_send_push_notification();
    test_group_invite_list_and_pagination();
    test_group_invite_accept_flow();
    test_group_invite_reject_flow();
    test_group_invites_over_socket();
    printf("=== Hoàn tất: 9/9 test cases của Group Invitations thành công! ===\n");
    return 0;
}
