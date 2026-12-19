#define _POSIX_C_SOURCE 200809L

#include "server/repos/friend_repo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *friend_request_status_to_string(FriendRequestStatus status)
{
    switch (status) {
    case FRIEND_REQUEST_STATUS_PENDING:
        return "pending";
    case FRIEND_REQUEST_STATUS_ACCEPTED:
        return "accepted";
    case FRIEND_REQUEST_STATUS_REJECTED:
        return "rejected";
    }
    return "pending";
}

bool friend_request_status_from_string(const char *str, FriendRequestStatus *out_status)
{
    if (str == NULL || out_status == NULL) {
        return false;
    }
    if (strcmp(str, "pending") == 0) {
        *out_status = FRIEND_REQUEST_STATUS_PENDING;
        return true;
    }
    if (strcmp(str, "accepted") == 0) {
        *out_status = FRIEND_REQUEST_STATUS_ACCEPTED;
        return true;
    }
    if (strcmp(str, "rejected") == 0) {
        *out_status = FRIEND_REQUEST_STATUS_REJECTED;
        return true;
    }
    return false;
}

const char *friend_repo_result_to_string(FriendRepoResult result)
{
    switch (result) {
    case FRIEND_REPO_OK:
        return "Thao tác thành công";
    case FRIEND_REPO_ERR_INVALID_ARGUMENT:
        return "Đối số không hợp lệ";
    case FRIEND_REPO_ERR_NOT_FOUND:
        return "Không tìm thấy dữ liệu";
    case FRIEND_REPO_ERR_SELF_RELATION:
        return "Không thể kết bạn hoặc thao tác với chính mình";
    case FRIEND_REPO_ERR_ALREADY_EXISTS:
        return "Hai người dùng đã là bạn bè";
    case FRIEND_REPO_ERR_PENDING_EXISTS:
        return "Đã tồn tại lời mời kết bạn đang chờ phản hồi";
    case FRIEND_REPO_ERR_DB:
        return "Lỗi truy vấn cơ sở dữ liệu";
    }
    return "Lỗi không xác định";
}

bool friend_repo_canonical_pair(int64_t u1, int64_t u2, int64_t *out_low, int64_t *out_high)
{
    if (u1 <= 0 || u2 <= 0 || u1 == u2 || out_low == NULL || out_high == NULL) {
        return false;
    }
    if (u1 < u2) {
        *out_low = u1;
        *out_high = u2;
    } else {
        *out_low = u2;
        *out_high = u1;
    }
    return true;
}

FriendRepoResult friend_repo_are_friends(Database *db, int64_t u1, int64_t u2, bool *out_are_friends)
{
    if (db == NULL || db->handle == NULL || out_are_friends == NULL) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_are_friends = false;

    int64_t low = 0;
    int64_t high = 0;
    if (!friend_repo_canonical_pair(u1, u2, &low, &high)) {
        return (u1 == u2) ? FRIEND_REPO_ERR_SELF_RELATION : FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql = "SELECT 1 FROM friendships WHERE user_low_id = ? AND user_high_id = ? LIMIT 1;";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return FRIEND_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, low);
    sqlite3_bind_int64(stmt, 2, high);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *out_are_friends = true;
        sqlite3_finalize(stmt);
        return FRIEND_REPO_OK;
    }
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return FRIEND_REPO_OK;
    }
    db_note_sqlite_rc(db, rc);
    sqlite3_finalize(stmt);
    return FRIEND_REPO_ERR_DB;
}

