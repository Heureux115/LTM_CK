#define _POSIX_C_SOURCE 200809L
#include "server/repos/group_repo.h"

#include <stdio.h>
#include <string.h>

static bool is_valid_utf8_group(const unsigned char *bytes, size_t length)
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

static bool tx_enter(Database *db, bool *out_own_tx)
{
    if (db == NULL || db->handle == NULL || out_own_tx == NULL) {
        return false;
    }
    if (db_in_transaction(db)) {
        *out_own_tx = false;
        return true;
    }
    if (db_begin_immediate(db) != DB_OK) {
        return false;
    }
    *out_own_tx = true;
    return true;
}

static void tx_abort(Database *db, bool own_tx)
{
    if (own_tx) {
        db_rollback(db);
    }
}

static bool tx_finish(Database *db, bool own_tx)
{
    if (!own_tx) {
        return true;
    }
    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return false;
    }
    return true;
}

bool group_repo_validate_name(const char *name)
{
    if (name == NULL) {
        return false;
    }
    const unsigned char *start = (const unsigned char *)name;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') {
        start++;
    }
    if (*start == '\0') {
        return false;
    }
    const unsigned char *end = (const unsigned char *)name + strlen(name) - 1;
    while (end > start && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) {
        end--;
    }
    size_t trimmed_len = (size_t)(end - start + 1);
    if (trimmed_len < CHAT_GROUP_NAME_MIN_BYTES || trimmed_len > CHAT_GROUP_NAME_MAX_BYTES) {
        return false;
    }
    for (const unsigned char *p = start; p <= end; p++) {
        if (*p < 32 || *p == 0x7f) {
            return false;
        }
    }
    return is_valid_utf8_group(start, trimmed_len);
}

bool group_repo_validate_visibility(const char *visibility)
{
    if (visibility == NULL) {
        return false;
    }
    return (strcmp(visibility, "public") == 0 || strcmp(visibility, "private") == 0);
}

