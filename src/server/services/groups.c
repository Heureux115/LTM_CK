#include "server/services/groups.h"

#include <stdio.h>
#include <string.h>

#include "server/repos/activity_repo.h"
#include "server/services/password.h"

const char *group_service_result_to_string(GroupServiceResult result)
{
    switch (result) {
    case GROUP_SERVICE_OK:
        return "GROUP_SERVICE_OK";
    case GROUP_SERVICE_IDEMPOTENT_HIT:
        return "GROUP_SERVICE_IDEMPOTENT_HIT";
    case GROUP_SERVICE_IDEMPOTENCY_CONFLICT:
        return "GROUP_SERVICE_IDEMPOTENCY_CONFLICT";
    case GROUP_SERVICE_INVALID_ARGUMENT:
        return "GROUP_SERVICE_INVALID_ARGUMENT";
    case GROUP_SERVICE_VALIDATION_ERROR:
        return "GROUP_SERVICE_VALIDATION_ERROR";
    case GROUP_SERVICE_NOT_FOUND:
        return "GROUP_SERVICE_NOT_FOUND";
    case GROUP_SERVICE_FORBIDDEN:
        return "GROUP_SERVICE_FORBIDDEN";
    case GROUP_SERVICE_CONFLICT:
        return "GROUP_SERVICE_CONFLICT";
    case GROUP_SERVICE_GROUP_CLOSED:
        return "GROUP_SERVICE_GROUP_CLOSED";
    case GROUP_SERVICE_LIMIT_EXCEEDED:
        return "GROUP_SERVICE_LIMIT_EXCEEDED";
    case GROUP_SERVICE_STORAGE_ERROR:
        return "GROUP_SERVICE_STORAGE_ERROR";
    case GROUP_SERVICE_INTERNAL_ERROR:
    default:
        return "GROUP_SERVICE_INTERNAL_ERROR";
    }
}

static GroupServiceResult map_repo_result(GroupRepoResult r)
{
    switch (r) {
    case GROUP_REPO_OK:
        return GROUP_SERVICE_OK;
    case GROUP_REPO_ERR_INVALID_ARGUMENT:
        return GROUP_SERVICE_INVALID_ARGUMENT;
    case GROUP_REPO_ERR_NOT_FOUND:
        return GROUP_SERVICE_NOT_FOUND;
    case GROUP_REPO_ERR_ALREADY_MEMBER:
    case GROUP_REPO_ERR_CONFLICT:
        return GROUP_SERVICE_CONFLICT;
    case GROUP_REPO_ERR_NOT_MEMBER:
    case GROUP_REPO_ERR_FORBIDDEN:
        return GROUP_SERVICE_FORBIDDEN;
    case GROUP_REPO_ERR_GROUP_CLOSED:
        return GROUP_SERVICE_GROUP_CLOSED;
    case GROUP_REPO_ERR_LIMIT_EXCEEDED:
        return GROUP_SERVICE_LIMIT_EXCEEDED;
    case GROUP_REPO_ERR_DB:
        return GROUP_SERVICE_STORAGE_ERROR;
    case GROUP_REPO_ERR_INTERNAL:
    default:
        return GROUP_SERVICE_INTERNAL_ERROR;
    }
}

GroupServiceResult group_service_create_group(Database *db,
                                              int64_t actor_user_id,
                                              const char *name,
                                              const char *visibility,
                                              const char *connection_id,
                                              int64_t now_ms,
                                              ChatGroupRecord *out_group)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || now_ms < 0 ||
        name == NULL || visibility == NULL || out_group == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    if (!group_repo_validate_name(name) || !group_repo_validate_visibility(visibility)) {
        return GROUP_SERVICE_VALIDATION_ERROR;
    }

    if (db_begin_immediate(db) != DB_OK) {
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    GroupRepoResult gres = group_repo_create_group(db, name, visibility, actor_user_id, now_ms, out_group);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* Ghi audit log nguyên tử trong cùng transaction */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)out_group->group_id);
    if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                          "group.create", ACTIVITY_OUTCOME_SUCCESS,
                          ACTIVITY_TARGET_GROUP, target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    return GROUP_SERVICE_OK;
}

