#ifndef TCP_CHAT_MESSAGE_REPO_H
#define TCP_CHAT_MESSAGE_REPO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "server/db/db.h"
#include "shared/limits.h"

typedef enum {
    MESSAGE_REPO_OK = 0,
    MESSAGE_REPO_IDEMPOTENT_HIT,           /* Đã tồn tại tin cùng (sender_id, client_msg_id) với đúng recipient/group và body */
    MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT,  /* Trùng (sender_id, client_msg_id) nhưng khác recipient/group hoặc khác body */
    MESSAGE_REPO_ERR_NOT_FOUND,             /* Không tìm thấy message_id hoặc group_id */
    MESSAGE_REPO_ERR_FORBIDDEN,             /* Không phải bạn bè khi gửi mới, không phải member của nhóm, hoặc không phải recipient khi ACK */
    MESSAGE_REPO_ERR_GROUP_CLOSED,          /* Nhóm đã bị đóng/xóa logic */
    MESSAGE_REPO_ERR_SELF_SEND,             /* sender_id == recipient_id */
    MESSAGE_REPO_ERR_INVALID_ARGUMENT,      /* Tham số NULL hoặc sai định dạng */
    MESSAGE_REPO_ERR_DB                     /* Lỗi SQLite nội bộ */
} MessageRepoResult;

typedef struct {
    int64_t message_id;
    int64_t sender_id;
    char sender_username[CHAT_USERNAME_MAX_LEN + 1];
    int64_t recipient_id;
    char recipient_username[CHAT_USERNAME_MAX_LEN + 1];
    char client_msg_id[CHAT_CLIENT_MSG_ID_HEX_LEN + 1];
    char body[CHAT_MESSAGE_BODY_MAX_BYTES + 1];
    int64_t created_at;
    int64_t delivered_at;
    bool is_delivered;
} DirectMessageRecord;

typedef struct {
    int64_t message_id;
    int64_t group_id;
    char group_name[CHAT_GROUP_NAME_MAX_BYTES + 1];
    int64_t sender_id;
    char sender_username[CHAT_USERNAME_MAX_LEN + 1];
    char client_msg_id[CHAT_CLIENT_MSG_ID_HEX_LEN + 1];
    char body[CHAT_MESSAGE_BODY_MAX_BYTES + 1];
    int64_t created_at;
} GroupMessageRecord;

/**
 * Kiểm tra client_msg_id có đúng định dạng hex 32 ký tự lowercase hay không.
 */
bool message_repo_validate_client_msg_id(const char *client_msg_id);

/**
 * Kiểm tra nội dung tin nhắn (body): độ dài trong khoảng 1..4096 bytes.
 */
bool message_repo_validate_body(const char *body, size_t *out_len);

/**
 * Chèn một tin nhắn trực tiếp mới với cơ chế idempotency bảo vệ:
 * 1. Nếu (sender_id, client_msg_id) đã tồn tại:
 *    - Nếu recipient_id và body khớp 100%: trả về MESSAGE_REPO_IDEMPOTENT_HIT, sao chép bản ghi cũ vào out_msg.
 *    - Nếu khác recipient_id hoặc khác body: trả về MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT.
 * 2. Nếu (sender_id, client_msg_id) chưa tồn tại:
 *    - Kiểm tra sender_id và recipient_id có đang là bạn bè hay không (qua friendships).
 *    - Nếu không phải bạn bè: trả về MESSAGE_REPO_ERR_FORBIDDEN.
 *    - Chèn tin mới vào CSDL, trả về MESSAGE_REPO_OK và điền thông tin vào out_msg.
 */
MessageRepoResult message_repo_insert_direct(Database *db,
                                            int64_t sender_id,
                                            int64_t recipient_id,
                                            const char *client_msg_id,
                                            const char *body,
                                            int64_t created_at,
                                            DirectMessageRecord *out_msg);

/**
 * Tìm tin nhắn trực tiếp theo message_id.
 */
MessageRepoResult message_repo_find_by_id(Database *db,
                                         int64_t message_id,
                                         DirectMessageRecord *out_msg);

/**
 * Tìm tin nhắn trực tiếp theo (sender_id, client_msg_id).
 */
MessageRepoResult message_repo_find_by_client_msg_id(Database *db,
                                                     int64_t sender_id,
                                                     const char *client_msg_id,
                                                     DirectMessageRecord *out_msg);

/**
 * Cập nhật trạng thái đã nhận tin (delivery ACK):
 * - Nếu message_id không tồn tại: trả về MESSAGE_REPO_ERR_NOT_FOUND.
 * - Nếu recipient_id không khớp với recipient trong tin nhắn: trả về MESSAGE_REPO_ERR_FORBIDDEN.
 * - Nếu tin nhắn đã có delivered_at (đã ACK trước đó): giữ nguyên giá trị cũ, trả về MESSAGE_REPO_OK.
 * - Nếu tin nhắn chưa ACK: cập nhật delivered_at = delivered_at, trả về MESSAGE_REPO_OK.
 */
MessageRepoResult message_repo_mark_delivered(Database *db,
                                             int64_t message_id,
                                             int64_t recipient_id,
                                             int64_t delivered_at);

