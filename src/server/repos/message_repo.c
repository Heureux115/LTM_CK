#define _POSIX_C_SOURCE 200809L

#include "server/repos/message_repo.h"
#include "server/repos/friend_repo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool message_repo_validate_client_msg_id(const char *client_msg_id)
{
    if (client_msg_id == NULL) {
        return false;
    }
    if (strlen(client_msg_id) != CHAT_CLIENT_MSG_ID_HEX_LEN) {
        return false;
    }
    for (size_t i = 0; i < CHAT_CLIENT_MSG_ID_HEX_LEN; ++i) {
        char c = client_msg_id[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

static bool is_valid_utf8_bytes(const unsigned char *bytes, size_t length)
{
    for (size_t index = 0; index < length;) {
        unsigned char first = bytes[index];
        if (first <= 0x7f) {
            ++index;
            continue;
        }
        size_t following = 0;
        if (first >= 0xc2 && first <= 0xdf) {
            following = 1;
        } else if (first >= 0xe0 && first <= 0xef) {
            following = 2;
        } else if (first >= 0xf0 && first <= 0xf4) {
            following = 3;
        } else {
            return false;
        }
        if (following > length - index - 1) {
            return false;
        }
        unsigned char second = bytes[index + 1];
        if ((second < 0x80 || second > 0xbf) ||
            (first == 0xe0 && second < 0xa0) ||
            (first == 0xed && second > 0x9f) ||
            (first == 0xf0 && second < 0x90) ||
            (first == 0xf4 && second > 0x8f)) {
            return false;
        }
        for (size_t offset = 2; offset <= following; ++offset) {
            unsigned char b = bytes[index + offset];
            if (b < 0x80 || b > 0xbf) {
                return false;
            }
        }
        index += following + 1;
    }
    return true;
}

bool message_repo_validate_body(const char *body, size_t *out_len)
{
    if (body == NULL) {
        return false;
    }
    size_t len = strlen(body);
    if (len < CHAT_MESSAGE_BODY_MIN_BYTES || len > CHAT_MESSAGE_BODY_MAX_BYTES) {
        return false;
    }
    const unsigned char *u = (const unsigned char *)body;
    for (size_t i = 0; i < len; ++i) {
        unsigned char ch = u[i];
        if ((ch < 0x20 && ch != '\n' && ch != '\t') || ch == 0x7f) {
            return false;
        }
    }
    if (!is_valid_utf8_bytes(u, len)) {
        return false;
    }
    if (out_len != NULL) {
        *out_len = len;
    }
    return true;
}

static void populate_direct_message_record(sqlite3_stmt *stmt, DirectMessageRecord *out_msg)
{
    if (out_msg == NULL || stmt == NULL) {
        return;
    }
    memset(out_msg, 0, sizeof(*out_msg));
    out_msg->message_id = sqlite3_column_int64(stmt, 0);
    out_msg->sender_id = sqlite3_column_int64(stmt, 1);

    const unsigned char *s_uname = sqlite3_column_text(stmt, 2);
    if (s_uname != NULL) {
        snprintf(out_msg->sender_username, sizeof(out_msg->sender_username), "%s", (const char *)s_uname);
    }

    out_msg->recipient_id = sqlite3_column_int64(stmt, 3);
    const unsigned char *r_uname = sqlite3_column_text(stmt, 4);
    if (r_uname != NULL) {
        snprintf(out_msg->recipient_username, sizeof(out_msg->recipient_username), "%s", (const char *)r_uname);
    }

    const unsigned char *c_msg_id = sqlite3_column_text(stmt, 5);
    if (c_msg_id != NULL) {
        snprintf(out_msg->client_msg_id, sizeof(out_msg->client_msg_id), "%s", (const char *)c_msg_id);
    }

    const unsigned char *body = sqlite3_column_text(stmt, 6);
    if (body != NULL) {
        snprintf(out_msg->body, sizeof(out_msg->body), "%s", (const char *)body);
    }

    out_msg->created_at = sqlite3_column_int64(stmt, 7);

    if (sqlite3_column_type(stmt, 8) == SQLITE_NULL) {
        out_msg->delivered_at = 0;
        out_msg->is_delivered = false;
    } else {
        out_msg->delivered_at = sqlite3_column_int64(stmt, 8);
        out_msg->is_delivered = true;
    }
}

MessageRepoResult message_repo_find_by_id(Database *db,
                                         int64_t message_id,
                                         DirectMessageRecord *out_msg)
{
    if (db == NULL || db->handle == NULL || message_id <= 0) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql =
        "SELECT dm.message_id, dm.sender_id, u_s.username, dm.recipient_id, u_r.username, "
        "       dm.client_msg_id, dm.body, dm.created_at, dm.delivered_at "
        "FROM direct_messages dm "
        "LEFT JOIN users u_s ON dm.sender_id = u_s.user_id "
        "LEFT JOIN users u_r ON dm.recipient_id = u_r.user_id "
        "WHERE dm.message_id = ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, message_id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        populate_direct_message_record(stmt, out_msg);
        sqlite3_finalize(stmt);
        return MESSAGE_REPO_OK;
    }

    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        return MESSAGE_REPO_ERR_NOT_FOUND;
    }
    return MESSAGE_REPO_ERR_DB;
}

MessageRepoResult message_repo_find_by_client_msg_id(Database *db,
                                                     int64_t sender_id,
                                                     const char *client_msg_id,
                                                     DirectMessageRecord *out_msg)
{
    if (db == NULL || db->handle == NULL || sender_id <= 0 || !message_repo_validate_client_msg_id(client_msg_id)) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql =
        "SELECT dm.message_id, dm.sender_id, u_s.username, dm.recipient_id, u_r.username, "
        "       dm.client_msg_id, dm.body, dm.created_at, dm.delivered_at "
        "FROM direct_messages dm "
        "LEFT JOIN users u_s ON dm.sender_id = u_s.user_id "
        "LEFT JOIN users u_r ON dm.recipient_id = u_r.user_id "
        "WHERE dm.sender_id = ? AND dm.client_msg_id = ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, sender_id);
    sqlite3_bind_text(stmt, 2, client_msg_id, -1, SQLITE_STATIC);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        populate_direct_message_record(stmt, out_msg);
        sqlite3_finalize(stmt);
        return MESSAGE_REPO_OK;
    }

    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        return MESSAGE_REPO_ERR_NOT_FOUND;
    }
    return MESSAGE_REPO_ERR_DB;
}