GroupServiceResult group_service_list_groups(Database *db,
                                             int64_t actor_user_id,
                                             int64_t after_group_id,
                                             size_t limit,
                                             ChatGroupRecord *out_groups,
                                             size_t *out_count,
                                             bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || after_group_id < 0 ||
        limit == 0 || limit > 64 || out_groups == NULL ||
        out_count == NULL || out_has_more == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    GroupRepoResult gres = group_repo_list_user_groups(
        db, actor_user_id, after_group_id, limit, out_groups, out_count, out_has_more);
    return map_repo_result(gres);
}

GroupServiceResult group_service_list_closed_groups(Database *db,
                                                    int64_t actor_user_id,
                                                    int64_t after_group_id,
                                                    size_t limit,
                                                    ChatGroupRecord *out_groups,
                                                    size_t *out_count,
                                                    bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || after_group_id < 0 ||
        limit == 0 || limit > 64 || out_groups == NULL ||
        out_count == NULL || out_has_more == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    GroupRepoResult gres = group_repo_list_user_closed_groups(
        db, actor_user_id, after_group_id, limit, out_groups, out_count, out_has_more);
    return map_repo_result(gres);
}

GroupServiceResult group_service_list_members(Database *db,
                                              int64_t actor_user_id,
                                              int64_t group_id,
                                              int64_t after_user_id,
                                              size_t limit,
                                              GroupMemberRecord *out_members,
                                              size_t *out_count,
                                              bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || group_id <= 0 ||
        after_user_id < 0 || limit == 0 || limit > 64 ||
        out_members == NULL || out_count == NULL || out_has_more == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    /* Kiểm tra nhóm tồn tại */
    ChatGroupRecord grp = {0};
    GroupRepoResult gres = group_repo_find_by_id(db, group_id, &grp);
    if (gres != GROUP_REPO_OK) {
        return map_repo_result(gres);
    }

    /* Kiểm tra quyền biết nhóm (member/snapshot) trước khi tiết lộ trạng thái GROUP_CLOSED */
    bool in_snapshot = false;
    gres = group_repo_is_in_member_snapshot(db, group_id, actor_user_id, &in_snapshot);
    if (gres != GROUP_REPO_OK) {
        return map_repo_result(gres);
    }
    if (!in_snapshot) {
        return GROUP_SERVICE_FORBIDDEN;
    }
    if (grp.is_closed) {
        return GROUP_SERVICE_GROUP_CLOSED;
    }

    gres = group_repo_list_members(db, group_id, after_user_id, limit, out_members, out_count, out_has_more);
    return map_repo_result(gres);
}

GroupServiceResult group_service_send_invitation(Database *db,
                                                 int64_t actor_user_id,
                                                 int64_t group_id,
                                                 const char *recipient_username,
                                                 const char *connection_id,
                                                 int64_t now_ms,
                                                 GroupInvitationRecord *out_invitation,
                                                 UserRecord *out_recipient_user)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || group_id <= 0 || now_ms < 0 ||
        recipient_username == NULL || out_invitation == NULL || out_recipient_user == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    if (!user_repo_validate_username(recipient_username)) {
        return GROUP_SERVICE_VALIDATION_ERROR;
    }

    if (db_begin_immediate(db) != DB_OK) {
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 1. Kiểm tra nhóm tồn tại */
    ChatGroupRecord grp = {0};
    GroupRepoResult gres = group_repo_find_by_id(db, group_id, &grp);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 2. Kiểm tra quyền mời theo visibility trước khi xét trạng thái GROUP_CLOSED:
       - "private": chỉ owner mới được mời
       - "public": mọi user đã login biết group_id đều có thể mời */
    if (strcmp(grp.visibility, "private") == 0) {
        if (actor_user_id != grp.owner_id) {
            db_rollback(db);
            return GROUP_SERVICE_FORBIDDEN;
        }
    }
    if (grp.is_closed) {
        db_rollback(db);
        return GROUP_SERVICE_GROUP_CLOSED;
    }

    /* 3. Tìm người nhận theo username */
    UserRepoResult ures = user_repo_find_by_username(db, recipient_username, out_recipient_user);
    password_wipe(out_recipient_user->password_hash, sizeof(out_recipient_user->password_hash));
    if (ures == USER_REPO_NOT_FOUND) {
        db_rollback(db);
        return GROUP_SERVICE_NOT_FOUND;
    }
    if (ures != USER_REPO_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 4. Cấm tự mời chính mình */
    if (out_recipient_user->user_id == actor_user_id) {
        db_rollback(db);
        return GROUP_SERVICE_VALIDATION_ERROR;
    }

    /* 5. Tạo lời mời (đã kiểm tra chưa là member, chưa có pending, chưa đạt trần 50) */
    gres = group_repo_create_invitation(db, group_id, actor_user_id, out_recipient_user->user_id,
                                        now_ms, out_invitation);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 6. Ghi audit log nguyên tử */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)out_invitation->invitation_id);
    if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                          "group.invite.send", ACTIVITY_OUTCOME_SUCCESS,
                          ACTIVITY_TARGET_GROUP, target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    return GROUP_SERVICE_OK;
}

