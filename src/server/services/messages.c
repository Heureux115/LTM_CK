#define _POSIX_C_SOURCE 200809L

#include "server/services/messages.h"
#include "server/repos/activity_repo.h"
#include "server/repos/friend_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "server/services/password.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *message_service_result_to_string(MessageServiceResult result)
{
    switch (result) {
    case MESSAGE_SERVICE_OK:
        return "Gửi tin nhắn thành công";
    case MESSAGE_SERVICE_IDEMPOTENT_HIT:
        return "Tin nhắn đã được lưu trữ trước đó (Idempotent hit)";
    case MESSAGE_SERVICE_INVALID_ARGUMENT:
        return "Tham số yêu cầu không hợp lệ";
    case MESSAGE_SERVICE_VALIDATION_ERROR:
        return "Dữ liệu client_msg_id hoặc nội dung tin nhắn không hợp lệ";
    case MESSAGE_SERVICE_SELF_SEND:
        return "Không thể tự gửi tin nhắn cho chính mình";
    case MESSAGE_SERVICE_NOT_FOUND:
        return "Người nhận không tồn tại trong hệ thống";
    case MESSAGE_SERVICE_FORBIDDEN:
        return "Hai người dùng chưa phải là bạn bè để nhắn tin";
    case MESSAGE_SERVICE_IDEMPOTENCY_CONFLICT:
        return "Xung đột Idempotency: cùng client_msg_id nhưng khác người nhận hoặc nội dung";
    case MESSAGE_SERVICE_STORAGE_ERROR:
        return "Lỗi truy vấn hoặc ghi cơ sở dữ liệu";
    case MESSAGE_SERVICE_INTERNAL_ERROR:
        return "Lỗi máy chủ nội bộ";
    }
    return "Lỗi dịch vụ tin nhắn không xác định";
}

MessageServiceResult message_service_send_direct(Database *db,
                                                 int64_t sender_id,
                                                 const char *sender_username,
                                                 int64_t recipient_id,
                                                 const char *client_msg_id,
                                                 const char *body,
                                                 const char *connection_id,
                                                 int64_t now_ms,
                                                 DirectMessageRecord *out_msg)
{
    if (db == NULL || db->handle == NULL || sender_id <= 0 || recipient_id <= 0 ||
        client_msg_id == NULL || body == NULL || now_ms < 0) {
        return MESSAGE_SERVICE_INVALID_ARGUMENT;
    }

    if (now_ms == 0) {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            now_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        }
    }

    /* 1. Kiểm tra không tự gửi cho chính mình */
    if (sender_id == recipient_id) {
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &sender_id, connection_id,
                          "message.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_USER, NULL, "VALIDATION_ERROR", NULL);
        return MESSAGE_SERVICE_SELF_SEND;
    }

    /* 2. Kiểm tra định dạng client_msg_id và body */
    if (!message_repo_validate_client_msg_id(client_msg_id) ||
        !message_repo_validate_body(body, NULL)) {
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &sender_id, connection_id,
                          "message.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_USER, NULL, "VALIDATION_ERROR", NULL);
        return MESSAGE_SERVICE_VALIDATION_ERROR;
    }

    /* 3. Bắt đầu transaction nguyên tử */
    if (db_begin_immediate(db) != DB_OK) {
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    /* 4. Kiểm tra sự tồn tại của người nhận trong bảng users */
    UserRecord recipient_user = {0};
    UserRepoResult ures = user_repo_find_by_id(db, recipient_id, &recipient_user);
    password_wipe(recipient_user.password_hash, sizeof(recipient_user.password_hash));
    if (ures != USER_REPO_OK) {
        db_rollback(db);
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &sender_id, connection_id,
                          "message.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_USER, NULL, "NOT_FOUND", NULL);
        return (ures == USER_REPO_NOT_FOUND) ? MESSAGE_SERVICE_NOT_FOUND : MESSAGE_SERVICE_STORAGE_ERROR;
    }

    /* 5. Thực thi insert trong repository (đã bao gồm kiểm tra idempotency và quan hệ bạn bè) */
    DirectMessageRecord msg_rec = {0};
    MessageRepoResult mres = message_repo_insert_direct(db, sender_id, recipient_id,
                                                        client_msg_id, body, now_ms, &msg_rec);

    char target_id_str[32] = {0};

    if (mres == MESSAGE_REPO_IDEMPOTENT_HIT) {
        /* Idempotent hit: đã tồn tại bản ghi giống 100% */
        snprintf(target_id_str, sizeof(target_id_str), "%lld", (long long)msg_rec.message_id);
        if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &sender_id, connection_id,
                              "message.send.idempotent_retry", ACTIVITY_OUTCOME_SUCCESS,
                              ACTIVITY_TARGET_MESSAGE, target_id_str, NULL, NULL) != ACTIVITY_REPO_OK) {
            db_rollback(db);
            return MESSAGE_SERVICE_STORAGE_ERROR;
        }
        if (db_commit(db) != DB_OK) {
            db_rollback(db);
            return MESSAGE_SERVICE_STORAGE_ERROR;
        }
        if (out_msg != NULL) {
            *out_msg = msg_rec;
        }
        return MESSAGE_SERVICE_IDEMPOTENT_HIT;
    }

    if (mres == MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT) {
        db_rollback(db);
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &sender_id, connection_id,
                          "message.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_USER, NULL, "IDEMPOTENCY_CONFLICT", NULL);
        return MESSAGE_SERVICE_IDEMPOTENCY_CONFLICT;
    }

    if (mres == MESSAGE_REPO_ERR_FORBIDDEN) {
        db_rollback(db);
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &sender_id, connection_id,
                          "message.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_USER, NULL, "FORBIDDEN", NULL);
        return MESSAGE_SERVICE_FORBIDDEN;
    }

    if (mres != MESSAGE_REPO_OK) {
        db_rollback(db);
        activity_repo_log(db, now_ms, ACTIVITY_LEVEL_ERROR, &sender_id, connection_id,
                          "message.send", ACTIVITY_OUTCOME_FAILURE,
                          ACTIVITY_TARGET_MESSAGE, NULL, "STORAGE_ERROR", NULL);
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    /* 6. Thành công: Ghi audit log và commit */
    snprintf(target_id_str, sizeof(target_id_str), "%lld", (long long)msg_rec.message_id);
    if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &sender_id, connection_id,
                          "message.send", ACTIVITY_OUTCOME_SUCCESS,
                          ACTIVITY_TARGET_MESSAGE, target_id_str, NULL, NULL) != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    if (out_msg != NULL) {
        *out_msg = msg_rec;
        /* Đảm bảo sender_username được cập nhật nếu record chưa có */
        if (out_msg->sender_username[0] == '\0' && sender_username != NULL) {
            snprintf(out_msg->sender_username, sizeof(out_msg->sender_username), "%s", sender_username);
        }
        if (out_msg->recipient_username[0] == '\0') {
            snprintf(out_msg->recipient_username, sizeof(out_msg->recipient_username), "%s", recipient_user.username);
        }
    }

    return MESSAGE_SERVICE_OK;
}