FriendRepoResult friend_repo_create_request(Database *db,
                                           int64_t sender_id,
                                           int64_t recipient_id,
                                           int64_t created_at,
                                           int64_t *out_request_id)
{
    if (db == NULL || db->handle == NULL || sender_id <= 0 || recipient_id <= 0 || created_at < 0) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }
    if (sender_id == recipient_id) {
        return FRIEND_REPO_ERR_SELF_RELATION;
    }

    int64_t low = 0;
    int64_t high = 0;
    if (!friend_repo_canonical_pair(sender_id, recipient_id, &low, &high)) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    /* Kiểm tra xem đã là bạn bè chưa */
    bool already_friends = false;
    FriendRepoResult check_res = friend_repo_are_friends(db, sender_id, recipient_id, &already_friends);
    if (check_res != FRIEND_REPO_OK) {
        return check_res;
    }
    if (already_friends) {
        return FRIEND_REPO_ERR_ALREADY_EXISTS;
    }

    const char *sql =
        "INSERT INTO friend_requests (sender_id, recipient_id, user_low_id, user_high_id, status, created_at) "
        "VALUES (?, ?, ?, ?, 'pending', ?);";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return FRIEND_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, sender_id);
    sqlite3_bind_int64(stmt, 2, recipient_id);
    sqlite3_bind_int64(stmt, 3, low);
    sqlite3_bind_int64(stmt, 4, high);
    sqlite3_bind_int64(stmt, 5, created_at);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        int ext_rc = sqlite3_extended_errcode(db->handle);
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(stmt);
        if (rc == SQLITE_CONSTRAINT && (ext_rc == SQLITE_CONSTRAINT_UNIQUE ||
                                        ext_rc == SQLITE_CONSTRAINT_PRIMARYKEY)) {
            /* Vi phạm partial unique index (user_low_id, user_high_id) WHERE status = 'pending' */
            return FRIEND_REPO_ERR_PENDING_EXISTS;
        }
        return FRIEND_REPO_ERR_DB;
    }
    sqlite3_finalize(stmt);

    if (out_request_id != NULL) {
        *out_request_id = sqlite3_last_insert_rowid(db->handle);
    }
    return FRIEND_REPO_OK;
}

FriendRepoResult friend_repo_find_request_by_id(Database *db,
                                               int64_t request_id,
                                               FriendRequestRecord *out_req)
{
    if (db == NULL || db->handle == NULL || request_id <= 0 || out_req == NULL) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql =
        "SELECT fr.friend_request_id, fr.sender_id, u_s.username, fr.recipient_id, u_r.username, "
        "       fr.user_low_id, fr.user_high_id, fr.status, fr.created_at, fr.resolved_at "
        "FROM friend_requests fr "
        "JOIN users u_s ON u_s.user_id = fr.sender_id "
        "JOIN users u_r ON u_r.user_id = fr.recipient_id "
        "WHERE fr.friend_request_id = ? LIMIT 1;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return FRIEND_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, request_id);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return (rc == SQLITE_DONE) ? FRIEND_REPO_ERR_NOT_FOUND : FRIEND_REPO_ERR_DB;
    }

    memset(out_req, 0, sizeof(*out_req));
    out_req->friend_request_id = sqlite3_column_int64(stmt, 0);
    out_req->sender_id = sqlite3_column_int64(stmt, 1);
    const char *s_uname = (const char *)sqlite3_column_text(stmt, 2);
    if (s_uname != NULL) {
        snprintf(out_req->sender_username, sizeof(out_req->sender_username), "%s", s_uname);
    }
    out_req->recipient_id = sqlite3_column_int64(stmt, 3);
    const char *r_uname = (const char *)sqlite3_column_text(stmt, 4);
    if (r_uname != NULL) {
        snprintf(out_req->recipient_username, sizeof(out_req->recipient_username), "%s", r_uname);
    }
    out_req->user_low_id = sqlite3_column_int64(stmt, 5);
    out_req->user_high_id = sqlite3_column_int64(stmt, 6);

    const char *st_str = (const char *)sqlite3_column_text(stmt, 7);
    friend_request_status_from_string(st_str, &out_req->status);
    out_req->created_at = sqlite3_column_int64(stmt, 8);

    if (sqlite3_column_type(stmt, 9) != SQLITE_NULL) {
        out_req->resolved_at = sqlite3_column_int64(stmt, 9);
        out_req->has_resolved_at = true;
    } else {
        out_req->resolved_at = 0;
        out_req->has_resolved_at = false;
    }

    sqlite3_finalize(stmt);
    return FRIEND_REPO_OK;
}