GroupServiceResult group_service_list_pending_invitations(Database *db,
                                                          int64_t actor_user_id,
                                                          int64_t after_invitation_id,
                                                          size_t limit,
                                                          GroupInvitationRecord *out_invitations,
                                                          size_t *out_count,
                                                          bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || after_invitation_id < 0 ||
        limit == 0 || limit > 64 || out_invitations == NULL ||
        out_count == NULL || out_has_more == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    GroupRepoResult gres = group_repo_list_pending_invitations_for_user(
        db, actor_user_id, after_invitation_id, limit, out_invitations, out_count, out_has_more);
    return map_repo_result(gres);
}

GroupServiceResult group_service_accept_invitation(Database *db,
                                                   int64_t actor_user_id,
                                                   int64_t invitation_id,
                                                   const char *connection_id,
                                                   int64_t now_ms,
                                                   ChatGroupRecord *out_group,
                                                   GroupInvitationRecord *out_invitation,
                                                   size_t *out_member_count)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || invitation_id <= 0 || now_ms < 0 ||
        out_group == NULL || out_invitation == NULL || out_member_count == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    if (db_begin_immediate(db) != DB_OK) {
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 1. Tra cứu lời mời */
    GroupRepoResult gres = group_repo_find_invitation_by_id(db, invitation_id, out_invitation);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 2. Kiểm tra actor phải là người được mời */
    if (out_invitation->invitee_id != actor_user_id) {
        db_rollback(db);
        return GROUP_SERVICE_FORBIDDEN;
    }

    /* 3. Kiểm tra trạng thái pending */
    if (strcmp(out_invitation->status, "pending") != 0) {
        db_rollback(db);
        return GROUP_SERVICE_CONFLICT;
    }

    /* 4. Atomic accept và gia nhập */
    gres = group_repo_accept_invitation(db, invitation_id, actor_user_id, now_ms, out_group);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    *out_member_count = out_group->member_count;

    /* 5. Ghi audit log nguyên tử */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)invitation_id);
    if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                          "group.invite.accept", ACTIVITY_OUTCOME_SUCCESS,
                          ACTIVITY_TARGET_GROUP, target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    return GROUP_SERVICE_OK;
}

GroupServiceResult group_service_reject_invitation(Database *db,
                                                   int64_t actor_user_id,
                                                   int64_t invitation_id,
                                                   const char *connection_id,
                                                   int64_t now_ms,
                                                   GroupInvitationRecord *out_invitation)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || invitation_id <= 0 ||
        now_ms < 0 || out_invitation == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    if (db_begin_immediate(db) != DB_OK) {
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 1. Tra cứu lời mời */
    GroupRepoResult gres = group_repo_find_invitation_by_id(db, invitation_id, out_invitation);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 2. Kiểm tra actor phải là người được mời */
    if (out_invitation->invitee_id != actor_user_id) {
        db_rollback(db);
        return GROUP_SERVICE_FORBIDDEN;
    }

    /* 3. Kiểm tra trạng thái pending */
    if (strcmp(out_invitation->status, "pending") != 0) {
        db_rollback(db);
        return GROUP_SERVICE_CONFLICT;
    }

    /* 4. Cập nhật rejected */
    int64_t group_id = 0;
    gres = group_repo_reject_invitation(db, invitation_id, actor_user_id, now_ms, &group_id);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 5. Ghi audit log nguyên tử */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)invitation_id);
    if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                          "group.invite.reject", ACTIVITY_OUTCOME_SUCCESS,
                          ACTIVITY_TARGET_GROUP, target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    return GROUP_SERVICE_OK;
}

