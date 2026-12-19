#include "server/services/friends.h"
#include "server/repos/activity_repo.h"
#include "server/services/password.h"
#include "server/core/session.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

const char *friend_service_result_to_string(FriendServiceResult result)
{
    switch (result) {
    case FRIEND_SERVICE_OK:
        return "Thao tác bạn bè thành công";
    case FRIEND_SERVICE_INVALID_ARGUMENT:
        return "Đối số dịch vụ bạn bè không hợp lệ";
    case FRIEND_SERVICE_VALIDATION_ERROR:
        return "Định dạng dữ liệu không hợp lệ";
    case FRIEND_SERVICE_NOT_FOUND:
        return "Không tìm thấy người dùng đích";
    case FRIEND_SERVICE_FORBIDDEN:
        return "Không có quyền thực hiện thao tác";
    case FRIEND_SERVICE_CONFLICT:
        return "Xung đột trạng thái quan hệ hoặc lời mời";
    case FRIEND_SERVICE_SELF_RELATION:
        return "Không thể tự kết bạn với chính mình";
    case FRIEND_SERVICE_ALREADY_FRIENDS:
        return "Hai người dùng đã là bạn bè";
    case FRIEND_SERVICE_PENDING_EXISTS:
        return "Đã tồn tại lời mời kết bạn đang chờ xử lý";
    case FRIEND_SERVICE_STORAGE_ERROR:
        return "Lỗi cơ sở dữ liệu khi xử lý dịch vụ bạn bè";
    case FRIEND_SERVICE_INTERNAL_ERROR:
        return "Lỗi máy chủ nội bộ trong dịch vụ bạn bè";
    default:
        return "Lỗi dịch vụ bạn bè không xác định";
    }
}

FriendServiceResult friend_service_send_request(Database *db,
                                                int64_t actor_user_id,
                                                const char *actor_username,
                                                const char *recipient_username,
                                                const char *connection_id,
                                                int64_t now_ms,
                                                FriendRequestRecord *out_request,
                                                UserRecord *out_recipient)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 ||
        recipient_username == NULL || now_ms < 0) {
        return FRIEND_SERVICE_INVALID_ARGUMENT;
    }

    /* 1. Kiểm tra định dạng username người nhận */
    if (!user_repo_validate_username(recipient_username)) {
        return FRIEND_SERVICE_VALIDATION_ERROR;
    }

    char recipient_canonical[CHAT_USERNAME_MAX_LEN + 1];
    if (!user_repo_canonicalize_username(recipient_username,
                                         recipient_canonical,
                                         sizeof(recipient_canonical))) {
        return FRIEND_SERVICE_VALIDATION_ERROR;
    }

    /* 2. Kiểm tra cấm tự gửi lời mời cho chính mình qua username */
    if (actor_username != NULL && strcasecmp(actor_username, recipient_canonical) == 0) {
        return FRIEND_SERVICE_SELF_RELATION;
    }

    /* 3. Tìm kiếm người nhận trong CSDL */
    UserRecord recipient_user;
    UserRepoResult ures = user_repo_find_by_username(db, recipient_canonical, &recipient_user);
    if (ures == USER_REPO_NOT_FOUND) {
        return FRIEND_SERVICE_NOT_FOUND;
    }
    if (ures != USER_REPO_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }
    password_wipe(recipient_user.password_hash, sizeof(recipient_user.password_hash));

    /* 4. Kiểm tra cấm tự gửi lời mời theo user_id */
    if (recipient_user.user_id == actor_user_id) {
        return FRIEND_SERVICE_SELF_RELATION;
    }

    /* 5. Kiểm tra hai người đã là bạn bè hay chưa */
    bool are_friends = false;
    FriendRepoResult fres = friend_repo_are_friends(db, actor_user_id, recipient_user.user_id, &are_friends);
    if (fres != FRIEND_REPO_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }
    if (are_friends) {
        return FRIEND_SERVICE_ALREADY_FRIENDS;
    }

    /* 6. Kiểm tra xem đã có lời mời pending theo chiều bất kỳ hay chưa */
    FriendRequestRecord existing_req;
    fres = friend_repo_find_pending_pair(db, actor_user_id, recipient_user.user_id, &existing_req);
    if (fres == FRIEND_REPO_OK) {
        return FRIEND_SERVICE_PENDING_EXISTS;
    }
    if (fres != FRIEND_REPO_ERR_NOT_FOUND) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 7. Mở transaction BEGIN IMMEDIATE để chèn lời mời và ghi audit log an toàn */
    if (db_begin_immediate(db) != DB_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    int64_t new_request_id = 0;
    fres = friend_repo_create_request(db, actor_user_id, recipient_user.user_id, now_ms, &new_request_id);
    if (fres == FRIEND_REPO_ERR_PENDING_EXISTS) {
        db_rollback(db);
        return FRIEND_SERVICE_PENDING_EXISTS;
    }
    if (fres != FRIEND_REPO_OK) {
        db_rollback(db);
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 8. Ghi nhận audit log */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)recipient_user.user_id);

    ActivityRepoResult ares = activity_repo_log(
        db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
        "friend.request.send", ACTIVITY_OUTCOME_SUCCESS,
        ACTIVITY_TARGET_USER, target_str, NULL, NULL);

    if (ares != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* Đọc bản ghi lời mời vừa tạo ngay trong cùng transaction trước khi commit */
    FriendRequestRecord created_req = {0};
    if (out_request != NULL) {
        fres = friend_repo_find_request_by_id(db, new_request_id, &created_req);
        if (fres != FRIEND_REPO_OK) {
            db_rollback(db);
            return FRIEND_SERVICE_STORAGE_ERROR;
        }
    }

    /* 9. Commit transaction */
    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 10. Trả về thông tin lời mời đã tạo và thông tin người nhận */
    if (out_request != NULL) {
        *out_request = created_req;
    }
    if (out_recipient != NULL) {
        *out_recipient = recipient_user;
    }

    return FRIEND_SERVICE_OK;
}

