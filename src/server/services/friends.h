#ifndef TCP_CHAT_FRIENDS_H
#define TCP_CHAT_FRIENDS_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "server/db/db.h"
#include "server/core/session.h"
#include "server/repos/friend_repo.h"
#include "server/repos/user_repo.h"
#include "shared/limits.h"

typedef enum {
    FRIEND_SERVICE_OK = 0,
    FRIEND_SERVICE_INVALID_ARGUMENT,
    FRIEND_SERVICE_VALIDATION_ERROR,
    FRIEND_SERVICE_NOT_FOUND,
    FRIEND_SERVICE_FORBIDDEN,
    FRIEND_SERVICE_CONFLICT,
    FRIEND_SERVICE_SELF_RELATION,
    FRIEND_SERVICE_ALREADY_FRIENDS,
    FRIEND_SERVICE_PENDING_EXISTS,
    FRIEND_SERVICE_STORAGE_ERROR,
    FRIEND_SERVICE_INTERNAL_ERROR
} FriendServiceResult;

/* Chuyển enum sang chuỗi mô tả thân thiện */
const char *friend_service_result_to_string(FriendServiceResult result);

/* Nghiệp vụ gửi lời mời kết bạn (W04):
   - Kiểm tra định dạng username người nhận
   - Cấm tự mời chính mình (SELF_RELATION)
   - Tìm kiếm người nhận trong CSDL (NOT_FOUND nếu không tồn tại)
   - Kiểm tra hai người chưa là bạn bè (ALREADY_FRIENDS)
   - Kiểm tra chưa có lời mời pending theo cả 2 chiều (PENDING_EXISTS)
   - Mở transaction BEGIN IMMEDIATE, chèn friend_request pending, ghi audit log, commit
   - Trả về bản ghi FriendRequestRecord và UserRecord của người nhận */
FriendServiceResult friend_service_send_request(Database *db,
                                                int64_t actor_user_id,
                                                const char *actor_username,
                                                const char *recipient_username,
                                                const char *connection_id,
                                                int64_t now_ms,
                                                FriendRequestRecord *out_request,
                                                UserRecord *out_recipient);

/* Nghiệp vụ xem/khôi phục danh sách lời mời kết bạn pending (W04/M4.3):
   - actor_user_id: ID của người dùng gọi API
   - direction: FRIEND_REQUEST_DIR_INCOMING hoặc FRIEND_REQUEST_DIR_OUTGOING
   - after_id: ID của lời mời bắt đầu sau đó (dùng cho phân trang cursor, 0 nếu trang đầu)
   - limit: số lượng lời mời tối đa trong một trang (1..32)
   - out_requests: mảng chứa các bản ghi lời mời
   - out_count: số lượng lời mời thực tế trả về
   - out_has_more: trả về true nếu vẫn còn các trang tiếp theo */
FriendServiceResult friend_service_list_requests(Database *db,
                                                 int64_t actor_user_id,
                                                 FriendRequestDirection direction,
                                                 int64_t after_id,
                                                 size_t limit,
                                                 FriendRequestRecord *out_requests,
                                                 size_t *out_count,
                                                 bool *out_has_more);

/* Nghiệp vụ chấp nhận lời mời kết bạn (W05/M4.4):
   - actor_user_id: ID người gọi API (phải trùng với recipient_id của request)
   - friend_request_id: ID lời mời cần chấp nhận
   - connection_id: ID kết nối để ghi audit log
   - now_ms: thời điểm thực hiện (Unix milliseconds)
   - out_sender: trả về UserRecord của người gửi lời mời
   - out_recipient: trả về UserRecord của người nhận lời mời */
FriendServiceResult friend_service_accept_request(Database *db,
                                                  int64_t actor_user_id,
                                                  int64_t friend_request_id,
                                                  const char *connection_id,
                                                  int64_t now_ms,
                                                  UserRecord *out_sender,
                                                  UserRecord *out_recipient);

/* Từ chối lời mời kết bạn (friend.request.reject):
   - actor_user_id: ID người gọi API (phải trùng với recipient_id của request)
   - friend_request_id: ID lời mời cần từ chối
   - connection_id: ID kết nối để ghi audit log
   - now_ms: thời điểm thực hiện (Unix milliseconds)
   - out_sender_id: trả về ID của người gửi lời mời ban đầu (để phát event notification) */
FriendServiceResult friend_service_reject_request(Database *db,
                                                  int64_t actor_user_id,
                                                  int64_t friend_request_id,
                                                  const char *connection_id,
                                                  int64_t now_ms,
                                                  int64_t *out_sender_id);

typedef struct {
    int64_t user_id;
    char username[33];
    bool online;
} FriendItem;

/* Hủy quan hệ bạn bè (friend.remove):
   - actor_user_id: ID người gọi API
   - friend_user_id: ID người bạn cần hủy
   - connection_id: ID kết nối để ghi audit log
   - now_ms: thời điểm thực hiện (Unix milliseconds)
   - out_actor_user: trả về UserRecord của actor (để lấy username cho event friend.changed)
   - out_friend_user: trả về UserRecord của friend (để lấy username cho event friend.changed) */
FriendServiceResult friend_service_remove_friend(Database *db,
                                                 int64_t actor_user_id,
                                                 int64_t friend_user_id,
                                                 const char *connection_id,
                                                 int64_t now_ms,
                                                 UserRecord *out_actor_user,
                                                 UserRecord *out_friend_user);

/* Nghiệp vụ truy vấn danh sách bạn bè & presence (M4.7):
   - actor_user_id: ID của người dùng gọi API
   - session_mgr: SessionManager trong RAM để kiểm tra trạng thái online thời gian thực
   - after_id: ID bạn bè bắt đầu sau đó (0 nếu trang đầu)
   - limit: số lượng bạn bè tối đa trong 1 trang (1..32)
   - out_friends: mảng chứa các bản ghi FriendItem trả về
   - out_count: số lượng bạn bè thực tế trả về
   - out_has_more: true nếu còn trang tiếp theo */
FriendServiceResult friend_service_list_friends(Database *db,
                                                const SessionManager *session_mgr,
                                                int64_t actor_user_id,
                                                int64_t after_id,
                                                size_t limit,
                                                FriendItem *out_friends,
                                                size_t *out_count,
                                                bool *out_has_more);

#endif /* TCP_CHAT_FRIENDS_H */