/**
 * Truy vấn danh sách tin nhắn pending (chưa được ACK) của một recipient_id.
 * Sắp xếp theo message_id tăng dần.
 */
MessageRepoResult message_repo_list_pending_for_recipient(Database *db,
                                                         int64_t recipient_id,
                                                         size_t limit,
                                                         DirectMessageRecord *out_msgs,
                                                         size_t *out_count);

/**
 * Truy vấn danh sách tin nhắn pending (chưa được ACK) của một recipient_id với con trỏ after_message_id.
 * Sắp xếp theo message_id tăng dần.
 */
MessageRepoResult message_repo_list_pending_after(Database *db,
                                                  int64_t recipient_id,
                                                  int64_t after_message_id,
                                                  size_t limit,
                                                  DirectMessageRecord *out_msgs,
                                                  size_t *out_count);

/**
 * Truy vấn lịch sử tin nhắn hai chiều giữa hai người dùng (u1 và u2), có phân trang con trỏ after_message_id.
 * Sắp xếp theo message_id tăng dần.
 */
MessageRepoResult message_repo_list_history(Database *db,
                                           int64_t u1,
                                           int64_t u2,
                                           int64_t after_message_id,
                                           size_t limit,
                                           DirectMessageRecord *out_msgs,
                                           size_t *out_count,
                                           bool *out_has_more);

/**
 * Chèn một tin nhắn nhóm mới với cơ chế idempotency và snapshot recipients bảo vệ:
 * 1. Nếu (sender_id, client_msg_id) đã tồn tại trong group_messages:
 *    - Nếu group_id và body khớp 100%: trả về MESSAGE_REPO_IDEMPOTENT_HIT, out_recipient_count = 0.
 *    - Nếu khác group_id hoặc khác body: trả về MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT.
 * 2. Nếu (sender_id, client_msg_id) chưa tồn tại:
 *    - Kiểm tra group_id tồn tại trong chat_groups (MESSAGE_REPO_ERR_NOT_FOUND nếu không có).
 *    - Kiểm tra nhóm đang mở (closed_at IS NULL). Nếu đã đóng: trả về MESSAGE_REPO_ERR_GROUP_CLOSED.
 *    - Kiểm tra sender_id có đang là member trong group_members hay không (MESSAGE_REPO_ERR_FORBIDDEN nếu không).
 *    - Chèn tin mới vào group_messages.
 *    - Snapshot tất cả thành viên trong group_members trừ sender_id vào group_message_recipients với delivered_at = NULL.
 *    - Thu thập danh sách user_id của các recipient vào out_recipient_ids để phục vụ push event online.
 *    - Trả về MESSAGE_REPO_OK và điền thông tin vào out_msg.
 */
MessageRepoResult message_repo_insert_group(Database *db,
                                            int64_t group_id,
                                            int64_t sender_id,
                                            const char *client_msg_id,
                                            const char *body,
                                            int64_t created_at,
                                            GroupMessageRecord *out_msg,
                                            int64_t *out_recipient_ids,
                                            size_t max_recipients,
                                            size_t *out_recipient_count);

/**
 * Tìm tin nhắn nhóm theo message_id.
 */
MessageRepoResult message_repo_find_group_by_id(Database *db,
                                                int64_t message_id,
                                                GroupMessageRecord *out_msg);

/**
 * Tìm tin nhắn nhóm theo (sender_id, client_msg_id).
 */
MessageRepoResult message_repo_find_group_by_client_msg_id(Database *db,
                                                           int64_t sender_id,
                                                           const char *client_msg_id,
                                                           GroupMessageRecord *out_msg);

/**
 * Cập nhật trạng thái đã nhận tin nhóm (delivery ACK scope group):
 * - Nếu message_id không tồn tại trong group_messages: trả về MESSAGE_REPO_ERR_NOT_FOUND.
 * - Nếu recipient_id không có trong group_message_recipients: trả về MESSAGE_REPO_ERR_FORBIDDEN.
 * - Nếu tin nhắn đã có delivered_at (đã ACK trước đó): giữ nguyên giá trị cũ, trả về MESSAGE_REPO_OK.
 * - Nếu tin nhắn chưa ACK: cập nhật delivered_at = delivered_at, trả về MESSAGE_REPO_OK.
 */
MessageRepoResult message_repo_mark_group_delivered(Database *db,
                                                    int64_t message_id,
                                                    int64_t recipient_id,
                                                    int64_t delivered_at);

/**
 * Truy vấn danh sách tin nhắn nhóm pending (chưa được ACK) của một recipient_id với con trỏ after_message_id.
 * Sắp xếp theo message_id tăng dần.
 */
MessageRepoResult message_repo_list_pending_group_after(Database *db,
                                                        int64_t recipient_id,
                                                        int64_t after_message_id,
                                                        size_t limit,
                                                        GroupMessageRecord *out_msgs,
                                                        size_t *out_count);

/**
 * Chuyển mã kết quả MessageRepoResult sang chuỗi thông điệp mô tả.
 */
const char *message_repo_result_to_string(MessageRepoResult result);

#endif /* TCP_CHAT_MESSAGE_REPO_H */
