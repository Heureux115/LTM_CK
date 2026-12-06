#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "server/db/db.h"
#include "server/repos/group_repo.h"
#include "server/repos/user_repo.h"

#define TEST_DB_PATH "/tmp/test_chat_group_repo.db"

static void cleanup_test_db(void)
{
    unlink(TEST_DB_PATH);
}

static void test_group_repo_validate_inputs(void)
{
    printf("1. test_group_repo_validate_inputs... ");

    assert(!group_repo_validate_name(NULL));
    assert(!group_repo_validate_name(""));

    char long_name[130];
    memset(long_name, 'A', 129);
    long_name[129] = '\0';
    assert(!group_repo_validate_name(long_name));

    char valid_max_name[129];
    memset(valid_max_name, 'A', 128);
    valid_max_name[128] = '\0';
    assert(group_repo_validate_name(valid_max_name));
    assert(group_repo_validate_name("General Discussion"));

    assert(!group_repo_validate_visibility(NULL));
    assert(!group_repo_validate_visibility("secret"));
    assert(!group_repo_validate_visibility("PUBLIC"));
    assert(group_repo_validate_visibility("public"));
    assert(group_repo_validate_visibility("private"));

    printf("PASS\n");
}

static void test_group_repo_create_and_find(void)
{
    printf("2. test_group_repo_create_and_find... ");
    cleanup_test_db();

    Database db;
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0;
    assert(user_repo_create(&db, "alice", "hash123", 1000, &alice_id) == USER_REPO_OK);

    ChatGroupRecord grp;
    assert(group_repo_create_group(&db, "Alice Study Group", "public", alice_id, 1050, &grp) == GROUP_REPO_OK);
    assert(grp.group_id > 0);
    assert(strcmp(grp.name, "Alice Study Group") == 0);
    assert(strcmp(grp.visibility, "public") == 0);
    assert(grp.owner_id == alice_id);
    assert(strcmp(grp.owner_username, "alice") == 0);
    assert(grp.created_at == 1050);
    assert(grp.closed_at == 0);

    /* Owner phải tự động là member đầu tiên */
    bool is_mem = false;
    assert(group_repo_is_member(&db, grp.group_id, alice_id, &is_mem) == GROUP_REPO_OK);
    assert(is_mem == true);

    size_t count = 0;
    assert(group_repo_get_member_count(&db, grp.group_id, &count) == GROUP_REPO_OK);
    assert(count == 1);

    /* Tra cứu lại theo ID */
    ChatGroupRecord found;
    assert(group_repo_find_by_id(&db, grp.group_id, &found) == GROUP_REPO_OK);
    assert(found.group_id == grp.group_id);
    assert(strcmp(found.name, "Alice Study Group") == 0);
    assert(found.owner_id == alice_id);
    assert(strcmp(found.owner_username, "alice") == 0);
    assert(found.closed_at == 0);

    /* Tra cứu ID không tồn tại */
    assert(group_repo_find_by_id(&db, 9999, &found) == GROUP_REPO_ERR_NOT_FOUND);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_group_repo_create_nonexistent_owner(void)
{
    printf("3. test_group_repo_create_nonexistent_owner... ");
    cleanup_test_db();

    Database db;
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    ChatGroupRecord grp;
    /* Owner ID 999 không tồn tại */
    assert(group_repo_create_group(&db, "Ghost Group", "private", 999, 1000, &grp) == GROUP_REPO_ERR_NOT_FOUND);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_group_repo_add_and_remove_member(void)
{
    printf("4. test_group_repo_add_and_remove_member... ");
    cleanup_test_db();

    Database db;
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0, charlie_id = 0;
    assert(user_repo_create(&db, "alice", "hash1", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash2", 1001, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "charlie", "hash3", 1002, &charlie_id) == USER_REPO_OK);

    ChatGroupRecord grp;
    assert(group_repo_create_group(&db, "Project Team", "private", alice_id, 1010, &grp) == GROUP_REPO_OK);

    /* Thêm Bob vào nhóm */
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1020) == GROUP_REPO_OK);

    bool is_mem = false;
    assert(group_repo_is_member(&db, grp.group_id, bob_id, &is_mem) == GROUP_REPO_OK && is_mem);

    size_t count = 0;
    assert(group_repo_get_member_count(&db, grp.group_id, &count) == GROUP_REPO_OK);
    assert(count == 2);

    /* Thêm trùng Bob -> ALREADY_MEMBER */
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1025) == GROUP_REPO_ERR_ALREADY_MEMBER);

    /* Thêm user không tồn tại -> NOT_FOUND */
    assert(group_repo_add_member(&db, grp.group_id, 8888, 1026) == GROUP_REPO_ERR_NOT_FOUND);

    /* Xóa Bob thành công */
    assert(group_repo_remove_member(&db, grp.group_id, bob_id) == GROUP_REPO_OK);
    assert(group_repo_is_member(&db, grp.group_id, bob_id, &is_mem) == GROUP_REPO_OK && !is_mem);

    /* Xóa lại Bob (đã rời) -> NOT_MEMBER */
    assert(group_repo_remove_member(&db, grp.group_id, bob_id) == GROUP_REPO_ERR_NOT_MEMBER);

    /* Cấm xóa owner qua remove_member -> FORBIDDEN */
    assert(group_repo_remove_member(&db, grp.group_id, alice_id) == GROUP_REPO_ERR_FORBIDDEN);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_group_repo_member_cap_50(void)
{
    printf("5. test_group_repo_member_cap_50... ");
    cleanup_test_db();

    Database db;
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t owner_id = 0;
    assert(user_repo_create(&db, "owner", "hash", 1000, &owner_id) == USER_REPO_OK);

    ChatGroupRecord grp;
    assert(group_repo_create_group(&db, "Big Group", "public", owner_id, 1000, &grp) == GROUP_REPO_OK);

    /* Tạo và thêm 49 members (tổng thành 50 bao gồm owner) */
    for (int i = 1; i <= 49; ++i) {
        char uname[32];
        snprintf(uname, sizeof(uname), "user_%02d", i);
        int64_t uid = 0;
        assert(user_repo_create(&db, uname, "hash", 1000 + i, &uid) == USER_REPO_OK);
        assert(group_repo_add_member(&db, grp.group_id, uid, 1000 + i) == GROUP_REPO_OK);
    }

    size_t count = 0;
    assert(group_repo_get_member_count(&db, grp.group_id, &count) == GROUP_REPO_OK);
    assert(count == 50);

    /* Tạo thành viên thứ 51 và thử thêm vào nhóm -> LIMIT_EXCEEDED */
    int64_t extra_user = 0;
    assert(user_repo_create(&db, "user_51", "hash", 2000, &extra_user) == USER_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, extra_user, 2001) == GROUP_REPO_ERR_LIMIT_EXCEEDED);

    /* Xóa 1 thành viên -> count còn 49 -> thêm lại được */
    assert(group_repo_remove_member(&db, grp.group_id, 2) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, extra_user, 2002) == GROUP_REPO_OK);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_group_repo_transfer_ownership(void)
{
    printf("6. test_group_repo_transfer_ownership... ");
    cleanup_test_db();

    Database db;
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0, charlie_id = 0;
    assert(user_repo_create(&db, "alice", "hash1", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash2", 1001, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "charlie", "hash3", 1002, &charlie_id) == USER_REPO_OK);

    ChatGroupRecord grp;
    assert(group_repo_create_group(&db, "DevOps Team", "private", alice_id, 1010, &grp) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1020) == GROUP_REPO_OK);

    /* Charlie chưa vào nhóm -> chuyển quyền sang Charlie thất bại NOT_MEMBER */
    assert(group_repo_transfer_ownership(&db, grp.group_id, alice_id, charlie_id) == GROUP_REPO_ERR_NOT_MEMBER);

    /* Bob không phải owner -> Bob chuyển quyền thất bại FORBIDDEN */
    assert(group_repo_transfer_ownership(&db, grp.group_id, bob_id, alice_id) == GROUP_REPO_ERR_FORBIDDEN);

    /* Alice chuyển quyền thành công sang Bob */
    assert(group_repo_transfer_ownership(&db, grp.group_id, alice_id, bob_id) == GROUP_REPO_OK);

    ChatGroupRecord updated;
    assert(group_repo_find_by_id(&db, grp.group_id, &updated) == GROUP_REPO_OK);
    assert(updated.owner_id == bob_id);
    assert(strcmp(updated.owner_username, "bob") == 0);

    /* Sau khi chuyển quyền, Alice trở thành thành viên thường -> có thể remove Alice */
    assert(group_repo_remove_member(&db, grp.group_id, alice_id) == GROUP_REPO_OK);

    /* Bob đang là owner -> không thể remove Bob */
    assert(group_repo_remove_member(&db, grp.group_id, bob_id) == GROUP_REPO_ERR_FORBIDDEN);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_group_repo_close_group_and_snapshot(void)
{
    printf("7. test_group_repo_close_group_and_snapshot... ");
    cleanup_test_db();

    Database db;
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0, carol_id = 0;
    assert(user_repo_create(&db, "alice", "hash1", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "hash2", 1001, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "carol", "hash3", 1002, &carol_id) == USER_REPO_OK);

    ChatGroupRecord grp;
    assert(group_repo_create_group(&db, "Secret Project", "private", alice_id, 1010, &grp) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, bob_id, 1020) == GROUP_REPO_OK);

    /* Thêm lời mời pending cho Carol */
    sqlite3_stmt *stmt = NULL;
    assert(sqlite3_prepare_v2(db.handle,
                             "INSERT INTO group_invitations (group_id, inviter_id, invitee_id, status, created_at) "
                             "VALUES (?, ?, ?, 'pending', 1030);", -1, &stmt, NULL) == SQLITE_OK);
    sqlite3_bind_int64(stmt, 1, grp.group_id);
    sqlite3_bind_int64(stmt, 2, alice_id);
    sqlite3_bind_int64(stmt, 3, carol_id);
    assert(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);

    /* Đóng nhóm (Alice rời nhóm khi đang là owner) */
    assert(group_repo_close_group(&db, grp.group_id, 2000) == GROUP_REPO_OK);

    /* Kiểm tra trạng thái nhóm đã đóng */
    ChatGroupRecord closed;
    assert(group_repo_find_by_id(&db, grp.group_id, &closed) == GROUP_REPO_OK);
    assert(closed.closed_at == 2000);

    /* is_member trả về false vì nhóm đã đóng */
    bool is_mem = true;
    assert(group_repo_is_member(&db, grp.group_id, alice_id, &is_mem) == GROUP_REPO_OK && !is_mem);
    assert(group_repo_is_member(&db, grp.group_id, bob_id, &is_mem) == GROUP_REPO_OK && !is_mem);

    /* Snapshot thành viên vẫn còn nguyên */
    size_t count = 0;
    assert(group_repo_get_member_count(&db, grp.group_id, &count) == GROUP_REPO_OK);
    assert(count == 2);

    /* Lời mời pending tự động chuyển sang 'canceled' */
    assert(sqlite3_prepare_v2(db.handle,
                             "SELECT status, resolved_at FROM group_invitations WHERE group_id = ?;",
                             -1, &stmt, NULL) == SQLITE_OK);
    sqlite3_bind_int64(stmt, 1, grp.group_id);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    assert(strcmp((const char *)sqlite3_column_text(stmt, 0), "canceled") == 0);
    assert(sqlite3_column_int64(stmt, 1) == 2000);
    sqlite3_finalize(stmt);

    /* Thao tác thêm/xóa/đóng lại bị từ chối GROUP_CLOSED */
    assert(group_repo_add_member(&db, grp.group_id, carol_id, 2005) == GROUP_REPO_ERR_GROUP_CLOSED);
    assert(group_repo_remove_member(&db, grp.group_id, bob_id) == GROUP_REPO_ERR_GROUP_CLOSED);
    assert(group_repo_close_group(&db, grp.group_id, 2010) == GROUP_REPO_ERR_GROUP_CLOSED);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_group_repo_list_members_and_pagination(void)
{
    printf("8. test_group_repo_list_members_and_pagination... ");
    cleanup_test_db();

    Database db;
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t u1 = 0, u2 = 0, u3 = 0, u4 = 0;
    assert(user_repo_create(&db, "user1", "h", 1000, &u1) == USER_REPO_OK);
    assert(user_repo_create(&db, "user2", "h", 1000, &u2) == USER_REPO_OK);
    assert(user_repo_create(&db, "user3", "h", 1000, &u3) == USER_REPO_OK);
    assert(user_repo_create(&db, "user4", "h", 1000, &u4) == USER_REPO_OK);

    ChatGroupRecord grp;
    assert(group_repo_create_group(&db, "Paging Test Group", "public", u1, 1000, &grp) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, u2, 1001) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, u3, 1002) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, grp.group_id, u4, 1003) == GROUP_REPO_OK);

    /* Trang 1: limit 2 */
    GroupMemberRecord members[10];
    size_t count = 0;
    bool has_more = false;
    assert(group_repo_list_members(&db, grp.group_id, 0, 2, members, &count, &has_more) == GROUP_REPO_OK);
    assert(count == 2);
    assert(has_more == true);
    assert(members[0].user_id == u1 && members[0].is_owner == true);
    assert(members[1].user_id == u2 && members[1].is_owner == false);

    /* Trang 2: sau u2 */
    assert(group_repo_list_members(&db, grp.group_id, u2, 2, members, &count, &has_more) == GROUP_REPO_OK);
    assert(count == 2);
    assert(has_more == false);
    assert(members[0].user_id == u3 && members[0].is_owner == false);
    assert(members[1].user_id == u4 && members[1].is_owner == false);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_group_repo_list_user_groups_open_and_closed(void)
{
    printf("9. test_group_repo_list_user_groups_open_and_closed... ");
    cleanup_test_db();

    Database db;
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0;
    assert(user_repo_create(&db, "alice", "h", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "h", 1000, &bob_id) == USER_REPO_OK);

    ChatGroupRecord g1, g2, g3;
    assert(group_repo_create_group(&db, "Group 1 Open", "public", alice_id, 1000, &g1) == GROUP_REPO_OK);
    assert(group_repo_create_group(&db, "Group 2 Open", "public", bob_id, 1001, &g2) == GROUP_REPO_OK);
    assert(group_repo_create_group(&db, "Group 3 To Close", "private", alice_id, 1002, &g3) == GROUP_REPO_OK);

    assert(group_repo_add_member(&db, g1.group_id, bob_id, 1005) == GROUP_REPO_OK);
    assert(group_repo_add_member(&db, g3.group_id, bob_id, 1006) == GROUP_REPO_OK);

    /* Đóng Group 3 */
    assert(group_repo_close_group(&db, g3.group_id, 1500) == GROUP_REPO_OK);

    /* Danh sách nhóm mở của Bob: g1 và g2 */
    ChatGroupRecord list[10];
    size_t count = 0;
    bool has_more = false;
    assert(group_repo_list_user_groups(&db, bob_id, 0, 10, list, &count, &has_more) == GROUP_REPO_OK);
    assert(count == 2);
    assert(list[0].group_id == g1.group_id);
    assert(list[1].group_id == g2.group_id);

    /* Danh sách nhóm đã đóng của Bob: g3 */
    assert(group_repo_list_user_closed_groups(&db, bob_id, 0, 10, list, &count, &has_more) == GROUP_REPO_OK);
    assert(count == 1);
    assert(list[0].group_id == g3.group_id);
    assert(list[0].closed_at == 1500);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

static void test_group_repo_invitation_lifecycle(void)
{
    printf("10. test_group_repo_invitation_lifecycle... ");
    cleanup_test_db();

    Database db;
    assert(db_open(TEST_DB_PATH, &db) == DB_OK);

    int64_t alice_id = 0, bob_id = 0, charlie_id = 0;
    assert(user_repo_create(&db, "alice", "h", 1000, &alice_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "bob", "h", 1001, &bob_id) == USER_REPO_OK);
    assert(user_repo_create(&db, "charlie", "h", 1002, &charlie_id) == USER_REPO_OK);

    ChatGroupRecord grp;
    assert(group_repo_create_group(&db, "Invite Test Group", "private", alice_id, 1000, &grp) == GROUP_REPO_OK);

    /* 1. Alice mời Bob vào nhóm */
    GroupInvitationRecord inv1;
    assert(group_repo_create_invitation(&db, grp.group_id, alice_id, bob_id, 1010, &inv1) == GROUP_REPO_OK);
    assert(inv1.invitation_id > 0);
    assert(inv1.group_id == grp.group_id);
    assert(strcmp(inv1.group_name, "Invite Test Group") == 0);
    assert(inv1.inviter_id == alice_id);
    assert(strcmp(inv1.inviter_username, "alice") == 0);
    assert(inv1.invitee_id == bob_id);
    assert(strcmp(inv1.invitee_username, "bob") == 0);
    assert(strcmp(inv1.status, "pending") == 0);

    /* Kiểm tra has_pending_invitation */
    bool has_pend = false;
    assert(group_repo_has_pending_invitation(&db, grp.group_id, bob_id, &has_pend) == GROUP_REPO_OK && has_pend);

    /* 2. Mời trùng Bob khi đang pending -> CONFLICT */
    GroupInvitationRecord inv_dup;
    assert(group_repo_create_invitation(&db, grp.group_id, alice_id, bob_id, 1015, &inv_dup) == GROUP_REPO_ERR_CONFLICT);

    /* 3. Tra cứu invitation theo ID */
    GroupInvitationRecord found_inv;
    assert(group_repo_find_invitation_by_id(&db, inv1.invitation_id, &found_inv) == GROUP_REPO_OK);
    assert(found_inv.invitation_id == inv1.invitation_id);
    assert(strcmp(found_inv.status, "pending") == 0);

    /* 4. Bob xem danh sách lời mời pending */
    GroupInvitationRecord bob_invs[10];
    size_t count = 0;
    bool has_more = false;
    assert(group_repo_list_pending_invitations_for_user(&db, bob_id, 0, 10, bob_invs, &count, &has_more) == GROUP_REPO_OK);
    assert(count == 1);
    assert(bob_invs[0].invitation_id == inv1.invitation_id);

    /* 5. Charlie thử accept lời mời của Bob -> FORBIDDEN */
    ChatGroupRecord accepted_grp;
    assert(group_repo_accept_invitation(&db, inv1.invitation_id, charlie_id, 1020, &accepted_grp) == GROUP_REPO_ERR_FORBIDDEN);

    /* 6. Bob accept lời mời thành công */
    assert(group_repo_accept_invitation(&db, inv1.invitation_id, bob_id, 1025, &accepted_grp) == GROUP_REPO_OK);
    assert(accepted_grp.group_id == grp.group_id);

    /* Bob trở thành member chính thức */
    bool is_mem = false;
    assert(group_repo_is_member(&db, grp.group_id, bob_id, &is_mem) == GROUP_REPO_OK && is_mem);

    /* Bob không còn lời mời pending */
    assert(group_repo_list_pending_invitations_for_user(&db, bob_id, 0, 10, bob_invs, &count, &has_more) == GROUP_REPO_OK);
    assert(count == 0);

    /* Lời mời đã accepted, accept lại -> CONFLICT */
    assert(group_repo_accept_invitation(&db, inv1.invitation_id, bob_id, 1030, &accepted_grp) == GROUP_REPO_ERR_CONFLICT);

    /* 7. Alice mời Charlie -> Charlie reject */
    GroupInvitationRecord inv2;
    assert(group_repo_create_invitation(&db, grp.group_id, alice_id, charlie_id, 1035, &inv2) == GROUP_REPO_OK);

    int64_t rejected_gid = 0;
    assert(group_repo_reject_invitation(&db, inv2.invitation_id, charlie_id, 1040, &rejected_gid) == GROUP_REPO_OK);
    assert(rejected_gid == grp.group_id);

    /* Charlie không trở thành member */
    assert(group_repo_is_member(&db, grp.group_id, charlie_id, &is_mem) == GROUP_REPO_OK && !is_mem);

    /* Reject lại -> CONFLICT */
    assert(group_repo_reject_invitation(&db, inv2.invitation_id, charlie_id, 1045, &rejected_gid) == GROUP_REPO_ERR_CONFLICT);

    db_close(&db);
    cleanup_test_db();
    printf("PASS\n");
}

int main(void)
{
    puts("=== Chạy kiểm thử Module Group Repository (M7.1) ===");
    test_group_repo_validate_inputs();
    test_group_repo_create_and_find();
    test_group_repo_create_nonexistent_owner();
    test_group_repo_add_and_remove_member();
    test_group_repo_member_cap_50();
    test_group_repo_transfer_ownership();
    test_group_repo_close_group_and_snapshot();
    test_group_repo_list_members_and_pagination();
    test_group_repo_list_user_groups_open_and_closed();
    test_group_repo_invitation_lifecycle();
    puts("=== Hoàn tất: 10/10 test cases của Module Group Repository (M7.1) thành công! ===");
    return 0;
}
