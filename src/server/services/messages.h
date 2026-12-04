#ifndef TCP_CHAT_MESSAGES_H
#define TCP_CHAT_MESSAGES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "server/db/db.h"
#include "server/core/session.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "shared/limits.h"
#include "shared/protocol.h"

typedef enum {
    MESSAGE_SERVICE_OK = 0,
    MESSAGE_SERVICE_IDEMPOTENT_HIT,           /* Đã tồn tại tin cùng sender + client_msg_id và đúng recipient + body */
    MESSAGE_SERVICE_INVALID_ARGUMENT,         /* Tham số NULL hoặc sai định dạng */
    MESSAGE_SERVICE_VALIDATION_ERROR,         /* client_msg_id hoặc body không đúng định dạng */
    MESSAGE_SERVICE_SELF_SEND,                /* Tự gửi tin nhắn cho chính mình */
    MESSAGE_SERVICE_NOT_FOUND,                /* Không tìm thấy recipient_id trong bảng users */
    MESSAGE_SERVICE_FORBIDDEN,                /* Chưa là bạn bè (khi gửi mới) */
    MESSAGE_SERVICE_IDEMPOTENCY_CONFLICT,     /* Cùng client_msg_id nhưng khác recipient hoặc body */
    MESSAGE_SERVICE_STORAGE_ERROR,            /* Lỗi CSDL */
    MESSAGE_SERVICE_INTERNAL_ERROR            /* Lỗi hệ thống khác */
} MessageServiceResult;

/* Chuyển enum MessageServiceResult sang chuỗi mô tả thân thiện */
const char *message_service_result_to_string(MessageServiceResult result);

/**
 * Nghiệp vụ gửi tin nhắn trực tiếp cá nhân (direct.send):
 * 1. Kiểm tra đầu vào:
 *    - sender_id > 0, recipient_id > 0
 *    - sender_id != recipient_id (từ chối MESSAGE_SERVICE_SELF_SEND)
 *    - client_msg_id: 32 hex lowercase (từ chối MESSAGE_SERVICE_VALIDATION_ERROR)
 *    - body: 1..4096 bytes (từ chối MESSAGE_SERVICE_VALIDATION_ERROR)
 * 2. Mở transaction BEGIN IMMEDIATE để đảm bảo tính nguyên tử giữa message_repo và audit log.
 * 3. Kiểm tra recipient_id có tồn tại trong bảng users:
 *    - Nếu không tồn tại -> ROLLBACK, ghi audit log failure (error: NOT_FOUND), trả về MESSAGE_SERVICE_NOT_FOUND.
 * 4. Gọi message_repo_insert_direct:
 *    - Nếu MESSAGE_REPO_IDEMPOTENT_HIT:
 *      Ghi audit log (outcome: success, action: "message.send.idempotent_retry"), COMMIT, trả về MESSAGE_SERVICE_IDEMPOTENT_HIT.
 *    - Nếu MESSAGE_REPO_ERR_IDEMPOTENCY_CONFLICT:
 *      ROLLBACK, ghi audit log failure (error: IDEMPOTENCY_CONFLICT), trả về MESSAGE_SERVICE_IDEMPOTENCY_CONFLICT.
 *    - Nếu MESSAGE_REPO_ERR_FORBIDDEN:
 *      ROLLBACK, ghi audit log failure (error: FORBIDDEN), trả về MESSAGE_SERVICE_FORBIDDEN.
 *    - Nếu MESSAGE_REPO_OK:
 *      Ghi audit log (outcome: success, action: "message.send", target_type: "message", target_id: message_id),
 *      COMMIT transaction, trả về MESSAGE_SERVICE_OK.
 */
MessageServiceResult message_service_send_direct(Database *db,
                                                 int64_t sender_id,
                                                 const char *sender_username,
                                                 int64_t recipient_id,
                                                 const char *client_msg_id,
                                                 const char *body,
                                                 const char *connection_id,
                                                 int64_t now_ms,
                                                 DirectMessageRecord *out_msg);

typedef ProtocolAckItem MessageAckItem;

/**
 * Nghiệp vụ xác nhận đã nhận tin nhắn (delivery.ack):
 * 1. Kiểm tra đầu vào:
 *    - recipient_id > 0
 *    - count trong khoảng 1..32 (CHAT_DELIVERY_ACK_MAX_ITEMS)
 *    - Mọi item phải có scope hợp lệ ("direct" hoặc "group") và message_id > 0
 *    - Các phần tử trong cùng batch phải khác nhau (không trùng cặp scope và message_id)
 * 2. Mở transaction BEGIN IMMEDIATE để đảm bảo tính nguyên tử cho toàn bộ batch.
 * 3. Duyệt từng phần tử trong batch:
 *    - Gọi message_repo_mark_delivered(...) với scope "direct", hoặc message_repo_mark_group_delivered(...) với scope "group"
 *    - Nếu MESSAGE_REPO_ERR_NOT_FOUND: ROLLBACK, ghi audit log failure, trả về MESSAGE_SERVICE_NOT_FOUND.
 *    - Nếu MESSAGE_REPO_ERR_FORBIDDEN: ROLLBACK, ghi audit log failure, trả về MESSAGE_SERVICE_FORBIDDEN.
 *    - Nếu lỗi khác: ROLLBACK, trả về MESSAGE_SERVICE_STORAGE_ERROR.
 *    - Nếu MESSAGE_REPO_OK: sao chép vào out_acked.
 * 4. Commit transaction, ghi audit log success và trả về MESSAGE_SERVICE_OK.
 */
MessageServiceResult message_service_ack_delivery(Database *db,
                                                  int64_t recipient_id,
                                                  const MessageAckItem *items,
                                                  size_t count,
                                                  const char *connection_id,
                                                  int64_t now_ms,
                                                  MessageAckItem *out_acked,
                                                  size_t *out_count);

/**
 * Nghiệp vụ truy vấn lịch sử tin nhắn trực tiếp hai chiều (direct.history):
 * 1. Kiểm tra đầu vào:
 *    - user_id > 0, peer_user_id > 0
 *    - user_id != peer_user_id (từ chối MESSAGE_SERVICE_SELF_SEND)
 *    - after_message_id >= 0
 *    - limit: 1..32
 * 2. Kiểm tra peer_user_id tồn tại trong bảng users:
 *    - Nếu không tồn tại -> trả về MESSAGE_SERVICE_NOT_FOUND.
 * 3. Kiểm tra phân quyền:
 *    - Kiểm tra có đang là bạn bè hay không (friend_repo_are_friends).
 *    - Nếu đang là bạn bè -> được phép xem lịch sử.
 *    - Nếu không phải bạn bè hiện tại (ví dụ đã unfriend), kiểm tra xem giữa hai bên có tin nhắn cũ hay không.
 *      Nếu có ít nhất 1 tin nhắn cũ -> được phép xem lịch sử cũ (bảo toàn lịch sử theo spec Q07 / Q08 / T35).
 *      Nếu không phải bạn bè và không có tin nhắn nào -> trả về MESSAGE_SERVICE_FORBIDDEN (chống người lạ).
 * 4. Gọi message_repo_list_history để lấy danh sách tin nhắn hai chiều sắp xếp theo message_id tăng dần.
 */
MessageServiceResult message_service_list_history(Database *db,
                                                 int64_t user_id,
                                                 int64_t peer_user_id,
                                                 int64_t after_message_id,
                                                 size_t limit,
                                                 DirectMessageRecord *out_msgs,
                                                 size_t *out_count,
                                                 bool *out_has_more);

#endif /* TCP_CHAT_MESSAGES_H */