FriendRepoResult friend_repo_find_pending_pair(Database *db,
                                              int64_t u1,
                                              int64_t u2,
                                              FriendRequestRecord *out_req)
{
    if (db == NULL || db->handle == NULL || out_req == NULL) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    int64_t low = 0;
    int64_t high = 0;
    if (!friend_repo_canonical_pair(u1, u2, &low, &high)) {
        return (u1 == u2) ? FRIEND_REPO_ERR_SELF_RELATION : FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql =
        "SELECT fr.friend_request_id, fr.sender_id, u_s.username, fr.recipient_id, u_r.username, "
        "       fr.user_low_id, fr.user_high_id, fr.status, fr.created_at, fr.resolved_at "
        "FROM friend_requests fr "
        "JOIN users u_s ON u_s.user_id = fr.sender_id "
        "JOIN users u_r ON u_r.user_id = fr.recipient_id "
        "WHERE fr.user_low_id = ? AND fr.user_high_id = ? AND fr.status = 'pending' LIMIT 1;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return FRIEND_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, low);
    sqlite3_bind_int64(stmt, 2, high);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return (rc == SQLITE_DONE) ? FRIEND_REPO_ERR_NOT_FOUND : FRIEND_REPO_ERR_DB;
    }

    memset(out_req, 0, sizeof(*out_req));
    out_req->friend_request_id = sqlite3_column_int64(stmt, 0);
    out_req->sender_id = sqlite3_column_int64(stmt, 1);
    const char *s_uname = (const char *)sqlite3_column_text(stmt, 2);
    if (s_uname != NULL) {
        snprintf(out_req->sender_username, sizeof(out_req->sender_username), "%s", s_uname);
    }
    out_req->recipient_id = sqlite3_column_int64(stmt, 3);
    const char *r_uname = (const char *)sqlite3_column_text(stmt, 4);
    if (r_uname != NULL) {
        snprintf(out_req->recipient_username, sizeof(out_req->recipient_username), "%s", r_uname);
    }
    out_req->user_low_id = sqlite3_column_int64(stmt, 5);
    out_req->user_high_id = sqlite3_column_int64(stmt, 6);

    const char *st_str = (const char *)sqlite3_column_text(stmt, 7);
    friend_request_status_from_string(st_str, &out_req->status);
    out_req->created_at = sqlite3_column_int64(stmt, 8);

    if (sqlite3_column_type(stmt, 9) != SQLITE_NULL) {
        out_req->resolved_at = sqlite3_column_int64(stmt, 9);
        out_req->has_resolved_at = true;
    } else {
        out_req->resolved_at = 0;
        out_req->has_resolved_at = false;
    }

    sqlite3_finalize(stmt);
    return FRIEND_REPO_OK;
}

FriendRepoResult friend_repo_resolve_request(Database *db,
                                            int64_t request_id,
                                            FriendRequestStatus new_status,
                                            int64_t resolved_at)
{
    if (db == NULL || db->handle == NULL || request_id <= 0 || resolved_at < 0 ||
        new_status == FRIEND_REQUEST_STATUS_PENDING) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    /* Đảm bảo resolved_at >= created_at ngay cả khi đồng hồ hệ thống lùi nhẹ do NTP */
    const char *sql =
        "UPDATE friend_requests "
        "SET status = ?, resolved_at = CASE WHEN ? >= created_at THEN ? ELSE created_at END "
        "WHERE friend_request_id = ? AND status = 'pending';";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return FRIEND_REPO_ERR_DB;
    }

    sqlite3_bind_text(stmt, 1, friend_request_status_to_string(new_status), -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 2, resolved_at);
    sqlite3_bind_int64(stmt, 3, resolved_at);
    sqlite3_bind_int64(stmt, 4, request_id);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(stmt);
        return FRIEND_REPO_ERR_DB;
    }

    int changes = sqlite3_changes(db->handle);
    sqlite3_finalize(stmt);

    if (changes == 0) {
        return FRIEND_REPO_ERR_NOT_FOUND;
    }
    return FRIEND_REPO_OK;
}