MessageRepoResult message_repo_insert_direct(Database *db,
                                            int64_t sender_id,
                                            int64_t recipient_id,
                                            const char *client_msg_id,
                                            const char *body,
                                            int64_t created_at,
                                            DirectMessageRecord *out_msg)
{
    if (db == NULL || db->handle == NULL || sender_id <= 0 || recipient_id <= 0 || created_at < 0) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }
    if (sender_id == recipient_id) {
        return MESSAGE_REPO_ERR_SELF_SEND;
    }
    if (!message_repo_validate_client_msg_id(client_msg_id)) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }
    size_t body_len = 0;
    if (!message_repo_validate_body(body, &body_len)) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }

    /* 1. Kiểm tra Idempotency trước theo (sender_id, client_msg_id) */
    DirectMessageRecord existing = {0};
    MessageRepoResult find_res = message_repo_find_by_client_msg_id(db, sender_id, client_msg_id, &existing);
    if (find_res == MESSAGE_REPO_OK) {
        /* Đã tồn tại bản ghi: so sánh người nhận và nội dung */
        if (existing.recipient_id == recipient_id && strcmp(existing.body, body) == 0) {
            if (out_msg != NULL) {
                *out_msg = existing;
            }
            return MESSAGE_REPO_IDEMPOTENT_HIT;
        } else {
            return MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT;
        }
    } else if (find_res != MESSAGE_REPO_ERR_NOT_FOUND) {
        return find_res;
    }

    /* 2. Kiểm tra sender và recipient có đang là bạn bè hay không */
    bool are_friends = false;
    FriendRepoResult fr = friend_repo_are_friends(db, sender_id, recipient_id, &are_friends);
    if (fr != FRIEND_REPO_OK) {
        return MESSAGE_REPO_ERR_DB;
    }
    if (!are_friends) {
        return MESSAGE_REPO_ERR_FORBIDDEN;
    }

    /* 3. Chèn bản ghi tin nhắn mới */
    const char *insert_sql =
        "INSERT INTO direct_messages (sender_id, recipient_id, client_msg_id, body, created_at, delivered_at) "
        "VALUES (?, ?, ?, ?, ?, NULL);";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, insert_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, sender_id);
    sqlite3_bind_int64(stmt, 2, recipient_id);
    sqlite3_bind_text(stmt, 3, client_msg_id, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, body, (int)body_len, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 5, created_at);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        if (rc == SQLITE_CONSTRAINT) {
            /* Cạnh tranh chèn cùng client_msg_id: kiểm tra lại xem có idempotent hit hay conflict */
            find_res = message_repo_find_by_client_msg_id(db, sender_id, client_msg_id, &existing);
            if (find_res == MESSAGE_REPO_OK) {
                if (existing.recipient_id == recipient_id && strcmp(existing.body, body) == 0) {
                    if (out_msg != NULL) {
                        *out_msg = existing;
                    }
                    return MESSAGE_REPO_IDEMPOTENT_HIT;
                }
                return MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT;
            }
        }
        return MESSAGE_REPO_ERR_DB;
    }

    int64_t new_id = sqlite3_last_insert_rowid(db->handle);
    sqlite3_finalize(stmt);

    /* 4. Truy vấn lại bản ghi hoàn chỉnh */
    if (out_msg != NULL) {
        return message_repo_find_by_id(db, new_id, out_msg);
    }
    return MESSAGE_REPO_OK;
}