MessageServiceResult message_service_ack_delivery(Database *db,
                                                  int64_t recipient_id,
                                                  const MessageAckItem *items,
                                                  size_t count,
                                                  const char *connection_id,
                                                  int64_t now_ms,
                                                  MessageAckItem *out_acked,
                                                  size_t *out_count)
{
    if (db == NULL || db->handle == NULL || recipient_id <= 0 || now_ms < 0 ||
        items == NULL || out_acked == NULL || out_count == NULL) {
        return MESSAGE_SERVICE_INVALID_ARGUMENT;
    }

    if (count == 0 || count > CHAT_DELIVERY_ACK_MAX_ITEMS) {
        return MESSAGE_SERVICE_VALIDATION_ERROR;
    }

    if (now_ms == 0) {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            now_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        }
    }

    /* 1. Kiểm tra tính hợp lệ của từng item và kiểm tra không trùng lặp trong batch */
    for (size_t i = 0; i < count; ++i) {
        if (items[i].message_id <= 0) {
            return MESSAGE_SERVICE_VALIDATION_ERROR;
        }
        if (strcmp(items[i].scope, "direct") != 0 && strcmp(items[i].scope, "group") != 0) {
            return MESSAGE_SERVICE_VALIDATION_ERROR;
        }
        /* Kiểm tra trùng lặp */
        for (size_t j = i + 1; j < count; ++j) {
            if (items[i].message_id == items[j].message_id &&
                strcmp(items[i].scope, items[j].scope) == 0) {
                return MESSAGE_SERVICE_VALIDATION_ERROR;
            }
        }
    }

    /* 2. Mở transaction nguyên tử */
    if (db_begin_immediate(db) != DB_OK) {
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    /* 3. Xử lý từng item */
    for (size_t i = 0; i < count; ++i) {
        char target_id_str[32];
        snprintf(target_id_str, sizeof(target_id_str), "%lld", (long long)items[i].message_id);

        MessageRepoResult mres = MESSAGE_REPO_OK;
        if (strcmp(items[i].scope, "direct") == 0) {
            mres = message_repo_mark_delivered(
                db, items[i].message_id, recipient_id, now_ms);
        } else {
            mres = message_repo_mark_group_delivered(
                db, items[i].message_id, recipient_id, now_ms);
        }

        if (mres == MESSAGE_REPO_ERR_NOT_FOUND) {
            db_rollback(db);
            activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &recipient_id, connection_id,
                              "message.ack", ACTIVITY_OUTCOME_FAILURE,
                              ACTIVITY_TARGET_MESSAGE, target_id_str, "NOT_FOUND", NULL);
            return MESSAGE_SERVICE_NOT_FOUND;
        }

        if (mres == MESSAGE_REPO_ERR_FORBIDDEN) {
            db_rollback(db);
            activity_repo_log(db, now_ms, ACTIVITY_LEVEL_WARN, &recipient_id, connection_id,
                              "message.ack", ACTIVITY_OUTCOME_FAILURE,
                              ACTIVITY_TARGET_MESSAGE, target_id_str, "FORBIDDEN", NULL);
            return MESSAGE_SERVICE_FORBIDDEN;
        }

        if (mres != MESSAGE_REPO_OK) {
            db_rollback(db);
            activity_repo_log(db, now_ms, ACTIVITY_LEVEL_ERROR, &recipient_id, connection_id,
                              "message.ack", ACTIVITY_OUTCOME_FAILURE,
                              ACTIVITY_TARGET_MESSAGE, target_id_str, "STORAGE_ERROR", NULL);
            return MESSAGE_SERVICE_STORAGE_ERROR;
        }

        out_acked[i] = items[i];
    }

    /* 4. Ghi audit log thành công và commit */
    char first_id_str[32] = {0};
    snprintf(first_id_str, sizeof(first_id_str), "%lld", (long long)items[0].message_id);
    if (activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &recipient_id, connection_id,
                          "message.ack", ACTIVITY_OUTCOME_SUCCESS,
                          ACTIVITY_TARGET_MESSAGE, first_id_str, NULL, NULL) != ACTIVITY_REPO_OK) {
        db_rollback(db);
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    if (db_commit(db) != DB_OK) {
        db_rollback(db);
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    *out_count = count;
    return MESSAGE_SERVICE_OK;
}

MessageServiceResult message_service_list_history(Database *db,
                                                 int64_t user_id,
                                                 int64_t peer_user_id,
                                                 int64_t after_message_id,
                                                 size_t limit,
                                                 DirectMessageRecord *out_msgs,
                                                 size_t *out_count,
                                                 bool *out_has_more)
{
    if (db == NULL || db->handle == NULL || user_id <= 0 || peer_user_id <= 0 ||
        out_msgs == NULL || out_count == NULL || out_has_more == NULL) {
        return MESSAGE_SERVICE_INVALID_ARGUMENT;
    }

    if (user_id == peer_user_id) {
        return MESSAGE_SERVICE_SELF_SEND;
    }

    if (after_message_id < 0) {
        return MESSAGE_SERVICE_VALIDATION_ERROR;
    }

    if (limit == 0 || limit > 32) {
        limit = 32;
    }

    /* 1. Kiểm tra peer_user_id có tồn tại trong bảng users */
    UserRecord peer_user = {0};
    UserRepoResult u_res = user_repo_find_by_id(db, peer_user_id, &peer_user);
    password_wipe(peer_user.password_hash, sizeof(peer_user.password_hash));
    if (u_res == USER_REPO_NOT_FOUND) {
        return MESSAGE_SERVICE_NOT_FOUND;
    }
    if (u_res != USER_REPO_OK) {
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    /* 2. Kiểm tra phân quyền:
     * - Nếu đang là bạn bè -> cho phép.
     * - Nếu không phải bạn bè hiện tại (ví dụ đã unfriend), kiểm tra xem giữa hai bên có tin nhắn cũ hay không.
     *   Nếu có tin nhắn -> cho phép (bảo toàn lịch sử trò chuyện).
     *   Nếu không phải bạn bè và không có tin nhắn nào -> FORBIDDEN.
     */
    bool are_friends = false;
    FriendRepoResult f_res = friend_repo_are_friends(db, user_id, peer_user_id, &are_friends);
    if (f_res != FRIEND_REPO_OK) {
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    if (!are_friends) {
        DirectMessageRecord probe_msg = {0};
        size_t probe_count = 0;
        bool probe_more = false;
        MessageRepoResult p_res = message_repo_list_history(db, user_id, peer_user_id, 0, 1,
                                                            &probe_msg, &probe_count, &probe_more);
        if (p_res != MESSAGE_REPO_OK && p_res != MESSAGE_REPO_ERR_NOT_FOUND) {
            return MESSAGE_SERVICE_STORAGE_ERROR;
        }
        if (probe_count == 0) {
            return MESSAGE_SERVICE_FORBIDDEN;
        }
    }

    /* 3. Truy vấn danh sách lịch sử */
    MessageRepoResult m_res = message_repo_list_history(db, user_id, peer_user_id,
                                                        after_message_id, limit,
                                                        out_msgs, out_count, out_has_more);
    if (m_res != MESSAGE_REPO_OK) {
        return MESSAGE_SERVICE_STORAGE_ERROR;
    }

    return MESSAGE_SERVICE_OK;
}