GroupRepoResult group_repo_create_group(Database *db,
                                        const char *name,
                                        const char *visibility,
                                        int64_t owner_id,
                                        int64_t created_at,
                                        ChatGroupRecord *out_group)
{
    if (db == NULL || db->handle == NULL || owner_id <= 0 || created_at < 0 || out_group == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    if (!group_repo_validate_name(name) || !group_repo_validate_visibility(visibility)) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    char trimmed_name[CHAT_GROUP_NAME_MAX_BYTES + 1] = {0};
    const char *start = name;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') {
        start++;
    }
    const char *end = name + strlen(name) - 1;
    while (end > start && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) {
        end--;
    }
    size_t tlen = (size_t)(end - start + 1);
    if (tlen > CHAT_GROUP_NAME_MAX_BYTES) {
        tlen = CHAT_GROUP_NAME_MAX_BYTES;
    }
    memcpy(trimmed_name, start, tlen);
    trimmed_name[tlen] = '\0';

    bool own_tx = false;
    if (!tx_enter(db, &own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    /* 1. Kiểm tra owner tồn tại và lấy username */
    char owner_username[CHAT_USERNAME_MAX_LEN + 1] = {0};
    const char *check_owner_sql = "SELECT username FROM users WHERE user_id = ?;";
    sqlite3_stmt *owner_stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, check_owner_sql, -1, &owner_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(owner_stmt, 1, owner_id);
    rc = sqlite3_step(owner_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(owner_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    const char *u_text = (const char *)sqlite3_column_text(owner_stmt, 0);
    if (u_text != NULL) {
        snprintf(owner_username, sizeof(owner_username), "%s", u_text);
    }
    sqlite3_finalize(owner_stmt);

    /* 2. INSERT vào bảng chat_groups */
    const char *insert_group_sql =
        "INSERT INTO chat_groups (name, visibility, owner_id, created_at) "
        "VALUES (?, ?, ?, ?);";
    sqlite3_stmt *group_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, insert_group_sql, -1, &group_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_text(group_stmt, 1, trimmed_name, -1, SQLITE_STATIC);
    sqlite3_bind_text(group_stmt, 2, visibility, -1, SQLITE_STATIC);
    sqlite3_bind_int64(group_stmt, 3, owner_id);
    sqlite3_bind_int64(group_stmt, 4, created_at);

    rc = sqlite3_step(group_stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(group_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(group_stmt);

    int64_t group_id = sqlite3_last_insert_rowid(db->handle);

    /* 3. INSERT đồng thời owner vào group_members */
    const char *insert_member_sql =
        "INSERT INTO group_members (group_id, user_id, joined_at) "
        "VALUES (?, ?, ?);";
    sqlite3_stmt *member_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, insert_member_sql, -1, &member_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(member_stmt, 1, group_id);
    sqlite3_bind_int64(member_stmt, 2, owner_id);
    sqlite3_bind_int64(member_stmt, 3, created_at);

    rc = sqlite3_step(member_stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(member_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(member_stmt);

    if (!tx_finish(db, own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    memset(out_group, 0, sizeof(*out_group));
    out_group->group_id = group_id;
    snprintf(out_group->name, sizeof(out_group->name), "%s", trimmed_name);
    snprintf(out_group->visibility, sizeof(out_group->visibility), "%s", visibility);
    out_group->owner_id = owner_id;
    snprintf(out_group->owner_username, sizeof(out_group->owner_username), "%s", owner_username);
    out_group->created_at = created_at;
    out_group->closed_at = 0;
    out_group->is_closed = false;
    out_group->member_count = 1;

    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_find_by_id(Database *db,
                                      int64_t group_id,
                                      ChatGroupRecord *out_group)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || out_group == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql =
        "SELECT cg.group_id, cg.name, cg.visibility, cg.owner_id, u.username, "
        "       cg.created_at, cg.closed_at, "
        "       (SELECT COUNT(*) FROM group_members gm2 WHERE gm2.group_id = cg.group_id) "
        "FROM chat_groups cg "
        "LEFT JOIN users u ON cg.owner_id = u.user_id "
        "WHERE cg.group_id = ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(stmt);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }

    memset(out_group, 0, sizeof(*out_group));
    out_group->group_id = sqlite3_column_int64(stmt, 0);

    const char *gname = (const char *)sqlite3_column_text(stmt, 1);
    if (gname != NULL) {
        snprintf(out_group->name, sizeof(out_group->name), "%s", gname);
    }
    const char *gvis = (const char *)sqlite3_column_text(stmt, 2);
    if (gvis != NULL) {
        snprintf(out_group->visibility, sizeof(out_group->visibility), "%s", gvis);
    }
    out_group->owner_id = sqlite3_column_int64(stmt, 3);
    const char *ouname = (const char *)sqlite3_column_text(stmt, 4);
    if (ouname != NULL) {
        snprintf(out_group->owner_username, sizeof(out_group->owner_username), "%s", ouname);
    }
    out_group->created_at = sqlite3_column_int64(stmt, 5);
    if (sqlite3_column_type(stmt, 6) != SQLITE_NULL) {
        out_group->closed_at = sqlite3_column_int64(stmt, 6);
        out_group->is_closed = true;
    } else {
        out_group->closed_at = 0;
        out_group->is_closed = false;
    }
    out_group->member_count = (size_t)sqlite3_column_int64(stmt, 7);

    sqlite3_finalize(stmt);
    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_is_member(Database *db,
                                     int64_t group_id,
                                     int64_t user_id,
                                     bool *out_is_member)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || user_id <= 0 || out_is_member == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_is_member = false;

    const char *sql =
        "SELECT 1 FROM group_members gm "
        "JOIN chat_groups cg ON gm.group_id = cg.group_id "
        "WHERE gm.group_id = ? AND gm.user_id = ? AND cg.closed_at IS NULL;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);
    sqlite3_bind_int64(stmt, 2, user_id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *out_is_member = true;
        sqlite3_finalize(stmt);
        return GROUP_REPO_OK;
    }
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return GROUP_REPO_OK;
    }
    db_note_sqlite_rc(db, rc);
    sqlite3_finalize(stmt);
    return GROUP_REPO_ERR_DB;
}

GroupRepoResult group_repo_is_in_member_snapshot(Database *db,
                                                 int64_t group_id,
                                                 int64_t user_id,
                                                 bool *out_in_snapshot)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || user_id <= 0 || out_in_snapshot == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_in_snapshot = false;

    const char *sql = "SELECT 1 FROM group_members WHERE group_id = ? AND user_id = ?;";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);
    sqlite3_bind_int64(stmt, 2, user_id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *out_in_snapshot = true;
        sqlite3_finalize(stmt);
        return GROUP_REPO_OK;
    }
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return GROUP_REPO_OK;
    }
    db_note_sqlite_rc(db, rc);
    sqlite3_finalize(stmt);
    return GROUP_REPO_ERR_DB;
}

GroupRepoResult group_repo_get_member_count(Database *db,
                                            int64_t group_id,
                                            size_t *out_count)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || out_count == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_count = 0;

    const char *sql = "SELECT COUNT(*) FROM group_members WHERE group_id = ?;";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *out_count = (size_t)sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
        return GROUP_REPO_OK;
    }
    db_note_sqlite_rc(db, rc);
    sqlite3_finalize(stmt);
    return GROUP_REPO_ERR_DB;
}

GroupRepoResult group_repo_list_members(Database *db,
                                        int64_t group_id,
                                        int64_t after_user_id,
                                        size_t limit,
                                        GroupMemberRecord *out_members,
                                        size_t *out_count,
                                        bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || after_user_id < 0 ||
        limit == 0 || limit > 1024 ||
        out_members == NULL || out_count == NULL || out_has_more == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_count = 0;
    *out_has_more = false;

    const char *sql =
        "SELECT gm.group_id, gm.user_id, u.username, gm.joined_at, "
        "       (cg.owner_id = gm.user_id) AS is_owner "
        "FROM group_members gm "
        "JOIN users u ON gm.user_id = u.user_id "
        "JOIN chat_groups cg ON gm.group_id = cg.group_id "
        "WHERE gm.group_id = ? AND gm.user_id > ? "
        "ORDER BY gm.user_id ASC "
        "LIMIT ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);
    sqlite3_bind_int64(stmt, 2, after_user_id);
    sqlite3_bind_int64(stmt, 3, (int64_t)limit + 1);

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count < limit) {
            out_members[count].group_id = sqlite3_column_int64(stmt, 0);
            out_members[count].user_id = sqlite3_column_int64(stmt, 1);
            const char *uname = (const char *)sqlite3_column_text(stmt, 2);
            if (uname != NULL) {
                snprintf(out_members[count].username, sizeof(out_members[count].username), "%s", uname);
            } else {
                out_members[count].username[0] = '\0';
            }
            out_members[count].joined_at = sqlite3_column_int64(stmt, 3);
            out_members[count].is_owner = (sqlite3_column_int(stmt, 4) != 0);
            count++;
        } else {
            *out_has_more = true;
            break;
        }
    }

    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    *out_count = count;
    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_add_member(Database *db,
                                      int64_t group_id,
                                      int64_t user_id,
                                      int64_t joined_at)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || user_id <= 0 || joined_at < 0) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    bool own_tx = false;
    if (!tx_enter(db, &own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    /* 1. Kiểm tra nhóm tồn tại và còn mở */
    const char *check_group_sql = "SELECT closed_at FROM chat_groups WHERE group_id = ?;";
    sqlite3_stmt *grp_stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, check_group_sql, -1, &grp_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(grp_stmt, 1, group_id);
    rc = sqlite3_step(grp_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(grp_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    if (sqlite3_column_type(grp_stmt, 0) != SQLITE_NULL) {
        sqlite3_finalize(grp_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_GROUP_CLOSED;
    }
    sqlite3_finalize(grp_stmt);

    /* 2. Kiểm tra user tồn tại */
    const char *check_user_sql = "SELECT 1 FROM users WHERE user_id = ?;";
    sqlite3_stmt *usr_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, check_user_sql, -1, &usr_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(usr_stmt, 1, user_id);
    rc = sqlite3_step(usr_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(usr_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(usr_stmt);

    /* 3. Kiểm tra user đã là member chưa */
    const char *check_mem_sql = "SELECT 1 FROM group_members WHERE group_id = ? AND user_id = ?;";
    sqlite3_stmt *mem_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, check_mem_sql, -1, &mem_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(mem_stmt, 1, group_id);
    sqlite3_bind_int64(mem_stmt, 2, user_id);
    rc = sqlite3_step(mem_stmt);
    if (rc == SQLITE_ROW) {
        sqlite3_finalize(mem_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_ALREADY_MEMBER;
    }
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(mem_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(mem_stmt);

    /* 4. Kiểm tra giới hạn 50 member */
    const char *count_sql = "SELECT COUNT(*) FROM group_members WHERE group_id = ?;";
    sqlite3_stmt *cnt_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, count_sql, -1, &cnt_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(cnt_stmt, 1, group_id);
    rc = sqlite3_step(cnt_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(cnt_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    size_t current_count = (size_t)sqlite3_column_int64(cnt_stmt, 0);
    sqlite3_finalize(cnt_stmt);
    if (current_count >= CHAT_GROUP_MAX_MEMBERS) {
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_LIMIT_EXCEEDED;
    }

    /* 5. INSERT thành viên mới */
    const char *insert_sql =
        "INSERT INTO group_members (group_id, user_id, joined_at) "
        "VALUES (?, ?, ?);";
    sqlite3_stmt *ins_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, insert_sql, -1, &ins_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(ins_stmt, 1, group_id);
    sqlite3_bind_int64(ins_stmt, 2, user_id);
    sqlite3_bind_int64(ins_stmt, 3, joined_at);

    rc = sqlite3_step(ins_stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(ins_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(ins_stmt);

    if (!tx_finish(db, own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_remove_member(Database *db,
                                         int64_t group_id,
                                         int64_t user_id)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || user_id <= 0) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    bool own_tx = false;
    if (!tx_enter(db, &own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    /* 1. Kiểm tra nhóm tồn tại, mở và xem user có phải là owner không */
    const char *check_group_sql = "SELECT owner_id, closed_at FROM chat_groups WHERE group_id = ?;";
    sqlite3_stmt *grp_stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, check_group_sql, -1, &grp_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(grp_stmt, 1, group_id);
    rc = sqlite3_step(grp_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(grp_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    int64_t owner_id = sqlite3_column_int64(grp_stmt, 0);
    if (sqlite3_column_type(grp_stmt, 1) != SQLITE_NULL) {
        sqlite3_finalize(grp_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_GROUP_CLOSED;
    }
    sqlite3_finalize(grp_stmt);

    if (user_id == owner_id) {
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_FORBIDDEN;
    }

    /* 2. Kiểm tra user có trong group_members không */
    const char *check_mem_sql = "SELECT 1 FROM group_members WHERE group_id = ? AND user_id = ?;";
    sqlite3_stmt *mem_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, check_mem_sql, -1, &mem_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(mem_stmt, 1, group_id);
    sqlite3_bind_int64(mem_stmt, 2, user_id);
    rc = sqlite3_step(mem_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(mem_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_MEMBER : GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(mem_stmt);

    /* 3. DELETE khỏi group_members */
    const char *del_sql = "DELETE FROM group_members WHERE group_id = ? AND user_id = ?;";
    sqlite3_stmt *del_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, del_sql, -1, &del_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(del_stmt, 1, group_id);
    sqlite3_bind_int64(del_stmt, 2, user_id);
    rc = sqlite3_step(del_stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(del_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(del_stmt);

    if (!tx_finish(db, own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_transfer_ownership(Database *db,
                                              int64_t group_id,
                                              int64_t current_owner_id,
                                              int64_t new_owner_id)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 ||
        current_owner_id <= 0 || new_owner_id <= 0 || current_owner_id == new_owner_id) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    bool own_tx = false;
    if (!tx_enter(db, &own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    /* 1. Kiểm tra nhóm mở và current_owner_id đúng là owner */
    const char *check_grp_sql = "SELECT owner_id, closed_at FROM chat_groups WHERE group_id = ?;";
    sqlite3_stmt *grp_stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, check_grp_sql, -1, &grp_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(grp_stmt, 1, group_id);
    rc = sqlite3_step(grp_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(grp_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    int64_t actual_owner = sqlite3_column_int64(grp_stmt, 0);
    bool is_closed = (sqlite3_column_type(grp_stmt, 1) != SQLITE_NULL);
    sqlite3_finalize(grp_stmt);

    if (actual_owner != current_owner_id) {
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_FORBIDDEN;
    }
    if (is_closed) {
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_GROUP_CLOSED;
    }

    /* 2. Kiểm tra new_owner_id có phải là member của nhóm không */
    const char *check_mem_sql = "SELECT 1 FROM group_members WHERE group_id = ? AND user_id = ?;";
    sqlite3_stmt *mem_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, check_mem_sql, -1, &mem_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(mem_stmt, 1, group_id);
    sqlite3_bind_int64(mem_stmt, 2, new_owner_id);
    rc = sqlite3_step(mem_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(mem_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_MEMBER : GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(mem_stmt);

    /* 3. Cập nhật owner_id mới trong chat_groups */
    const char *update_sql = "UPDATE chat_groups SET owner_id = ? WHERE group_id = ?;";
    sqlite3_stmt *upd_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, update_sql, -1, &upd_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(upd_stmt, 1, new_owner_id);
    sqlite3_bind_int64(upd_stmt, 2, group_id);
    rc = sqlite3_step(upd_stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(upd_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(upd_stmt);

    if (!tx_finish(db, own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_close_group(Database *db,
                                       int64_t group_id,
                                       int64_t closed_at)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || closed_at < 0) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    bool own_tx = false;
    if (!tx_enter(db, &own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    /* 1. Kiểm tra nhóm tồn tại và chưa đóng, lấy created_at để clamp closed_at */
    const char *check_sql = "SELECT created_at, closed_at FROM chat_groups WHERE group_id = ?;";
    sqlite3_stmt *chk_stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, check_sql, -1, &chk_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(chk_stmt, 1, group_id);
    rc = sqlite3_step(chk_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(chk_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    int64_t grp_created_at = sqlite3_column_int64(chk_stmt, 0);
    if (sqlite3_column_type(chk_stmt, 1) != SQLITE_NULL) {
        sqlite3_finalize(chk_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_GROUP_CLOSED;
    }
    sqlite3_finalize(chk_stmt);

    int64_t eff_closed_at = (closed_at >= grp_created_at) ? closed_at : grp_created_at;

    /* 2. Cập nhật closed_at */
    const char *close_sql = "UPDATE chat_groups SET closed_at = ? WHERE group_id = ? AND closed_at IS NULL;";
    sqlite3_stmt *cls_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, close_sql, -1, &cls_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(cls_stmt, 1, eff_closed_at);
    sqlite3_bind_int64(cls_stmt, 2, group_id);
    rc = sqlite3_step(cls_stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(cls_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(cls_stmt);

    /* 3. Hủy toàn bộ lời mời pending của nhóm này sang 'canceled' (clamp resolved_at >= created_at) */
    const char *cancel_inv_sql =
        "UPDATE group_invitations "
        "SET status = 'canceled', resolved_at = CASE WHEN ? >= created_at THEN ? ELSE created_at END "
        "WHERE group_id = ? AND status = 'pending';";
    sqlite3_stmt *inv_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, cancel_inv_sql, -1, &inv_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(inv_stmt, 1, eff_closed_at);
    sqlite3_bind_int64(inv_stmt, 2, eff_closed_at);
    sqlite3_bind_int64(inv_stmt, 3, group_id);
    rc = sqlite3_step(inv_stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(inv_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(inv_stmt);

    if (!tx_finish(db, own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_list_pending_invitations_by_group(Database *db,
                                                             int64_t group_id,
                                                             GroupInvitationRecord *out_invs,
                                                             size_t max_invs,
                                                             size_t *out_count)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || out_count == NULL ||
        (max_invs > 0 && out_invs == NULL)) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_count = 0;
    if (max_invs == 0) {
        return GROUP_REPO_OK;
    }

    const char *sql =
        "SELECT gi.invitation_id, gi.group_id, cg.name, gi.inviter_id, u_inv.username, "
        "       gi.invitee_id, u_ee.username, gi.status, gi.created_at "
        "FROM group_invitations gi "
        "JOIN chat_groups cg ON gi.group_id = cg.group_id "
        "JOIN users u_inv ON gi.inviter_id = u_inv.user_id "
        "JOIN users u_ee ON gi.invitee_id = u_ee.user_id "
        "WHERE gi.group_id = ? AND gi.status = 'pending' "
        "ORDER BY gi.invitation_id ASC LIMIT ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);
    sqlite3_bind_int64(stmt, 2, (int64_t)(max_invs > 1024 ? 1024 : max_invs));

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW && count < max_invs) {
        memset(&out_invs[count], 0, sizeof(out_invs[count]));
        out_invs[count].invitation_id = sqlite3_column_int64(stmt, 0);
        out_invs[count].group_id = sqlite3_column_int64(stmt, 1);
        const char *gname = (const char *)sqlite3_column_text(stmt, 2);
        if (gname != NULL) {
            snprintf(out_invs[count].group_name, sizeof(out_invs[count].group_name), "%s", gname);
        }
        out_invs[count].inviter_id = sqlite3_column_int64(stmt, 3);
        const char *inv_name = (const char *)sqlite3_column_text(stmt, 4);
        if (inv_name != NULL) {
            snprintf(out_invs[count].inviter_username, sizeof(out_invs[count].inviter_username), "%s", inv_name);
        }
        out_invs[count].invitee_id = sqlite3_column_int64(stmt, 5);
        const char *ee_name = (const char *)sqlite3_column_text(stmt, 6);
        if (ee_name != NULL) {
            snprintf(out_invs[count].invitee_username, sizeof(out_invs[count].invitee_username), "%s", ee_name);
        }
        const char *st = (const char *)sqlite3_column_text(stmt, 7);
        if (st != NULL) {
            snprintf(out_invs[count].status, sizeof(out_invs[count].status), "%s", st);
        }
        out_invs[count].created_at = sqlite3_column_int64(stmt, 8);
        count++;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    *out_count = count;
    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_list_user_groups(Database *db,
                                            int64_t user_id,
                                            int64_t after_group_id,
                                            size_t limit,
                                            ChatGroupRecord *out_groups,
                                            size_t *out_count,
                                            bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || user_id <= 0 || after_group_id < 0 ||
        limit == 0 || limit > 1024 ||
        out_groups == NULL || out_count == NULL || out_has_more == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_count = 0;
    *out_has_more = false;

    const char *sql =
        "SELECT cg.group_id, cg.name, cg.visibility, cg.owner_id, u.username, "
        "       cg.created_at, cg.closed_at, "
        "       (SELECT COUNT(*) FROM group_members gm2 WHERE gm2.group_id = cg.group_id) "
        "FROM group_members gm "
        "JOIN chat_groups cg ON gm.group_id = cg.group_id "
        "JOIN users u ON cg.owner_id = u.user_id "
        "WHERE gm.user_id = ? AND cg.closed_at IS NULL AND cg.group_id > ? "
        "ORDER BY cg.group_id ASC "
        "LIMIT ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, user_id);
    sqlite3_bind_int64(stmt, 2, after_group_id);
    sqlite3_bind_int64(stmt, 3, (int64_t)limit + 1);

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count < limit) {
            memset(&out_groups[count], 0, sizeof(out_groups[count]));
            out_groups[count].group_id = sqlite3_column_int64(stmt, 0);
            const char *gname = (const char *)sqlite3_column_text(stmt, 1);
            if (gname != NULL) {
                snprintf(out_groups[count].name, sizeof(out_groups[count].name), "%s", gname);
            }
            const char *gvis = (const char *)sqlite3_column_text(stmt, 2);
            if (gvis != NULL) {
                snprintf(out_groups[count].visibility, sizeof(out_groups[count].visibility), "%s", gvis);
            }
            out_groups[count].owner_id = sqlite3_column_int64(stmt, 3);
            const char *ouname = (const char *)sqlite3_column_text(stmt, 4);
            if (ouname != NULL) {
                snprintf(out_groups[count].owner_username, sizeof(out_groups[count].owner_username), "%s", ouname);
            }
            out_groups[count].created_at = sqlite3_column_int64(stmt, 5);
            out_groups[count].closed_at = 0;
            out_groups[count].is_closed = false;
            out_groups[count].member_count = (size_t)sqlite3_column_int64(stmt, 7);
            count++;
        } else {
            *out_has_more = true;
            break;
        }
    }

    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    *out_count = count;
    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_list_user_closed_groups(Database *db,
                                                   int64_t user_id,
                                                   int64_t after_group_id,
                                                   size_t limit,
                                                   ChatGroupRecord *out_groups,
                                                   size_t *out_count,
                                                   bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || user_id <= 0 || after_group_id < 0 ||
        limit == 0 || limit > 1024 ||
        out_groups == NULL || out_count == NULL || out_has_more == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_count = 0;
    *out_has_more = false;

    const char *sql =
        "SELECT cg.group_id, cg.name, cg.visibility, cg.owner_id, u.username, "
        "       cg.created_at, cg.closed_at "
        "FROM group_members gm "
        "JOIN chat_groups cg ON gm.group_id = cg.group_id "
        "JOIN users u ON cg.owner_id = u.user_id "
        "WHERE gm.user_id = ? AND cg.closed_at IS NOT NULL AND cg.group_id > ? "
        "ORDER BY cg.group_id ASC "
        "LIMIT ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, user_id);
    sqlite3_bind_int64(stmt, 2, after_group_id);
    sqlite3_bind_int64(stmt, 3, (int64_t)limit + 1);

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count < limit) {
            memset(&out_groups[count], 0, sizeof(out_groups[count]));
            out_groups[count].group_id = sqlite3_column_int64(stmt, 0);
            const char *gname = (const char *)sqlite3_column_text(stmt, 1);
            if (gname != NULL) {
                snprintf(out_groups[count].name, sizeof(out_groups[count].name), "%s", gname);
            }
            const char *gvis = (const char *)sqlite3_column_text(stmt, 2);
            if (gvis != NULL) {
                snprintf(out_groups[count].visibility, sizeof(out_groups[count].visibility), "%s", gvis);
            }
            out_groups[count].owner_id = sqlite3_column_int64(stmt, 3);
            const char *ouname = (const char *)sqlite3_column_text(stmt, 4);
            if (ouname != NULL) {
                snprintf(out_groups[count].owner_username, sizeof(out_groups[count].owner_username), "%s", ouname);
            }
            out_groups[count].created_at = sqlite3_column_int64(stmt, 5);
            out_groups[count].closed_at = sqlite3_column_int64(stmt, 6);
            out_groups[count].is_closed = true;
            count++;
        } else {
            *out_has_more = true;
            break;
        }
    }

    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    *out_count = count;
    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_has_pending_invitation(Database *db,
                                                  int64_t group_id,
                                                  int64_t invitee_id,
                                                  bool *out_has_pending)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || invitee_id <= 0 || out_has_pending == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_has_pending = false;

    const char *sql =
        "SELECT 1 FROM group_invitations "
        "WHERE group_id = ? AND invitee_id = ? AND status = 'pending';";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, group_id);
    sqlite3_bind_int64(stmt, 2, invitee_id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *out_has_pending = true;
        sqlite3_finalize(stmt);
        return GROUP_REPO_OK;
    }
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return GROUP_REPO_OK;
    }
    db_note_sqlite_rc(db, rc);
    sqlite3_finalize(stmt);
    return GROUP_REPO_ERR_DB;
}

GroupRepoResult group_repo_create_invitation(Database *db,
                                             int64_t group_id,
                                             int64_t inviter_id,
                                             int64_t invitee_id,
                                             int64_t created_at,
                                             GroupInvitationRecord *out_inv)
{
    if (db == NULL || db->handle == NULL || group_id <= 0 || inviter_id <= 0 ||
        invitee_id <= 0 || inviter_id == invitee_id || created_at < 0 || out_inv == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    bool own_tx = false;
    if (!tx_enter(db, &own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    /* 1. Kiểm tra nhóm tồn tại, còn mở và lấy tên nhóm */
    char group_name[CHAT_GROUP_NAME_MAX_BYTES + 1] = {0};
    const char *check_grp_sql = "SELECT name, closed_at FROM chat_groups WHERE group_id = ?;";
    sqlite3_stmt *grp_stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, check_grp_sql, -1, &grp_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(grp_stmt, 1, group_id);
    rc = sqlite3_step(grp_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(grp_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    if (sqlite3_column_type(grp_stmt, 1) != SQLITE_NULL) {
        sqlite3_finalize(grp_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_GROUP_CLOSED;
    }
    const char *gname = (const char *)sqlite3_column_text(grp_stmt, 0);
    if (gname != NULL) {
        snprintf(group_name, sizeof(group_name), "%s", gname);
    }
    sqlite3_finalize(grp_stmt);

    /* 2. Kiểm tra inviter và invitee tồn tại */
    char inviter_username[CHAT_USERNAME_MAX_LEN + 1] = {0};
    char invitee_username[CHAT_USERNAME_MAX_LEN + 1] = {0};

    const char *u_sql = "SELECT username FROM users WHERE user_id = ?;";
    sqlite3_stmt *u_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, u_sql, -1, &u_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(u_stmt, 1, inviter_id);
    rc = sqlite3_step(u_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(u_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    const char *uname = (const char *)sqlite3_column_text(u_stmt, 0);
    if (uname != NULL) {
        snprintf(inviter_username, sizeof(inviter_username), "%s", uname);
    }
    sqlite3_reset(u_stmt);

    sqlite3_bind_int64(u_stmt, 1, invitee_id);
    rc = sqlite3_step(u_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(u_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    uname = (const char *)sqlite3_column_text(u_stmt, 0);
    if (uname != NULL) {
        snprintf(invitee_username, sizeof(invitee_username), "%s", uname);
    }
    sqlite3_finalize(u_stmt);

    /* 3. Kiểm tra invitee chưa là member */
    const char *mem_sql = "SELECT 1 FROM group_members WHERE group_id = ? AND user_id = ?;";
    sqlite3_stmt *mem_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, mem_sql, -1, &mem_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(mem_stmt, 1, group_id);
    sqlite3_bind_int64(mem_stmt, 2, invitee_id);
    rc = sqlite3_step(mem_stmt);
    if (rc == SQLITE_ROW) {
        sqlite3_finalize(mem_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_ALREADY_MEMBER;
    }
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(mem_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(mem_stmt);

    /* 4. Kiểm tra xem đã có lời mời pending cho invitee trong nhóm chưa */
    const char *inv_chk_sql =
        "SELECT 1 FROM group_invitations "
        "WHERE group_id = ? AND invitee_id = ? AND status = 'pending';";
    sqlite3_stmt *ichk_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, inv_chk_sql, -1, &ichk_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(ichk_stmt, 1, group_id);
    sqlite3_bind_int64(ichk_stmt, 2, invitee_id);
    rc = sqlite3_step(ichk_stmt);
    if (rc == SQLITE_ROW) {
        sqlite3_finalize(ichk_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_CONFLICT;
    }
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(ichk_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(ichk_stmt);

    /* 5. Kiểm tra nhóm chưa đạt trần 50 thành viên */
    const char *count_sql = "SELECT COUNT(*) FROM group_members WHERE group_id = ?;";
    sqlite3_stmt *cnt_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, count_sql, -1, &cnt_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(cnt_stmt, 1, group_id);
    rc = sqlite3_step(cnt_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(cnt_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    size_t count = (size_t)sqlite3_column_int64(cnt_stmt, 0);
    sqlite3_finalize(cnt_stmt);
    if (count >= CHAT_GROUP_MAX_MEMBERS) {
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_LIMIT_EXCEEDED;
    }

    /* 6. INSERT vào group_invitations */
    const char *ins_sql =
        "INSERT INTO group_invitations (group_id, inviter_id, invitee_id, status, created_at) "
        "VALUES (?, ?, ?, 'pending', ?);";
    sqlite3_stmt *ins_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, ins_sql, -1, &ins_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(ins_stmt, 1, group_id);
    sqlite3_bind_int64(ins_stmt, 2, inviter_id);
    sqlite3_bind_int64(ins_stmt, 3, invitee_id);
    sqlite3_bind_int64(ins_stmt, 4, created_at);

    rc = sqlite3_step(ins_stmt);
    if (rc != SQLITE_DONE) {
        int ext_rc = sqlite3_extended_errcode(db->handle);
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(ins_stmt);
        tx_abort(db, own_tx);
        if (rc == SQLITE_CONSTRAINT && ext_rc == SQLITE_CONSTRAINT_UNIQUE) {
            return GROUP_REPO_ERR_CONFLICT;
        }
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(ins_stmt);

    int64_t invitation_id = sqlite3_last_insert_rowid(db->handle);

    if (!tx_finish(db, own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    memset(out_inv, 0, sizeof(*out_inv));
    out_inv->invitation_id = invitation_id;
    out_inv->group_id = group_id;
    snprintf(out_inv->group_name, sizeof(out_inv->group_name), "%s", group_name);
    out_inv->inviter_id = inviter_id;
    snprintf(out_inv->inviter_username, sizeof(out_inv->inviter_username), "%s", inviter_username);
    out_inv->invitee_id = invitee_id;
    snprintf(out_inv->invitee_username, sizeof(out_inv->invitee_username), "%s", invitee_username);
    snprintf(out_inv->status, sizeof(out_inv->status), "pending");
    out_inv->created_at = created_at;
    out_inv->resolved_at = 0;

    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_find_invitation_by_id(Database *db,
                                                 int64_t invitation_id,
                                                 GroupInvitationRecord *out_inv)
{
    if (db == NULL || db->handle == NULL || invitation_id <= 0 || out_inv == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    const char *sql =
        "SELECT gi.invitation_id, gi.group_id, cg.name, gi.inviter_id, u_inv.username, "
        "       gi.invitee_id, u_ee.username, gi.status, gi.created_at, gi.resolved_at "
        "FROM group_invitations gi "
        "JOIN chat_groups cg ON gi.group_id = cg.group_id "
        "JOIN users u_inv ON gi.inviter_id = u_inv.user_id "
        "JOIN users u_ee ON gi.invitee_id = u_ee.user_id "
        "WHERE gi.invitation_id = ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, invitation_id);

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(stmt);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }

    memset(out_inv, 0, sizeof(*out_inv));
    out_inv->invitation_id = sqlite3_column_int64(stmt, 0);
    out_inv->group_id = sqlite3_column_int64(stmt, 1);
    const char *gname = (const char *)sqlite3_column_text(stmt, 2);
    if (gname != NULL) {
        snprintf(out_inv->group_name, sizeof(out_inv->group_name), "%s", gname);
    }
    out_inv->inviter_id = sqlite3_column_int64(stmt, 3);
    const char *inv_name = (const char *)sqlite3_column_text(stmt, 4);
    if (inv_name != NULL) {
        snprintf(out_inv->inviter_username, sizeof(out_inv->inviter_username), "%s", inv_name);
    }
    out_inv->invitee_id = sqlite3_column_int64(stmt, 5);
    const char *ee_name = (const char *)sqlite3_column_text(stmt, 6);
    if (ee_name != NULL) {
        snprintf(out_inv->invitee_username, sizeof(out_inv->invitee_username), "%s", ee_name);
    }
    const char *st = (const char *)sqlite3_column_text(stmt, 7);
    if (st != NULL) {
        snprintf(out_inv->status, sizeof(out_inv->status), "%s", st);
    }
    out_inv->created_at = sqlite3_column_int64(stmt, 8);
    if (sqlite3_column_type(stmt, 9) != SQLITE_NULL) {
        out_inv->resolved_at = sqlite3_column_int64(stmt, 9);
    } else {
        out_inv->resolved_at = 0;
    }

    sqlite3_finalize(stmt);
    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_list_pending_invitations_for_user(Database *db,
                                                             int64_t user_id,
                                                             int64_t after_invitation_id,
                                                             size_t limit,
                                                             GroupInvitationRecord *out_invs,
                                                             size_t *out_count,
                                                             bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || user_id <= 0 || after_invitation_id < 0 ||
        limit == 0 || limit > 1024 ||
        out_invs == NULL || out_count == NULL || out_has_more == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }
    *out_count = 0;
    *out_has_more = false;

    const char *sql =
        "SELECT gi.invitation_id, gi.group_id, cg.name, gi.inviter_id, u_inv.username, "
        "       gi.invitee_id, u_ee.username, gi.status, gi.created_at, gi.resolved_at "
        "FROM group_invitations gi "
        "JOIN chat_groups cg ON gi.group_id = cg.group_id "
        "JOIN users u_inv ON gi.inviter_id = u_inv.user_id "
        "JOIN users u_ee ON gi.invitee_id = u_ee.user_id "
        "WHERE gi.invitee_id = ? AND gi.status = 'pending' AND cg.closed_at IS NULL AND gi.invitation_id > ? "
        "ORDER BY gi.invitation_id ASC "
        "LIMIT ?;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(stmt, 1, user_id);
    sqlite3_bind_int64(stmt, 2, after_invitation_id);
    sqlite3_bind_int64(stmt, 3, (int64_t)limit + 1);

    size_t count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count < limit) {
            memset(&out_invs[count], 0, sizeof(out_invs[count]));
            out_invs[count].invitation_id = sqlite3_column_int64(stmt, 0);
            out_invs[count].group_id = sqlite3_column_int64(stmt, 1);
            const char *gname = (const char *)sqlite3_column_text(stmt, 2);
            if (gname != NULL) {
                snprintf(out_invs[count].group_name, sizeof(out_invs[count].group_name), "%s", gname);
            }
            out_invs[count].inviter_id = sqlite3_column_int64(stmt, 3);
            const char *inv_name = (const char *)sqlite3_column_text(stmt, 4);
            if (inv_name != NULL) {
                snprintf(out_invs[count].inviter_username, sizeof(out_invs[count].inviter_username), "%s", inv_name);
            }
            out_invs[count].invitee_id = sqlite3_column_int64(stmt, 5);
            const char *ee_name = (const char *)sqlite3_column_text(stmt, 6);
            if (ee_name != NULL) {
                snprintf(out_invs[count].invitee_username, sizeof(out_invs[count].invitee_username), "%s", ee_name);
            }
            const char *st = (const char *)sqlite3_column_text(stmt, 7);
            if (st != NULL) {
                snprintf(out_invs[count].status, sizeof(out_invs[count].status), "%s", st);
            }
            out_invs[count].created_at = sqlite3_column_int64(stmt, 8);
            out_invs[count].resolved_at = 0;
            count++;
        } else {
            *out_has_more = true;
            break;
        }
    }

    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        return GROUP_REPO_ERR_DB;
    }
    *out_count = count;
    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_accept_invitation(Database *db,
                                             int64_t invitation_id,
                                             int64_t invitee_id,
                                             int64_t resolved_at,
                                             ChatGroupRecord *out_group)
{
    if (db == NULL || db->handle == NULL || invitation_id <= 0 || invitee_id <= 0 ||
        resolved_at < 0 || out_group == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    bool own_tx = false;
    if (!tx_enter(db, &own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    /* 1. Tra cứu lời mời */
    const char *inv_sql =
        "SELECT group_id, invitee_id, status, created_at FROM group_invitations WHERE invitation_id = ?;";
    sqlite3_stmt *inv_stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, inv_sql, -1, &inv_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(inv_stmt, 1, invitation_id);
    rc = sqlite3_step(inv_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(inv_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    int64_t group_id = sqlite3_column_int64(inv_stmt, 0);
    int64_t actual_invitee = sqlite3_column_int64(inv_stmt, 1);
    const char *status = (const char *)sqlite3_column_text(inv_stmt, 2);
    int64_t inv_created_at = sqlite3_column_int64(inv_stmt, 3);

    if (actual_invitee != invitee_id) {
        sqlite3_finalize(inv_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_FORBIDDEN;
    }
    if (status == NULL || strcmp(status, "pending") != 0) {
        sqlite3_finalize(inv_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_CONFLICT;
    }
    sqlite3_finalize(inv_stmt);

    int64_t eff_resolved_at = (resolved_at >= inv_created_at) ? resolved_at : inv_created_at;

    /* 2. Kiểm tra nhóm còn mở */
    const char *grp_sql = "SELECT closed_at FROM chat_groups WHERE group_id = ?;";
    sqlite3_stmt *grp_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, grp_sql, -1, &grp_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(grp_stmt, 1, group_id);
    rc = sqlite3_step(grp_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(grp_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    if (sqlite3_column_type(grp_stmt, 0) != SQLITE_NULL) {
        sqlite3_finalize(grp_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_GROUP_CLOSED;
    }
    sqlite3_finalize(grp_stmt);

    /* 3. Kiểm tra trần 50 thành viên */
    const char *cnt_sql = "SELECT COUNT(*) FROM group_members WHERE group_id = ?;";
    sqlite3_stmt *cnt_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, cnt_sql, -1, &cnt_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(cnt_stmt, 1, group_id);
    rc = sqlite3_step(cnt_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(cnt_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    size_t mcount = (size_t)sqlite3_column_int64(cnt_stmt, 0);
    sqlite3_finalize(cnt_stmt);
    if (mcount >= CHAT_GROUP_MAX_MEMBERS) {
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_LIMIT_EXCEEDED;
    }

    /* 4. Cập nhật status invitation -> 'accepted' */
    const char *upd_inv =
        "UPDATE group_invitations SET status = 'accepted', resolved_at = ? WHERE invitation_id = ?;";
    sqlite3_stmt *upd_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, upd_inv, -1, &upd_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(upd_stmt, 1, eff_resolved_at);
    sqlite3_bind_int64(upd_stmt, 2, invitation_id);
    rc = sqlite3_step(upd_stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(upd_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(upd_stmt);

    /* 5. INSERT vào group_members */
    const char *ins_mem =
        "INSERT INTO group_members (group_id, user_id, joined_at) VALUES (?, ?, ?);";
    sqlite3_stmt *ins_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, ins_mem, -1, &ins_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(ins_stmt, 1, group_id);
    sqlite3_bind_int64(ins_stmt, 2, invitee_id);
    sqlite3_bind_int64(ins_stmt, 3, eff_resolved_at);
    rc = sqlite3_step(ins_stmt);
    if (rc != SQLITE_DONE) {
        int ext_rc = sqlite3_extended_errcode(db->handle);
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(ins_stmt);
        tx_abort(db, own_tx);
        if (rc == SQLITE_CONSTRAINT && (ext_rc == SQLITE_CONSTRAINT_PRIMARYKEY ||
                                        ext_rc == SQLITE_CONSTRAINT_UNIQUE)) {
            return GROUP_REPO_ERR_CONFLICT;
        }
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(ins_stmt);

    /* Populate out_group ngay trong cùng transaction trước khi commit */
    GroupRepoResult find_res = group_repo_find_by_id(db, group_id, out_group);
    if (find_res != GROUP_REPO_OK) {
        tx_abort(db, own_tx);
        return find_res;
    }

    if (!tx_finish(db, own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    return GROUP_REPO_OK;
}

GroupRepoResult group_repo_reject_invitation(Database *db,
                                             int64_t invitation_id,
                                             int64_t invitee_id,
                                             int64_t resolved_at,
                                             int64_t *out_group_id)
{
    if (db == NULL || db->handle == NULL || invitation_id <= 0 || invitee_id <= 0 ||
        resolved_at < 0 || out_group_id == NULL) {
        return GROUP_REPO_ERR_INVALID_ARGUMENT;
    }

    bool own_tx = false;
    if (!tx_enter(db, &own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    /* 1. Tra cứu lời mời */
    const char *inv_sql =
        "SELECT group_id, invitee_id, status, created_at FROM group_invitations WHERE invitation_id = ?;";
    sqlite3_stmt *inv_stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, inv_sql, -1, &inv_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(inv_stmt, 1, invitation_id);
    rc = sqlite3_step(inv_stmt);
    if (rc != SQLITE_ROW) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(inv_stmt);
        tx_abort(db, own_tx);
        return (rc == SQLITE_DONE) ? GROUP_REPO_ERR_NOT_FOUND : GROUP_REPO_ERR_DB;
    }
    int64_t group_id = sqlite3_column_int64(inv_stmt, 0);
    int64_t actual_invitee = sqlite3_column_int64(inv_stmt, 1);
    const char *status = (const char *)sqlite3_column_text(inv_stmt, 2);
    int64_t inv_created_at = sqlite3_column_int64(inv_stmt, 3);

    if (actual_invitee != invitee_id) {
        sqlite3_finalize(inv_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_FORBIDDEN;
    }
    if (status == NULL || strcmp(status, "pending") != 0) {
        sqlite3_finalize(inv_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_CONFLICT;
    }
    sqlite3_finalize(inv_stmt);

    int64_t eff_resolved_at = (resolved_at >= inv_created_at) ? resolved_at : inv_created_at;

    /* 2. Cập nhật status invitation -> 'rejected' */
    const char *upd_inv =
        "UPDATE group_invitations SET status = 'rejected', resolved_at = ? WHERE invitation_id = ?;";
    sqlite3_stmt *upd_stmt = NULL;
    rc = sqlite3_prepare_v2(db->handle, upd_inv, -1, &upd_stmt, NULL);
    if (rc != SQLITE_OK) {
        db_note_sqlite_rc(db, rc);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_bind_int64(upd_stmt, 1, eff_resolved_at);
    sqlite3_bind_int64(upd_stmt, 2, invitation_id);
    rc = sqlite3_step(upd_stmt);
    if (rc != SQLITE_DONE) {
        db_note_sqlite_rc(db, rc);
        sqlite3_finalize(upd_stmt);
        tx_abort(db, own_tx);
        return GROUP_REPO_ERR_DB;
    }
    sqlite3_finalize(upd_stmt);

    if (!tx_finish(db, own_tx)) {
        return GROUP_REPO_ERR_DB;
    }

    *out_group_id = group_id;
    return GROUP_REPO_OK;
}