MessageRepoResult message_repo_mark_delivered(Database *db,
                                             int64_t message_id,
                                             int64_t recipient_id,
                                             int64_t delivered_at)
{
    if (db == NULL || db->handle == NULL || message_id <= 0 || recipient_id <= 0 || delivered_at < 0) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }

    /* Kiểm tra message_id hiện tại */
    const char *query_sql =
        "SELECT recipient_id, delivered_at, created_at FROM direct_messages WHERE message_id = ?;";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, query_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, message_id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return MESSAGE_REPO_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return MESSAGE_REPO_ERR_DB;
    }

    int64_t actual_recipient = sqlite3_column_int64(stmt, 0);
    int is_delivered = (sqlite3_column_type(stmt, 1) != SQLITE_NULL);
    int64_t created_at = sqlite3_column_int64(stmt, 2);
    sqlite3_finalize(stmt);

    if (actual_recipient != recipient_id) {
        return MESSAGE_REPO_ERR_FORBIDDEN;
    }

    if (is_delivered) {
        /* Đã được ACK trước đó: giữ nguyên và trả thành công */
        return MESSAGE_REPO_OK;
    }

    /* Cập nhật delivered_at (bảo đảm >= created_at theo CHECK constraint) */
    int64_t eff_delivered_at = (delivered_at >= created_at) ? delivered_at : created_at;
    const char *update_sql = "UPDATE direct_messages SET delivered_at = ? WHERE message_id = ?;";
    rc = sqlite3_prepare_v2(db->handle, update_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, eff_delivered_at);
    sqlite3_bind_int64(stmt, 2, message_id);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        return MESSAGE_REPO_ERR_DB;
    }
    return MESSAGE_REPO_OK;
}

MessageRepoResult message_repo_list_pending_after(Database *db,
                                                  int64_t recipient_id,
                                                  int64_t after_message_id,
                                                  size_t limit,
                                                  DirectMessageRecord *out_msgs,
                                                  size_t *out_count)
{
    if (db == NULL || db->handle == NULL || recipient_id <= 0 || after_message_id < 0 ||
        limit == 0 || limit > 1024 || out_msgs == NULL || out_count == NULL) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_count = 0;

    const char *sql =
        "SELECT dm.message_id, dm.sender_id, u_s.username, dm.recipient_id, u_r.username, "
        "       dm.client_msg_id, dm.body, dm.created_at, dm.delivered_at "
        "FROM direct_messages dm "
        "LEFT JOIN users u_s ON dm.sender_id = u_s.user_id "
        "LEFT JOIN users u_r ON dm.recipient_id = u_r.user_id "
        "WHERE dm.recipient_id = ? AND dm.delivered_at IS NULL AND dm.message_id > ? "
        "ORDER BY dm.message_id ASC "
        "LIMIT ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, recipient_id);
    sqlite3_bind_int64(stmt, 2, after_message_id);
    sqlite3_bind_int64(stmt, 3, (int64_t)limit);

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count < limit) {
            populate_direct_message_record(stmt, &out_msgs[count]);
            count++;
        }
    }
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        return MESSAGE_REPO_ERR_DB;
    }

    *out_count = count;
    return MESSAGE_REPO_OK;
}