FriendRepoResult friend_repo_create_friendship(Database *db,
                                              int64_t u1,
                                              int64_t u2,
                                              int64_t created_at)
{
    if (db == NULL || db->handle == NULL || created_at < 0) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    int64_t low = 0;
    int64_t high = 0;
    if (!friend_repo_canonical_pair(u1, u2, &low, &high)) {
        return (u1 == u2) ? FRIEND_REPO_ERR_SELF_RELATION : FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql =
        "INSERT INTO friendships (user_low_id, user_high_id, created_at) VALUES (?, ?, ?);";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return FRIEND_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, low);
    sqlite3_bind_int64(stmt, 2, high);
    sqlite3_bind_int64(stmt, 3, created_at);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        int ext_rc = sqlite3_extended_errcode(db->handle);
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(stmt);
        if (rc == SQLITE_CONSTRAINT && (ext_rc == SQLITE_CONSTRAINT_UNIQUE ||
                                        ext_rc == SQLITE_CONSTRAINT_PRIMARYKEY)) {
            return FRIEND_REPO_ERR_ALREADY_EXISTS;
        }
        return FRIEND_REPO_ERR_DB;
    }
    sqlite3_finalize(stmt);

    return FRIEND_REPO_OK;
}

FriendRepoResult friend_repo_remove_friendship(Database *db,
                                              int64_t u1,
                                              int64_t u2)
{
    if (db == NULL || db->handle == NULL) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    int64_t low = 0;
    int64_t high = 0;
    if (!friend_repo_canonical_pair(u1, u2, &low, &high)) {
        return (u1 == u2) ? FRIEND_REPO_ERR_SELF_RELATION : FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql = "DELETE FROM friendships WHERE user_low_id = ? AND user_high_id = ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return FRIEND_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, low);
    sqlite3_bind_int64(stmt, 2, high);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return FRIEND_REPO_ERR_DB;
    }

    int changes = sqlite3_changes(db->handle);
    sqlite3_finalize(stmt);

    if (changes == 0) {
        return FRIEND_REPO_ERR_NOT_FOUND;
    }
    return FRIEND_REPO_OK;
}

FriendRepoResult friend_repo_list_friends(Database *db,
                                         int64_t user_id,
                                         int64_t after_friend_id,
                                         size_t limit,
                                         FriendRecord *out_friends,
                                         size_t *out_count,
                                         bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || user_id <= 0 || after_friend_id < 0 ||
        limit == 0 || limit > 1024 ||
        out_friends == NULL || out_count == NULL || out_has_more == NULL) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    *out_count = 0;
    *out_has_more = false;

    /* Truy vấn danh sách bạn bè union 2 nhánh low và high, ghép với bảng users */
    const char *sql =
        "SELECT f.friend_id, u.username, f.created_at FROM ("
        "    SELECT user_high_id AS friend_id, created_at FROM friendships WHERE user_low_id = ? "
        "    UNION ALL "
        "    SELECT user_low_id AS friend_id, created_at FROM friendships WHERE user_high_id = ? "
        ") f "
        "JOIN users u ON u.user_id = f.friend_id "
        "WHERE f.friend_id > ? "
        "ORDER BY f.friend_id ASC "
        "LIMIT ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return FRIEND_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, user_id);
    sqlite3_bind_int64(stmt, 2, user_id);
    sqlite3_bind_int64(stmt, 3, after_friend_id);
    sqlite3_bind_int64(stmt, 4, (sqlite3_int64)(limit + 1));

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count < limit) {
            FriendRecord *rec = &out_friends[count];
            rec->friend_user_id = sqlite3_column_int64(stmt, 0);
            const char *uname = (const char *)sqlite3_column_text(stmt, 1);
            if (uname != NULL) {
                snprintf(rec->username, sizeof(rec->username), "%s", uname);
            } else {
                rec->username[0] = '\0';
            }
            rec->created_at = sqlite3_column_int64(stmt, 2);
            count++;
        } else {
            *out_has_more = true;
            break;
        }
    }

    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        return FRIEND_REPO_ERR_DB;
    }

    *out_count = count;
    return FRIEND_REPO_OK;
}