GroupServiceResult group_service_remove_member(Database *db,
                                               int64_t actor_user_id,
                                               int64_t group_id,
                                               int64_t member_user_id,
                                               const char *connection_id,
                                               int64_t now_ms,
                                               UserRecord *out_removed_user,
                                               size_t *out_new_member_count)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || group_id <= 0 ||
        member_user_id <= 0 || now_ms < 0 ||
        out_removed_user == NULL || out_new_member_count == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    if (db_begin_immediate(db) != DB_OK) {
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 1. Tra cứu nhóm */
    ChatGroupRecord grp = {0};
    GroupRepoResult gres = group_repo_find_by_id(db, group_id, &grp);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 2. Kiểm tra actor phải là owner trước khi xét GROUP_CLOSED */
    if (actor_user_id != grp.owner_id) {
        db_rollback(db);
        return GROUP_SERVICE_FORBIDDEN;
    }
    if (grp.is_closed) {
        db_rollback(db);
        return GROUP_SERVICE_GROUP_CLOSED;
    }

    /* 3. Không thể tự xóa mình bằng remove_member (phải dùng leave hoặc transfer) */
    if (member_user_id == actor_user_id) {
        db_rollback(db);
        return GROUP_SERVICE_VALIDATION_ERROR;
    }

    /* 4. Kiểm tra target là thành viên của nhóm */
    bool is_member = false;
    gres = group_repo_is_member(db, group_id, member_user_id, &is_member);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }
    if (!is_member) {
        db_rollback(db);
        return GROUP_SERVICE_NOT_FOUND;
    }

    /* 5. Lấy thông tin user bị xóa */
    UserRepoResult ures = user_repo_find_by_id(db, member_user_id, out_removed_user);
    password_wipe(out_removed_user->password_hash, sizeof(out_removed_user->password_hash));
    if (ures != USER_REPO_OK) {
        db_rollback(db);
        return (ures == USER_REPO_NOT_FOUND) ? GROUP_SERVICE_NOT_FOUND : GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 6. Xóa thành viên */
    gres = group_repo_remove_member(db, group_id, member_user_id);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 7. Lấy số lượng member còn lại */
    gres = group_repo_get_member_count(db, group_id, out_new_member_count);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 8. Ghi audit log nguyên tử */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)group_id);
    if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                          "group.member.remove", ACTIVITY_OUTCOME_SUCCESS,
                          ACTIVITY_TARGET_GROUP, target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    return GROUP_SERVICE_OK;
}

GroupServiceResult group_service_transfer_ownership(Database *db,
                                                    int64_t actor_user_id,
                                                    int64_t group_id,
                                                    int64_t new_owner_user_id,
                                                    const char *connection_id,
                                                    int64_t now_ms,
                                                    ChatGroupRecord *out_group)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || group_id <= 0 ||
        new_owner_user_id <= 0 || now_ms < 0 || out_group == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    if (db_begin_immediate(db) != DB_OK) {
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 1. Tra cứu nhóm */
    ChatGroupRecord grp = {0};
    GroupRepoResult gres = group_repo_find_by_id(db, group_id, &grp);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 2. Kiểm tra actor là owner trước khi xét GROUP_CLOSED */
    if (actor_user_id != grp.owner_id) {
        db_rollback(db);
        return GROUP_SERVICE_FORBIDDEN;
    }
    if (grp.is_closed) {
        db_rollback(db);
        return GROUP_SERVICE_GROUP_CLOSED;
    }

    /* 3. Cấm tự chuyển cho chính mình */
    if (new_owner_user_id == actor_user_id) {
        db_rollback(db);
        return GROUP_SERVICE_VALIDATION_ERROR;
    }

    /* 4. Target phải là thành viên hiện có của nhóm */
    bool is_member = false;
    gres = group_repo_is_member(db, group_id, new_owner_user_id, &is_member);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }
    if (!is_member) {
        db_rollback(db);
        return GROUP_SERVICE_NOT_FOUND;
    }

    /* 5. Chuyển quyền */
    gres = group_repo_transfer_ownership(db, group_id, actor_user_id, new_owner_user_id);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    gres = group_repo_find_by_id(db, group_id, out_group);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 6. Ghi audit log nguyên tử */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)group_id);
    if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                          "group.owner.transfer", ACTIVITY_OUTCOME_SUCCESS,
                          ACTIVITY_TARGET_GROUP, target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    return GROUP_SERVICE_OK;
}