MessageRepoResult message_repo_list_pending_for_recipient(Database *db,
                                                         int64_t recipient_id,
                                                         size_t limit,
                                                         DirectMessageRecord *out_msgs,
                                                         size_t *out_count)
{
    return message_repo_list_pending_after(db, recipient_id, 0, limit, out_msgs, out_count);
}

MessageRepoResult message_repo_list_history(Database *db,
                                           int64_t u1,
                                           int64_t u2,
                                           int64_t after_message_id,
                                           size_t limit,
                                           DirectMessageRecord *out_msgs,
                                           size_t *out_count,
                                           bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || u1 <= 0 || u2 <= 0 || u1 == u2 ||
        after_message_id < 0 || limit == 0 || limit > 1024 ||
        out_msgs == NULL || out_count == NULL || out_has_more == NULL) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_count = 0;
    *out_has_more = false;

    const char *sql =
        "SELECT dm.message_id, dm.sender_id, u_s.username, dm.recipient_id, u_r.username, "
        "       dm.client_msg_id, dm.body, dm.created_at, dm.delivered_at "
        "FROM ("
        "    SELECT * FROM direct_messages WHERE sender_id = ? AND recipient_id = ? AND message_id > ? "
        "    UNION ALL "
        "    SELECT * FROM direct_messages WHERE sender_id = ? AND recipient_id = ? AND message_id > ? "
        ") dm "
        "LEFT JOIN users u_s ON dm.sender_id = u_s.user_id "
        "LEFT JOIN users u_r ON dm.recipient_id = u_r.user_id "
        "ORDER BY dm.message_id ASC "
        "LIMIT ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return MESSAGE_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, u1);
    sqlite3_bind_int64(stmt, 2, u2);
    sqlite3_bind_int64(stmt, 3, after_message_id);
    sqlite3_bind_int64(stmt, 4, u2);
    sqlite3_bind_int64(stmt, 5, u1);
    sqlite3_bind_int64(stmt, 6, after_message_id);
    sqlite3_bind_int64(stmt, 7, (int64_t)(limit + 1));

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count < limit) {
            populate_direct_message_record(stmt, &out_msgs[count]);
            count++;
        } else {
            *out_has_more = true;
        }
    }
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        return MESSAGE_REPO_ERR_DB;
    }

    *out_count = count;
    return MESSAGE_REPO_OK;
}

static void populate_group_message_record(sqlite3_stmt *stmt, GroupMessageRecord *out_msg)
{
    if (out_msg == NULL) {
        return;
    }
    memset(out_msg, 0, sizeof(*out_msg));
    out_msg->message_id = sqlite3_column_int64(stmt, 0);
    out_msg->group_id = sqlite3_column_int64(stmt, 1);

    const unsigned char *group_name = sqlite3_column_text(stmt, 2);
    if (group_name != NULL) {
        snprintf(out_msg->group_name, sizeof(out_msg->group_name), "%s", (const char *)group_name);
    }

    out_msg->sender_id = sqlite3_column_int64(stmt, 3);
    const unsigned char *sender_uname = sqlite3_column_text(stmt, 4);
    if (sender_uname != NULL) {
        snprintf(out_msg->sender_username, sizeof(out_msg->sender_username), "%s", (const char *)sender_uname);
    }

    const unsigned char *c_msg_id = sqlite3_column_text(stmt, 5);
    if (c_msg_id != NULL) {
        snprintf(out_msg->client_msg_id, sizeof(out_msg->client_msg_id), "%s", (const char *)c_msg_id);
    }

    const unsigned char *body = sqlite3_column_text(stmt, 6);
    if (body != NULL) {
        snprintf(out_msg->body, sizeof(out_msg->body), "%s", (const char *)body);
    }

    out_msg->created_at = sqlite3_column_int64(stmt, 7);
}

MessageRepoResult message_repo_find_group_by_id(Database *db,
                                                int64_t message_id,
                                                GroupMessageRecord *out_msg)
{
    if (db == NULL || db->handle == NULL || message_id <= 0) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql =
        "SELECT gm.message_id, gm.group_id, g.name, gm.sender_id, u.username, "
        "       gm.client_msg_id, gm.body, gm.created_at "
        "FROM group_messages gm "
        "LEFT JOIN chat_groups g ON gm.group_id = g.group_id "
        "LEFT JOIN users u ON gm.sender_id = u.user_id "
        "WHERE gm.message_id = ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, message_id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        populate_group_message_record(stmt, out_msg);
        sqlite3_finalize(stmt);
        return MESSAGE_REPO_OK;
    }

    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        return MESSAGE_REPO_ERR_NOT_FOUND;
    }
    return MESSAGE_REPO_ERR_DB;
}