FriendRepoResult friend_repo_list_requests(Database *db,
                                          int64_t user_id,
                                          FriendRequestDirection dir,
                                          int64_t after_request_id,
                                          size_t limit,
                                          FriendRequestRecord *out_reqs,
                                          size_t *out_count,
                                          bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || user_id <= 0 || after_request_id < 0 ||
        limit == 0 || limit > 1024 ||
        out_reqs == NULL || out_count == NULL || out_has_more == NULL) {
        return FRIEND_REPO_ERR_INVALID_ARGUMENT;
    }

    *out_count = 0;
    *out_has_more = false;

    const char *sql_incoming =
        "SELECT fr.friend_request_id, fr.sender_id, u_s.username, fr.recipient_id, u_r.username, "
        "       fr.user_low_id, fr.user_high_id, fr.status, fr.created_at, fr.resolved_at "
        "FROM friend_requests fr "
        "JOIN users u_s ON u_s.user_id = fr.sender_id "
        "JOIN users u_r ON u_r.user_id = fr.recipient_id "
        "WHERE fr.recipient_id = ? AND fr.status = 'pending' AND fr.friend_request_id > ? "
        "ORDER BY fr.friend_request_id ASC LIMIT ?;";

    const char *sql_outgoing =
        "SELECT fr.friend_request_id, fr.sender_id, u_s.username, fr.recipient_id, u_r.username, "
        "       fr.user_low_id, fr.user_high_id, fr.status, fr.created_at, fr.resolved_at "
        "FROM friend_requests fr "
        "JOIN users u_s ON u_s.user_id = fr.sender_id "
        "JOIN users u_r ON u_r.user_id = fr.recipient_id "
        "WHERE fr.sender_id = ? AND fr.status = 'pending' AND fr.friend_request_id > ? "
        "ORDER BY fr.friend_request_id ASC LIMIT ?;";

    const char *sql = (dir == FRIEND_REQUEST_DIR_INCOMING) ? sql_incoming : sql_outgoing;

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return FRIEND_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, user_id);
    sqlite3_bind_int64(stmt, 2, after_request_id);
    sqlite3_bind_int64(stmt, 3, (sqlite3_int64)(limit + 1));

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count < limit) {
            FriendRequestRecord *rec = &out_reqs[count];
            rec->friend_request_id = sqlite3_column_int64(stmt, 0);
            rec->sender_id = sqlite3_column_int64(stmt, 1);
            const char *s_uname = (const char *)sqlite3_column_text(stmt, 2);
            if (s_uname != NULL) {
                snprintf(rec->sender_username, sizeof(rec->sender_username), "%s", s_uname);
            } else {
                rec->sender_username[0] = '\0';
            }
            rec->recipient_id = sqlite3_column_int64(stmt, 3);
            const char *r_uname = (const char *)sqlite3_column_text(stmt, 4);
            if (r_uname != NULL) {
                snprintf(rec->recipient_username, sizeof(rec->recipient_username), "%s", r_uname);
            } else {
                rec->recipient_username[0] = '\0';
            }
            rec->user_low_id = sqlite3_column_int64(stmt, 5);
            rec->user_high_id = sqlite3_column_int64(stmt, 6);

            const char *st_str = (const char *)sqlite3_column_text(stmt, 7);
            friend_request_status_from_string(st_str, &rec->status);
            rec->created_at = sqlite3_column_int64(stmt, 8);

            if (sqlite3_column_type(stmt, 9) != SQLITE_NULL) {
                rec->resolved_at = sqlite3_column_int64(stmt, 9);
                rec->has_resolved_at = true;
            } else {
                rec->resolved_at = 0;
                rec->has_resolved_at = false;
            }
            count++;
        } else {
            *out_has_more = true;
            break;
        }
    }

    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        return FRIEND_REPO_ERR_DB;
    }

    *out_count = count;
    return FRIEND_REPO_OK;
}