GroupServiceResult group_service_leave_ex(Database *db,
                                          int64_t actor_user_id,
                                          int64_t group_id,
                                          const char *connection_id,
                                          int64_t now_ms,
                                          bool *out_closed,
                                          ChatGroupRecord *out_group,
                                          GroupMemberRecord *out_snapshot_members,
                                          size_t *out_snapshot_count,
                                          size_t *out_new_member_count,
                                          GroupInvitationRecord *out_canceled_invites,
                                          size_t max_canceled_invites,
                                          size_t *out_canceled_count)
{
    if (out_canceled_count != NULL) {
        *out_canceled_count = 0;
    }
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || group_id <= 0 || now_ms < 0 ||
        out_closed == NULL || out_group == NULL || out_snapshot_members == NULL ||
        out_snapshot_count == NULL || out_new_member_count == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    if (db_begin_immediate(db) != DB_OK) {
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 1. Tra cứu nhóm */
    GroupRepoResult gres = group_repo_find_by_id(db, group_id, out_group);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 2. Kiểm tra quyền biết nhóm (member/snapshot) trước khi xét GROUP_CLOSED */
    bool in_snapshot = false;
    gres = group_repo_is_in_member_snapshot(db, group_id, actor_user_id, &in_snapshot);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }
    if (!in_snapshot) {
        db_rollback(db);
        return GROUP_SERVICE_FORBIDDEN;
    }
    if (out_group->is_closed) {
        db_rollback(db);
        return GROUP_SERVICE_GROUP_CLOSED;
    }

    /* 3. Lấy snapshot toàn bộ thành viên trước khi thay đổi (tối đa 50) */
    bool has_more = false;
    gres = group_repo_list_members(db, group_id, 0, CHAT_GROUP_MAX_MEMBERS,
                                   out_snapshot_members, out_snapshot_count, &has_more);
    if (gres != GROUP_REPO_OK) {
        db_rollback(db);
        return map_repo_result(gres);
    }

    /* 4. Xử lý theo vai trò */
    if (actor_user_id == out_group->owner_id) {
        /* Lưu danh sách lời mời pending để thông báo hủy sau khi commit */
        if (out_canceled_invites != NULL && max_canceled_invites > 0 && out_canceled_count != NULL) {
            gres = group_repo_list_pending_invitations_by_group(
                db, group_id, out_canceled_invites, max_canceled_invites, out_canceled_count);
            if (gres != GROUP_REPO_OK) {
                db_rollback(db);
                return map_repo_result(gres);
            }
        }

        /* Owner rời nhóm -> Đóng toàn bộ nhóm và hủy pending invitations */
        *out_closed = true;
        gres = group_repo_close_group(db, group_id, now_ms);
        if (gres != GROUP_REPO_OK) {
            db_rollback(db);
            return map_repo_result(gres);
        }
        *out_new_member_count = 0;
        out_group->closed_at = (now_ms >= out_group->created_at) ? now_ms : out_group->created_at;
        out_group->is_closed = true;

        /* Ghi audit log nguyên tử */
        char target_str[32];
        snprintf(target_str, sizeof(target_str), "%lld", (long long)group_id);
        if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                              "group.closed", ACTIVITY_OUTCOME_SUCCESS,
                              ACTIVITY_TARGET_GROUP, target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
            db_rollback(db);
            return GROUP_SERVICE_STORAGE_ERROR;
        }
    } else {
        /* Regular member rời nhóm */
        *out_closed = false;
        gres = group_repo_remove_member(db, group_id, actor_user_id);
        if (gres != GROUP_REPO_OK) {
            db_rollback(db);
            return map_repo_result(gres);
        }

        gres = group_repo_get_member_count(db, group_id, out_new_member_count);
        if (gres != GROUP_REPO_OK) {
            db_rollback(db);
            return map_repo_result(gres);
        }
        out_group->member_count = *out_new_member_count;

        /* Ghi audit log nguyên tử */
        char target_str[32];
        snprintf(target_str, sizeof(target_str), "%lld", (long long)group_id);
        if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                              "group.leave", ACTIVITY_OUTCOME_SUCCESS,
                              ACTIVITY_TARGET_GROUP, target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
            db_rollback(db);
            return GROUP_SERVICE_STORAGE_ERROR;
        }
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    return GROUP_SERVICE_OK;
}