MessageRepoResult message_repo_find_group_by_client_msg_id(Database *db,
                                                           int64_t sender_id,
                                                           const char *client_msg_id,
                                                           GroupMessageRecord *out_msg)
{
    if (db == NULL || db->handle == NULL || sender_id <= 0 || !message_repo_validate_client_msg_id(client_msg_id)) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql =
        "SELECT gm.message_id, gm.group_id, g.name, gm.sender_id, u.username, "
        "       gm.client_msg_id, gm.body, gm.created_at "
        "FROM group_messages gm "
        "LEFT JOIN chat_groups g ON gm.group_id = g.group_id "
        "LEFT JOIN users u ON gm.sender_id = u.user_id "
        "WHERE gm.sender_id = ? AND gm.client_msg_id = ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }

    sqlite3_bind_int64(stmt, 1, sender_id);
    sqlite3_bind_text(stmt, 2, client_msg_id, -1, SQLITE_STATIC);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        populate_group_message_record(stmt, out_msg);
        sqlite3_finalize(stmt);
        return MESSAGE_REPO_OK;
    }

    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        return MESSAGE_REPO_ERR_NOT_FOUND;
    }
    return MESSAGE_REPO_ERR_DB;
}

MessageRepoResult message_repo_insert_group(Database *db,
                                            int64_t group_id,
                                            int64_t sender_id,
                                            const char *client_msg_id,
                                            const char *body,
                                            int64_t created_at,
                                            GroupMessageRecord *out_msg,
                                            int64_t *out_recipient_ids,
                                            size_t max_recipients,
                                            size_t *out_recipient_count)
{
    if (out_recipient_count != NULL) {
        *out_recipient_count = 0;
    }
    if (db == NULL || db->handle == NULL || group_id <= 0 || sender_id <= 0 || created_at < 0) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }
    if (!message_repo_validate_client_msg_id(client_msg_id)) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }
    size_t body_len = 0;
    if (!message_repo_validate_body(body, &body_len)) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }

    /* 1. Kiểm tra Idempotency theo (sender_id, client_msg_id) */
    GroupMessageRecord existing = {0};
    MessageRepoResult find_res = message_repo_find_group_by_client_msg_id(db, sender_id, client_msg_id, &existing);
    if (find_res == MESSAGE_REPO_OK) {
        if (existing.group_id == group_id && strcmp(existing.body, body) == 0) {
            if (out_msg != NULL) {
                *out_msg = existing;
            }
            return MESSAGE_REPO_IDEMPOTENT_HIT;
        } else {
            return MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT;
        }
    } else if (find_res != MESSAGE_REPO_ERR_NOT_FOUND) {
        return find_res;
    }

    /* 2. Kiểm tra group_id tồn tại và kiểm tra closed_at */
    const char *check_group_sql = "SELECT closed_at FROM chat_groups WHERE group_id = ?;";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, check_group_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return (rc == SQLITE_DONE) ? MESSAGE_REPO_ERR_NOT_FOUND : MESSAGE_REPO_ERR_DB;
    }
    bool is_closed = (sqlite3_column_type(stmt, 0) != SQLITE_NULL);
    sqlite3_finalize(stmt);

    /* 3. Kiểm tra sender_id có là member trong group_members (kể cả khi đã đóng, snapshot vẫn lưu member) */
    const char *check_member_sql = "SELECT 1 FROM group_members WHERE group_id = ? AND user_id = ?;";
    rc = sqlite3_prepare_v2(db->handle, check_member_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);
    sqlite3_bind_int64(stmt, 2, sender_id);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW) {
        return (rc == SQLITE_DONE) ? MESSAGE_REPO_ERR_FORBIDDEN : MESSAGE_REPO_ERR_DB;
    }

    /* Nếu người gửi là thành viên (được phép biết nhóm) nhưng nhóm đã đóng -> GROUP_CLOSED */
    if (is_closed) {
        return MESSAGE_REPO_ERR_GROUP_CLOSED;
    }

    /* 4. Chèn tin mới vào group_messages */
    const char *insert_msg_sql =
        "INSERT INTO group_messages (group_id, sender_id, client_msg_id, body, created_at) "
        "VALUES (?, ?, ?, ?, ?);";
    rc = sqlite3_prepare_v2(db->handle, insert_msg_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);
    sqlite3_bind_int64(stmt, 2, sender_id);
    sqlite3_bind_text(stmt, 3, client_msg_id, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, body, -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 5, created_at);

    rc = sqlite3_step(stmt);
    db_note_sqlite_rc(db, rc);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        if (rc == SQLITE_CONSTRAINT) {
            find_res = message_repo_find_group_by_client_msg_id(db, sender_id, client_msg_id, &existing);
            if (find_res == MESSAGE_REPO_OK) {
                if (existing.group_id == group_id && strcmp(existing.body, body) == 0) {
                    if (out_msg != NULL) {
                        *out_msg = existing;
                    }
                    return MESSAGE_REPO_IDEMPOTENT_HIT;
                }
                return MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT;
            }
        }
        return MESSAGE_REPO_ERR_DB;
    }

    int64_t new_msg_id = sqlite3_last_insert_rowid(db->handle);

    /* 5. Snapshot tất cả members (trừ sender) vào group_message_recipients */
    const char *get_members_sql =
        "SELECT user_id FROM group_members WHERE group_id = ? AND user_id != ? ORDER BY user_id ASC;";
    rc = sqlite3_prepare_v2(db->handle, get_members_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);
    sqlite3_bind_int64(stmt, 2, sender_id);

    const char *insert_rec_sql =
        "INSERT INTO group_message_recipients (message_id, recipient_id, delivered_at) "
        "VALUES (?, ?, NULL);";
    sqlite3_stmt *rec_stmt = NULL;
    int rc_rec = sqlite3_prepare_v2(db->handle, insert_rec_sql, -1, &rec_stmt, NULL);
    if (rc_rec != SQLITE_OK) {
        db_note_sqlite_rc(db, rc_rec);
        sqlite3_finalize(stmt);
        return MESSAGE_REPO_ERR_DB;
    }

    size_t rec_count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        int64_t rec_id = sqlite3_column_int64(stmt, 0);

        sqlite3_reset(rec_stmt);
        sqlite3_bind_int64(rec_stmt, 1, new_msg_id);
        sqlite3_bind_int64(rec_stmt, 2, rec_id);

        int step_rec = sqlite3_step(rec_stmt);
        if (step_rec != SQLITE_DONE) {
            db_note_sqlite_rc(db, step_rec);
            sqlite3_finalize(rec_stmt);
            sqlite3_finalize(stmt);
            return MESSAGE_REPO_ERR_DB;
        }

        if (out_recipient_ids != NULL && rec_count < max_recipients) {
            out_recipient_ids[rec_count] = rec_id;
        }
        rec_count++;
    }
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(rec_stmt);
        sqlite3_finalize(stmt);
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_finalize(rec_stmt);
    sqlite3_finalize(stmt);

    if (out_recipient_count != NULL) {
        *out_recipient_count = rec_count;
    }

    /* 6. Populate out_msg */
    if (out_msg != NULL) {
        return message_repo_find_group_by_id(db, new_msg_id, out_msg);
    }
    return MESSAGE_REPO_OK;
}

