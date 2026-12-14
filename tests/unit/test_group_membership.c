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

#define TEST_DB_PATH "/tmp/test_chat_group_membership.db"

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
    assert(rres == ROUTER_OK);

    cJSON *resp = NULL;
    if (out.length >= 4) {
        resp = cJSON_ParseWithLength((const char *)out.data + 4, out.length - 4);
    }
    buffer_destroy(&out);
    request_cache_destroy(&cache);
    return resp;
}

/* 1. Test group.list: danh sách nhóm đang tham gia và phân trang cursor */
static void test_group_list(void)
{
    printf("1. test_group_list: danh sách nhóm đang mở và phân trang... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t u1 = create_test_user(&db, "user_one");
    int64_t u2 = create_test_user(&db, "user_two");

    /* Tạo 5 nhóm cho u1 */
    for (int i = 1; i <= 5; i++) {
        char gname[32];
        snprintf(gname, sizeof(gname), "Group_%d", i);
        ChatGroupRecord grp = {0};
        group_repo_create_group(&db, gname, "public", u1, 1000 + i, &grp);
        if (i == 1) {
            /* Nhóm 1 đóng lại -> không xuất hiện trong group.list */
            group_repo_close_group(&db, grp.group_id, 2000);
        }
    }

    /* Tạo 1 nhóm cho u2 (u1 không tham gia) */
    ChatGroupRecord grp_u2 = {0};
    group_repo_create_group(&db, "U2 Solo Group", "public", u2, 1000, &grp_u2);

    /* 1.1 Chưa login -> AUTH_REQUIRED */
    cJSON *resp = dispatch_json(&db, &sm, 0, "conn1",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.list\",\"request_id\":\"1\",\"data\":{}}");
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON_Delete(resp);

    /* 1.2 Query trang 1 với limit = 2 (u1 có 4 nhóm mở: Group 2, 3, 4, 5) */
    resp = dispatch_json(&db, &sm, u1, "conn1",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.list\",\"request_id\":\"2\","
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

    /* 1.3 Query trang 2 với after_id */
    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.list\",\"request_id\":\"3\","
        "\"data\":{\"limit\":2,\"after_id\":\"%s\"}}", next_id_buf);
    resp = dispatch_json(&db, &sm, u1, "conn1", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    data = cJSON_GetObjectItem(resp, "data");
    items = cJSON_GetObjectItem(data, "items");
    assert(cJSON_GetArraySize(items) == 2);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(data, "has_more")));
    cJSON_Delete(resp);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 2. Test group.closed.list: danh sách nhóm đã đóng theo snapshot thành viên */
static void test_group_closed_list(void)
{
    printf("2. test_group_closed_list: nhóm đã đóng theo snapshot lúc đóng... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t member = create_test_user(&db, "member_user");
    int64_t outsider = create_test_user(&db, "outsider_user");

    /* Tạo nhóm 1 có owner và member, sau đó đóng */
    ChatGroupRecord grp1 = {0};
    group_repo_create_group(&db, "Closed Team 1", "public", owner, 1000, &grp1);
    group_repo_add_member(&db, grp1.group_id, member, 1001);
    group_repo_close_group(&db, grp1.group_id, 2000);

    /* Tạo nhóm 2 chỉ có owner, sau đó đóng */
    ChatGroupRecord grp2 = {0};
    group_repo_create_group(&db, "Closed Team 2", "public", owner, 1002, &grp2);
    group_repo_close_group(&db, grp2.group_id, 2002);

    /* 2.1 Member truy vấn -> chỉ thấy Closed Team 1 */
    cJSON *resp = dispatch_json(&db, &sm, member, "conn_m",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.closed.list\",\"request_id\":\"1\",\"data\":{}}");
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *data = cJSON_GetObjectItem(resp, "data");
    cJSON *items = cJSON_GetObjectItem(data, "items");
    assert(cJSON_GetArraySize(items) == 1);
    cJSON *item0 = cJSON_GetArrayItem(items, 0);
    assert(strcmp(cJSON_GetObjectItem(item0, "group_name")->valuestring, "Closed Team 1") == 0);
    assert(strcmp(cJSON_GetObjectItem(item0, "reason")->valuestring, "owner_left") == 0);
    cJSON_Delete(resp);

    /* 2.2 Outsider truy vấn -> không có nhóm nào */
    resp = dispatch_json(&db, &sm, outsider, "conn_out",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.closed.list\",\"request_id\":\"2\",\"data\":{}}");
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    data = cJSON_GetObjectItem(resp, "data");
    items = cJSON_GetObjectItem(data, "items");
    assert(cJSON_GetArraySize(items) == 0);
    cJSON_Delete(resp);

    /* 2.3 Owner truy vấn -> thấy cả 2 nhóm */
    resp = dispatch_json(&db, &sm, owner, "conn_o",
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.closed.list\",\"request_id\":\"3\",\"data\":{}}");
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    data = cJSON_GetObjectItem(resp, "data");
    items = cJSON_GetObjectItem(data, "items");
    assert(cJSON_GetArraySize(items) == 2);
    cJSON_Delete(resp);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 3. Test group.members: xem thành viên, quyền truy cập, vai trò owner/member */
static void test_group_members(void)
{
    printf("3. test_group_members: xem thành viên, kiểm tra quyền và vai trò... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t mem1 = create_test_user(&db, "mem_one");
    int64_t mem2 = create_test_user(&db, "mem_two");
    int64_t stranger = create_test_user(&db, "stranger_user");

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Core Group", "public", owner, 1000, &grp);
    group_repo_add_member(&db, grp.group_id, mem1, 1001);
    group_repo_add_member(&db, grp.group_id, mem2, 1002);

    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.members\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\"}}", (long long)grp.group_id);

    /* 3.1 Người ngoài cố xem -> FORBIDDEN */
    cJSON *resp = dispatch_json(&db, &sm, stranger, "conn_s", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp);

    /* 3.2 Member xem thành viên -> OK (3 members: owner, mem1, mem2) */
    resp = dispatch_json(&db, &sm, mem1, "conn_m1", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *data = cJSON_GetObjectItem(resp, "data");
    cJSON *items = cJSON_GetObjectItem(data, "items");
    assert(cJSON_GetArraySize(items) == 3);

    /* Kiểm tra vai trò: owner có role='owner', mem1 có role='member' */
    bool found_owner = false;
    for (int i = 0; i < 3; i++) {
        cJSON *m = cJSON_GetArrayItem(items, i);
        if (strcmp(cJSON_GetObjectItem(m, "username")->valuestring, "owner_user") == 0) {
            assert(strcmp(cJSON_GetObjectItem(m, "role")->valuestring, "owner") == 0);
            found_owner = true;
        } else {
            assert(strcmp(cJSON_GetObjectItem(m, "role")->valuestring, "member") == 0);
        }
    }
    assert(found_owner);
    cJSON_Delete(resp);

    /* 3.3 Nhóm đã đóng -> GROUP_CLOSED */
    group_repo_close_group(&db, grp.group_id, 2000);
    resp = dispatch_json(&db, &sm, mem1, "conn_m1", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "GROUP_CLOSED") == 0);
    cJSON_Delete(resp);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 4. Test group.member.remove: xóa thành viên và server push */
static void test_group_member_remove(void)
{
    printf("4. test_group_member_remove: owner xóa thành viên và server push... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    memset(&g_mock_receiver, 0, sizeof(g_mock_receiver));
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t mem1 = create_test_user(&db, "mem_one");
    int64_t mem2 = create_test_user(&db, "mem_two");

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Team Alpha", "public", owner, 1000, &grp);
    group_repo_add_member(&db, grp.group_id, mem1, 1001);
    group_repo_add_member(&db, grp.group_id, mem2, 1002);

    char req[512];

    /* 4.1 Member thường cố xóa member khác -> FORBIDDEN */
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.member.remove\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\",\"member_user_id\":\"%lld\"}}",
        (long long)grp.group_id, (long long)mem2);
    cJSON *resp = dispatch_json(&db, &sm, mem1, "conn_m1", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp);

    /* 4.2 Owner cố tự xóa chính mình -> VALIDATION_ERROR */
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.member.remove\",\"request_id\":\"2\","
        "\"data\":{\"group_id\":\"%lld\",\"member_user_id\":\"%lld\"}}",
        (long long)grp.group_id, (long long)owner);
    resp = dispatch_json(&db, &sm, owner, "conn_o", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "VALIDATION_ERROR") == 0);
    cJSON_Delete(resp);

    /* 4.3 Owner xóa mem2 hợp lệ */
    g_mock_receiver.event_count = 0;
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.member.remove\",\"request_id\":\"3\","
        "\"data\":{\"group_id\":\"%lld\",\"member_user_id\":\"%lld\"}}",
        (long long)grp.group_id, (long long)mem2);
    resp = dispatch_json(&db, &sm, owner, "conn_o", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *data = cJSON_GetObjectItem(resp, "data");
    assert(cJSON_IsTrue(cJSON_GetObjectItem(data, "removed")));
    cJSON_Delete(resp);

    /* Kiểm tra DB: mem2 không còn trong nhóm */
    bool is_m = false;
    group_repo_is_member(&db, grp.group_id, mem2, &is_m);
    assert(!is_m);

    /* Kiểm tra server push event: group.member.changed đã phát */
    assert(g_mock_receiver.event_count > 0);
    assert(strcmp(g_mock_receiver.last_event_type, "group.member.changed") == 0);

    /* 4.4 Xóa lại người đã bị xóa -> NOT_FOUND */
    resp = dispatch_json(&db, &sm, owner, "conn_o", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "NOT_FOUND") == 0);
    cJSON_Delete(resp);

    buffer_destroy(&g_mock_receiver.last_event_frame);
    router_set_notification_dispatcher(NULL, NULL);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 5. Test group.owner.transfer: chuyển quyền chủ nhóm và server push */
static void test_group_owner_transfer(void)
{
    printf("5. test_group_owner_transfer: chuyển quyền quản trị và server push... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    memset(&g_mock_receiver, 0, sizeof(g_mock_receiver));
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t mem1 = create_test_user(&db, "mem_one");
    int64_t stranger = create_test_user(&db, "stranger_user");

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Ownership Group", "public", owner, 1000, &grp);
    group_repo_add_member(&db, grp.group_id, mem1, 1001);

    char req[512];

    /* 5.1 Non-owner chuyển quyền -> FORBIDDEN */
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.owner.transfer\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\",\"new_owner_user_id\":\"%lld\"}}",
        (long long)grp.group_id, (long long)mem1);
    cJSON *resp = dispatch_json(&db, &sm, mem1, "conn_m1", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp);

    /* 5.2 Owner tự chuyển cho chính mình -> VALIDATION_ERROR */
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.owner.transfer\",\"request_id\":\"2\","
        "\"data\":{\"group_id\":\"%lld\",\"new_owner_user_id\":\"%lld\"}}",
        (long long)grp.group_id, (long long)owner);
    resp = dispatch_json(&db, &sm, owner, "conn_o", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "VALIDATION_ERROR") == 0);
    cJSON_Delete(resp);

    /* 5.3 Owner chuyển cho người lạ không phải member -> NOT_FOUND */
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.owner.transfer\",\"request_id\":\"3\","
        "\"data\":{\"group_id\":\"%lld\",\"new_owner_user_id\":\"%lld\"}}",
        (long long)grp.group_id, (long long)stranger);
    resp = dispatch_json(&db, &sm, owner, "conn_o", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "NOT_FOUND") == 0);
    cJSON_Delete(resp);

    /* 5.4 Chuyển quyền hợp lệ cho mem1 */
    g_mock_receiver.event_count = 0;
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.owner.transfer\",\"request_id\":\"4\","
        "\"data\":{\"group_id\":\"%lld\",\"new_owner_user_id\":\"%lld\"}}",
        (long long)grp.group_id, (long long)mem1);
    resp = dispatch_json(&db, &sm, owner, "conn_o", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *grp_obj = cJSON_GetObjectItem(cJSON_GetObjectItem(resp, "data"), "group");
    char mem1_str[32];
    snprintf(mem1_str, sizeof(mem1_str), "%lld", (long long)mem1);
    assert(strcmp(cJSON_GetObjectItem(grp_obj, "owner_user_id")->valuestring, mem1_str) == 0);
    cJSON_Delete(resp);

    /* Kiểm tra DB: owner mới là mem1, owner cũ vẫn là member thường */
    ChatGroupRecord updated_grp = {0};
    group_repo_find_by_id(&db, grp.group_id, &updated_grp);
    assert(updated_grp.owner_id == mem1);

    bool is_old_owner_member = false;
    group_repo_is_member(&db, grp.group_id, owner, &is_old_owner_member);
    assert(is_old_owner_member);

    /* Kiểm tra server push event: group.owner.changed */
    assert(g_mock_receiver.event_count > 0);
    assert(strcmp(g_mock_receiver.last_event_type, "group.owner.changed") == 0);

    buffer_destroy(&g_mock_receiver.last_event_frame);
    router_set_notification_dispatcher(NULL, NULL);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 6. Test group.leave: regular member rời nhóm */
static void test_group_leave_regular_member(void)
{
    printf("6. test_group_leave_regular_member: thành viên thường rời nhóm (closed=false)... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    memset(&g_mock_receiver, 0, sizeof(g_mock_receiver));
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t mem1 = create_test_user(&db, "mem_one");
    int64_t stranger = create_test_user(&db, "stranger_user");

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Leave Lab", "public", owner, 1000, &grp);
    group_repo_add_member(&db, grp.group_id, mem1, 1001);

    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.leave\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\"}}", (long long)grp.group_id);

    /* 6.1 Người ngoài rời nhóm -> FORBIDDEN */
    cJSON *resp = dispatch_json(&db, &sm, stranger, "conn_s", req);
    assert(resp != NULL);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(resp, "ok")));
    cJSON *err = cJSON_GetObjectItem(resp, "error");
    assert(strcmp(cJSON_GetObjectItem(err, "code")->valuestring, "FORBIDDEN") == 0);
    cJSON_Delete(resp);

    /* 6.2 Mem1 rời nhóm hợp lệ -> closed = false */
    g_mock_receiver.event_count = 0;
    resp = dispatch_json(&db, &sm, mem1, "conn_m1", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *data = cJSON_GetObjectItem(resp, "data");
    assert(cJSON_IsFalse(cJSON_GetObjectItem(data, "closed")));
    cJSON_Delete(resp);

    /* Kiểm tra DB: mem1 không còn trong nhóm, nhóm vẫn mở */
    bool is_m = false;
    group_repo_is_member(&db, grp.group_id, mem1, &is_m);
    assert(!is_m);

    ChatGroupRecord grp_after = {0};
    group_repo_find_by_id(&db, grp.group_id, &grp_after);
    assert(grp_after.closed_at == 0);

    /* Push event: group.member.changed ("left") */
    assert(g_mock_receiver.event_count > 0);
    assert(strcmp(g_mock_receiver.last_event_type, "group.member.changed") == 0);

    buffer_destroy(&g_mock_receiver.last_event_frame);
    router_set_notification_dispatcher(NULL, NULL);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 7. Test group.leave: owner rời nhóm -> đóng nhóm (closed=true) và server push group.closed */
static void test_group_leave_owner_closes_group(void)
{
    printf("7. test_group_leave_owner_closes_group: chủ nhóm rời -> đóng toàn bộ nhóm (closed=true)... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    memset(&g_mock_receiver, 0, sizeof(g_mock_receiver));
    router_set_notification_dispatcher(mock_notification_dispatcher, &g_mock_receiver);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t mem1 = create_test_user(&db, "mem_one");
    int64_t invitee = create_test_user(&db, "invitee_user");

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Doomed Group", "public", owner, 1000, &grp);
    group_repo_add_member(&db, grp.group_id, mem1, 1001);

    /* Tạo một invitation pending */
    GroupInvitationRecord inv = {0};
    group_repo_create_invitation(&db, grp.group_id, owner, invitee, 1002, &inv);

    char req[512];
    snprintf(req, sizeof(req),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.leave\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\"}}", (long long)grp.group_id);

    /* Owner gọi group.leave -> closed: true */
    g_mock_receiver.event_count = 0;
    cJSON *resp = dispatch_json(&db, &sm, owner, "conn_o", req);
    assert(resp != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")));
    cJSON *data = cJSON_GetObjectItem(resp, "data");
    assert(cJSON_IsTrue(cJSON_GetObjectItem(data, "closed")));
    cJSON_Delete(resp);

    /* Kiểm tra DB: nhóm đã có closed_at > 0 */
    ChatGroupRecord grp_closed = {0};
    group_repo_find_by_id(&db, grp.group_id, &grp_closed);
    assert(grp_closed.closed_at > 0);

    /* Lời mời pending bị hủy thành 'canceled' */
    GroupInvitationRecord inv_after = {0};
    group_repo_find_invitation_by_id(&db, inv.invitation_id, &inv_after);
    assert(strcmp(inv_after.status, "canceled") == 0);

    /* Server push: group.closed được gửi tới các thành viên online */
    assert(g_mock_receiver.event_count > 0);
    assert(strcmp(g_mock_receiver.last_event_type, "group.closed") == 0);

    buffer_destroy(&g_mock_receiver.last_event_frame);
    router_set_notification_dispatcher(NULL, NULL);

    teardown_test_db(&db);
    printf("PASS\n");
}

/* 8. Test group membership over TCP socketpair: complete binary frame round-trip */
static void test_group_membership_over_socket(void)
{
    printf("8. test_group_membership_over_socket: TCP socketpair binary frame... ");
    Database db = {0};
    setup_test_db(&db);
    SessionManager sm;
    session_manager_init(&sm);

    int64_t owner = create_test_user(&db, "owner_user");
    int64_t mem1 = create_test_user(&db, "mem_one");

    ChatGroupRecord grp = {0};
    group_repo_create_group(&db, "Socket Membership", "public", owner, 1000, &grp);
    group_repo_add_member(&db, grp.group_id, mem1, 1001);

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

    /* Gửi group.members */
    char members_json[512];
    snprintf(members_json, sizeof(members_json),
        "{\"v\":1,\"kind\":\"request\",\"type\":\"group.members\",\"request_id\":\"1\","
        "\"data\":{\"group_id\":\"%lld\"}}", (long long)grp.group_id);

    ByteBuffer send_buf = {0};
    buffer_init(&send_buf, 512);
    frame_encode(&send_buf, members_json, strlen(members_json));
    ssize_t sent = write(sockets[1], send_buf.data, send_buf.length);
    assert(sent == (ssize_t)send_buf.length);
    buffer_destroy(&send_buf);

    size_t frames = 0;
    ConnectionReceiveResult recv_res = connection_receive(&conn, &frames);
    assert(recv_res == CONNECTION_RECEIVE_OK);
    assert(frames == 1);
    assert(connection_flush(&conn));

    unsigned char resp_raw[2048];
    ssize_t recvd = read(sockets[1], resp_raw, sizeof(resp_raw));
    assert(recvd > 4);

    cJSON *resp_json = cJSON_ParseWithLength((const char *)resp_raw + 4, recvd - 4);
    assert(resp_json != NULL);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(resp_json, "ok")));
    cJSON *items = cJSON_GetObjectItem(cJSON_GetObjectItem(resp_json, "data"), "items");
    assert(cJSON_GetArraySize(items) == 2);

    cJSON_Delete(resp_json);
    connection_destroy(&conn);
    close(sockets[1]);
    teardown_test_db(&db);
    printf("PASS\n");
}

int main(void)
{
    printf("=== Chạy kiểm thử Endpoints Group Membership & Lifecycle (test_group_membership) ===\n");
    test_group_list();
    test_group_closed_list();
    test_group_members();
    test_group_member_remove();
    test_group_owner_transfer();
    test_group_leave_regular_member();
    test_group_leave_owner_closes_group();
    test_group_membership_over_socket();
    printf("=== Hoàn tất: 8/8 test cases của Group Membership thành công! ===\n");
    return 0;
}