GroupServiceResult group_service_leave(Database *db,
                                       int64_t actor_user_id,
                                       int64_t group_id,
                                       const char *connection_id,
                                       int64_t now_ms,
                                       bool *out_closed,
                                       ChatGroupRecord *out_group,
                                       GroupMemberRecord *out_snapshot_members,
                                       size_t *out_snapshot_count,
                                       size_t *out_new_member_count)
{
    return group_service_leave_ex(db, actor_user_id, group_id, connection_id, now_ms,
                                  out_closed, out_group, out_snapshot_members,
                                  out_snapshot_count, out_new_member_count,
                                  NULL, 0, NULL);
}

GroupServiceResult group_service_send_message(Database *db,
                                              int64_t actor_user_id,
                                              int64_t group_id,
                                              const char *client_msg_id,
                                              const char *body,
                                              const char *connection_id,
                                              int64_t now_ms,
                                              GroupMessageRecord *out_msg,
                                              int64_t *out_recipient_ids,
                                              size_t max_recipients,
                                              size_t *out_recipient_count)
{
    if (out_recipient_count != NULL) {
        *out_recipient_count = 0;
    }
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || group_id <= 0 ||
        now_ms < 0 || client_msg_id == NULL || body == NULL) {
        return GROUP_SERVICE_INVALID_ARGUMENT;
    }

    if (!message_repo_validate_client_msg_id(client_msg_id) ||
        !message_repo_validate_body(body, NULL)) {
        return GROUP_SERVICE_VALIDATION_ERROR;
    }

    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)group_id);

    /* 1. Mở transaction BEGIN IMMEDIATE */
    if (db_begin_immediate(db) != DB_OK) {
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 2. Gọi message_repo_insert_group */
    MessageRepoResult mres = message_repo_insert_group(db, group_id, actor_user_id,
                                                       client_msg_id, body, now_ms,
                                                       out_msg, out_recipient_ids,
                                                       max_recipients, out_recipient_count);

    if (mres == MESSAGE_REPO_IDEMPOTENT_HIT) {
        /* Idempotent hit: đã tồn tại cùng client_msg_id, group_id và body */
        if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                              "group.send.idempotent_retry", ACTIVITY_OUTCOME_SUCCESS,
                              ACTIVITY_TARGET_MESSAGE, target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
            db_rollback(db);
            return GROUP_SERVICE_STORAGE_ERROR;
        }
        if (db_commit(db) != DB_OK) {
            db_rollback(db);
            return GROUP_SERVICE_STORAGE_ERROR;
        }
        return GROUP_SERVICE_IDEMPOTENT_HIT;
    }

    if (mres == MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT) {
        db_rollback(db);
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &actor_user_id, connection_id,
                          "group.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_GROUP, target_str, "IDEMPOTENCY_CONFLICT", NULL);
        return GROUP_SERVICE_IDEMPOTENCY_CONFLICT;
    }

    if (mres == MESSAGE_REPO_ERR_NOT_FOUND) {
        db_rollback(db);
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &actor_user_id, connection_id,
                          "group.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_GROUP, target_str, "NOT_FOUND", NULL);
        return GROUP_SERVICE_NOT_FOUND;
    }

    if (mres == MESSAGE_REPO_ERR_GROUP_CLOSED) {
        db_rollback(db);
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &actor_user_id, connection_id,
                          "group.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_GROUP, target_str, "GROUP_CLOSED", NULL);
        return GROUP_SERVICE_GROUP_CLOSED;
    }

    if (mres == MESSAGE_REPO_ERR_FORBIDDEN) {
        db_rollback(db);
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &actor_user_id, connection_id,
                          "group.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_GROUP, target_str, "FORBIDDEN", NULL);
        return GROUP_SERVICE_FORBIDDEN;
    }

    if (mres != MESSAGE_REPO_OK) {
        db_rollback(db);
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_ERROR, &actor_user_id, connection_id,
                          "group.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_GROUP, target_str, "STORAGE_ERROR", NULL);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    /* 3. Ghi audit log thành công và commit transaction */
    char msg_target_str[32];
    snprintf(msg_target_str, sizeof(msg_target_str), "%lld", (long long)(out_msg ? out_msg->message_id : 0));
    if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
                          "group.send", ACTIVITY_OUTCOME_SUCCESS,
                          ACTIVITY_TARGET_MESSAGE, msg_target_str, NULL, NULL) != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return GROUP_SERVICE_STORAGE_ERROR;
    }

    return GROUP_SERVICE_OK;
}