MessageRepoResult message_repo_mark_group_delivered(Database *db,
                                                    int64_t message_id,
                                                    int64_t recipient_id,
                                                    int64_t delivered_at)
{
    if (db == NULL || db->handle == NULL || message_id <= 0 || recipient_id <= 0 || delivered_at < 0) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }

    /* 1. Kiểm tra message_id có tồn tại trong group_messages và lấy created_at */
    const char *check_msg_sql = "SELECT created_at FROM group_messages WHERE message_id = ?;";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, check_msg_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, message_id);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(stmt);
        return (rc == SQLITE_DONE) ? MESSAGE_REPO_ERR_NOT_FOUND : MESSAGE_REPO_ERR_DB;
    }
    int64_t created_at = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);

    /* 2. Kiểm tra recipient_id có receipt trong group_message_recipients hay không */
    const char *find_rec_sql =
        "SELECT delivered_at FROM group_message_recipients WHERE message_id = ? AND recipient_id = ?;";
    rc = sqlite3_prepare_v2(db->handle, find_rec_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, message_id);
    sqlite3_bind_int64(stmt, 2, recipient_id);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(stmt);
        return (rc == SQLITE_DONE) ? MESSAGE_REPO_ERR_FORBIDDEN : MESSAGE_REPO_ERR_DB;
    }

    bool already_delivered = (sqlite3_column_type(stmt, 0) != SQLITE_NULL);
    sqlite3_finalize(stmt);

    if (already_delivered) {
        /* Giữ nguyên delivered_at đầu tiên theo quy định idempotency */
        return MESSAGE_REPO_OK;
    }

    /* 3. Cập nhật delivered_at (bảo đảm >= created_at) */
    int64_t eff_delivered_at = (delivered_at >= created_at) ? delivered_at : created_at;
    const char *update_sql =
        "UPDATE group_message_recipients SET delivered_at = ? "
        "WHERE message_id = ? AND recipient_id = ? AND delivered_at IS NULL;";
    rc = sqlite3_prepare_v2(db->handle, update_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, eff_delivered_at);
    sqlite3_bind_int64(stmt, 2, message_id);
    sqlite3_bind_int64(stmt, 3, recipient_id);

    rc = sqlite3_step(stmt);
    db_note_sqlite_rc(db, rc);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        return MESSAGE_REPO_ERR_DB;
    }
    return MESSAGE_REPO_OK;
}