FriendServiceResult friend_service_list_requests(Database *db,
                                                 int64_t actor_user_id,
                                                 FriendRequestDirection direction,
                                                 int64_t after_id,
                                                 size_t limit,
                                                 FriendRequestRecord *out_requests,
                                                 size_t *out_count,
                                                 bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 ||
        limit == 0 || limit > 32 || after_id < 0 ||
        out_requests == NULL || out_count == NULL || out_has_more == NULL) {
        return FRIEND_SERVICE_INVALID_ARGUMENT;
    }

    FriendRepoResult fres = friend_repo_list_requests(
        db, actor_user_id, direction, after_id, limit, out_requests, out_count, out_has_more);

    if (fres == FRIEND_REPO_OK) {
        return FRIEND_SERVICE_OK;
    }
    if (fres == FRIEND_REPO_ERR_INVALID_ARGUMENT) {
        return FRIEND_SERVICE_INVALID_ARGUMENT;
    }
    return FRIEND_SERVICE_STORAGE_ERROR;
}

FriendServiceResult friend_service_accept_request(Database *db,
                                                  int64_t actor_user_id,
                                                  int64_t friend_request_id,
                                                  const char *connection_id,
                                                  int64_t now_ms,
                                                  UserRecord *out_sender,
                                                  UserRecord *out_recipient)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 ||
        friend_request_id <= 0 || now_ms < 0) {
        return FRIEND_SERVICE_INVALID_ARGUMENT;
    }

    /* 1. Tra cứu bản ghi friend request */
    FriendRequestRecord req = {0};
    FriendRepoResult fres = friend_repo_find_request_by_id(db, friend_request_id, &req);
    if (fres == FRIEND_REPO_ERR_NOT_FOUND) {
        return FRIEND_SERVICE_NOT_FOUND;
    }
    if (fres != FRIEND_REPO_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 2. Kiểm tra quyền: Chỉ recipient của lời mời mới được quyền accept */
    if (req.recipient_id != actor_user_id) {
        return FRIEND_SERVICE_FORBIDDEN;
    }

    /* 3. Kiểm tra trạng thái: Phải đang pending */
    if (req.status != FRIEND_REQUEST_STATUS_PENDING) {
        return FRIEND_SERVICE_CONFLICT;
    }

    /* 4. Kiểm tra hai người đã là bạn bè chưa */
    bool are_friends = false;
    fres = friend_repo_are_friends(db, req.sender_id, req.recipient_id, &are_friends);
    if (fres != FRIEND_REPO_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }
    if (are_friends) {
        return FRIEND_SERVICE_CONFLICT;
    }

    /* 5. Tra cứu UserRecord của sender và recipient */
    UserRecord sender_user = {0};
    UserRecord recipient_user = {0};
    if (user_repo_find_by_id(db, req.sender_id, &sender_user) != USER_REPO_OK ||
        user_repo_find_by_id(db, req.recipient_id, &recipient_user) != USER_REPO_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }
    password_wipe(sender_user.password_hash, sizeof(sender_user.password_hash));
    password_wipe(recipient_user.password_hash, sizeof(recipient_user.password_hash));

    /* 6. Mở transaction atomic BEGIN IMMEDIATE */
    if (db_begin_immediate(db) != DB_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 6.1 Chuyển trạng thái lời mời sang accepted */
    fres = friend_repo_resolve_request(db, friend_request_id, FRIEND_REQUEST_STATUS_ACCEPTED, now_ms);
    if (fres != FRIEND_REPO_OK) {
        db_rollback(db);
        return (fres == FRIEND_REPO_ERR_NOT_FOUND) ? FRIEND_SERVICE_CONFLICT : FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 6.2 Thêm quan hệ bạn bè vào bảng friendships */
    fres = friend_repo_create_friendship(db, req.sender_id, req.recipient_id, now_ms);
    if (fres != FRIEND_REPO_OK) {
        db_rollback(db);
        return (fres == FRIEND_REPO_ERR_ALREADY_EXISTS) ? FRIEND_SERVICE_CONFLICT : FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 6.3 Ghi nhận audit log */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)req.sender_id);

    ActivityRepoResult ares = activity_repo_log(
        db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
        "friend.request.accept", ACTIVITY_OUTCOME_SUCCESS,
        ACTIVITY_TARGET_FRIEND_REQUEST, target_str, NULL, NULL);

    if (ares != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 6.4 Commit transaction */
    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    if (out_sender != NULL) {
        *out_sender = sender_user;
    }
    if (out_recipient != NULL) {
        *out_recipient = recipient_user;
    }

    return FRIEND_SERVICE_OK;
}

FriendServiceResult friend_service_reject_request(Database *db,
                                                  int64_t actor_user_id,
                                                  int64_t friend_request_id,
                                                  const char *connection_id,
                                                  int64_t now_ms,
                                                  int64_t *out_sender_id)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || friend_request_id <= 0 || now_ms < 0) {
        return FRIEND_SERVICE_VALIDATION_ERROR;
    }

    /* 1. Tra cứu lời mời kết bạn theo friend_request_id */
    FriendRequestRecord req = {0};
    FriendRepoResult fres = friend_repo_find_request_by_id(db, friend_request_id, &req);
    if (fres == FRIEND_REPO_ERR_NOT_FOUND) {
        return FRIEND_SERVICE_NOT_FOUND;
    }
    if (fres != FRIEND_REPO_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 2. Kiểm tra quyền: Chỉ recipient của lời mời mới được quyền reject */
    if (req.recipient_id != actor_user_id) {
        return FRIEND_SERVICE_FORBIDDEN;
    }

    /* 3. Kiểm tra trạng thái: Phải đang pending */
    if (req.status != FRIEND_REQUEST_STATUS_PENDING) {
        return FRIEND_SERVICE_CONFLICT;
    }

    /* 4. Mở transaction atomic BEGIN IMMEDIATE */
    if (db_begin_immediate(db) != DB_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 4.1 Chuyển trạng thái lời mời sang rejected */
    fres = friend_repo_resolve_request(db, friend_request_id, FRIEND_REQUEST_STATUS_REJECTED, now_ms);
    if (fres != FRIEND_REPO_OK) {
        db_rollback(db);
        return (fres == FRIEND_REPO_ERR_NOT_FOUND) ? FRIEND_SERVICE_CONFLICT : FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 4.2 Ghi nhận audit log */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)req.sender_id);

    ActivityRepoResult ares = activity_repo_log(
        db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
        "friend.request.reject", ACTIVITY_OUTCOME_SUCCESS,
        ACTIVITY_TARGET_FRIEND_REQUEST, target_str, NULL, NULL);

    if (ares != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 4.3 Commit transaction */
    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    if (out_sender_id != NULL) {
        *out_sender_id = req.sender_id;
    }

    return FRIEND_SERVICE_OK;
}

FriendServiceResult friend_service_remove_friend(Database *db,
                                                 int64_t actor_user_id,
                                                 int64_t friend_user_id,
                                                 const char *connection_id,
                                                 int64_t now_ms,
                                                 UserRecord *out_actor_user,
                                                 UserRecord *out_friend_user)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || friend_user_id <= 0 || now_ms < 0) {
        return FRIEND_SERVICE_VALIDATION_ERROR;
    }

    if (actor_user_id == friend_user_id) {
        return FRIEND_SERVICE_SELF_RELATION;
    }

    /* 1. Kiểm tra hai người dùng có tồn tại trong CSDL hay không */
    UserRecord actor_user = {0};
    UserRecord friend_user = {0};
    UserRepoResult ures1 = user_repo_find_by_id(db, actor_user_id, &actor_user);
    UserRepoResult ures2 = user_repo_find_by_id(db, friend_user_id, &friend_user);
    password_wipe(actor_user.password_hash, sizeof(actor_user.password_hash));
    password_wipe(friend_user.password_hash, sizeof(friend_user.password_hash));
    if (ures1 == USER_REPO_NOT_FOUND || ures2 == USER_REPO_NOT_FOUND) {
        return FRIEND_SERVICE_NOT_FOUND;
    }
    if (ures1 != USER_REPO_OK || ures2 != USER_REPO_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 2. Kiểm tra quan hệ bạn bè có tồn tại hay không */
    bool are_friends = false;
    FriendRepoResult fres = friend_repo_are_friends(db, actor_user_id, friend_user_id, &are_friends);
    if (fres != FRIEND_REPO_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }
    if (!are_friends) {
        return FRIEND_SERVICE_NOT_FOUND;
    }

    /* 3. Mở transaction atomic BEGIN IMMEDIATE */
    if (db_begin_immediate(db) != DB_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 3.1 Xóa bản ghi trong bảng friendships */
    fres = friend_repo_remove_friendship(db, actor_user_id, friend_user_id);
    if (fres != FRIEND_REPO_OK) {
        db_rollback(db);
        return (fres == FRIEND_REPO_ERR_NOT_FOUND) ? FRIEND_SERVICE_NOT_FOUND : FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 3.2 Ghi nhận audit log */
    char target_str[32];
    snprintf(target_str, sizeof(target_str), "%lld", (long long)friend_user_id);

    ActivityRepoResult ares = activity_repo_log(
        db, now_ms, ACTIVITY_LEVEL_INFO, &actor_user_id, connection_id,
        "friend.remove", ACTIVITY_OUTCOME_SUCCESS,
        ACTIVITY_TARGET_USER, target_str, NULL, NULL);

    if (ares != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    /* 3.3 Commit transaction */
    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    if (out_actor_user != NULL) {
        *out_actor_user = actor_user;
    }
    if (out_friend_user != NULL) {
        *out_friend_user = friend_user;
    }

    return FRIEND_SERVICE_OK;
}

FriendServiceResult friend_service_list_friends(Database *db,
                                                const SessionManager *session_mgr,
                                                int64_t actor_user_id,
                                                int64_t after_id,
                                                size_t limit,
                                                FriendItem *out_friends,
                                                size_t *out_count,
                                                bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || actor_user_id <= 0 || after_id < 0 || limit == 0 ||
        out_friends == NULL || out_count == NULL || out_has_more == NULL) {
        return FRIEND_SERVICE_INVALID_ARGUMENT;
    }

    if (limit > 32) {
        limit = 32;
    }

    FriendRecord records[32];
    size_t count = 0;
    bool has_more = false;

    FriendRepoResult fres = friend_repo_list_friends(
        db, actor_user_id, after_id, limit, records, &count, &has_more);

    if (fres != FRIEND_REPO_OK) {
        return FRIEND_SERVICE_STORAGE_ERROR;
    }

    for (size_t i = 0; i < count; i++) {
        out_friends[i].user_id = records[i].friend_user_id;
        snprintf(out_friends[i].username, sizeof(out_friends[i].username), "%s", records[i].username);
        out_friends[i].online = (session_mgr != NULL) &&
            session_manager_is_user_online(session_mgr, records[i].friend_user_id);
    }

    *out_count = count;
    *out_has_more = has_more;
    return FRIEND_SERVICE_OK;
}