MessageRepoResult message_repo_list_pending_group_after(Database *db,
                                                        int64_t recipient_id,
                                                        int64_t after_message_id,
                                                        size_t limit,
                                                        GroupMessageRecord *out_msgs,
                                                        size_t *out_count)
{
    if (out_count != NULL) {
        *out_count = 0;
    }
    if (db == NULL || db->handle == NULL || recipient_id <= 0 || after_message_id < 0 ||
        out_msgs == NULL || out_count == NULL) {
        return MESSAGE_REPO_ERR_INVALID_ARGUMENT;
    }
    if (limit == 0 || limit > 32) {
        limit = 32;
    }

    const char *sql =
        "SELECT gm.message_id, gm.group_id, g.name, gm.sender_id, u.username, "
        "       gm.client_msg_id, gm.body, gm.created_at "
        "FROM group_message_recipients r "
        "JOIN group_messages gm ON r.message_id = gm.message_id "
        "JOIN chat_groups g ON gm.group_id = g.group_id "
        "JOIN users u ON gm.sender_id = u.user_id "
        "WHERE r.recipient_id = ? AND r.delivered_at IS NULL AND gm.message_id > ? "
        "ORDER BY gm.message_id ASC "
        "LIMIT ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return MESSAGE_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, recipient_id);
    sqlite3_bind_int64(stmt, 2, after_message_id);
    sqlite3_bind_int64(stmt, 3, (int64_t)limit);

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        populate_group_message_record(stmt, &out_msgs[count]);
        count++;
    }
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        return MESSAGE_REPO_ERR_DB;
    }

    *out_count = count;
    return MESSAGE_REPO_OK;
}

const char *message_repo_result_to_string(MessageRepoResult result)
{
    switch (result) {
    case MESSAGE_REPO_OK:
        return "Thao tác thành công";
    case MESSAGE_REPO_IDEMPOTENT_HIT:
        return "Tin nhắn đã tồn tại và trùng khớp idempotency";
    case MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT:
        return "Xung đột idempotency: cùng client_msg_id nhưng khác đích hoặc nội dung";
    case MESSAGE_REPO_ERR_NOT_FOUND:
        return "Không tìm thấy tin nhắn";
    case MESSAGE_REPO_ERR_FORBIDDEN:
        return "Không có quyền gửi tin hoặc xác nhận nhận tin";
    case MESSAGE_REPO_ERR_GROUP_CLOSED:
        return "Nhóm đã bị đóng/xóa logic";
    case MESSAGE_REPO_ERR_SELF_SEND:
        return "Không thể tự gửi tin nhắn cho chính mình";
    case MESSAGE_REPO_ERR_INVALID_ARGUMENT:
        return "Đối số không hợp lệ";
    case MESSAGE_REPO_ERR_DB:
        return "Lỗi cơ sở dữ liệu nội bộ";
    }
    return "Lỗi tin nhắn không xác định";
}
