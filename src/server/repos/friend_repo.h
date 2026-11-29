#ifndef TCP_CHAT_FRIEND_REPO_H
#define TCP_CHAT_FRIEND_REPO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "server/db/db.h"

typedef enum {
    FRIEND_REPO_OK = 0,
    FRIEND_REPO_ERR_INVALID_ARGUMENT,
    FRIEND_REPO_ERR_NOT_FOUND,
    FRIEND_REPO_ERR_SELF_RELATION,
    FRIEND_REPO_ERR_ALREADY_EXISTS,
    FRIEND_REPO_ERR_PENDING_EXISTS,
    FRIEND_REPO_ERR_DB
} FriendRepoResult;

typedef enum {
    FRIEND_REQUEST_STATUS_PENDING = 0,
    FRIEND_REQUEST_STATUS_ACCEPTED,
    FRIEND_REQUEST_STATUS_REJECTED
} FriendRequestStatus;

typedef enum {
    FRIEND_REQUEST_DIR_INCOMING = 0,
    FRIEND_REQUEST_DIR_OUTGOING
} FriendRequestDirection;

typedef struct {
    int64_t friend_request_id;
    int64_t sender_id;
    char sender_username[33];
    int64_t recipient_id;
    char recipient_username[33];
    int64_t user_low_id;
    int64_t user_high_id;
    FriendRequestStatus status;
    int64_t created_at;
    int64_t resolved_at;
    bool has_resolved_at;
} FriendRequestRecord;

typedef struct {
    int64_t friend_user_id;
    char username[33];
    int64_t created_at;
} FriendRecord;

/**
 * Chuẩn hóa cặp user (u1, u2) thành canonical pair (user_low_id, user_high_id).
 * Trả về false nếu u1 == u2 hoặc có id <= 0.
 */
bool friend_repo_canonical_pair(int64_t u1, int64_t u2, int64_t *out_low, int64_t *out_high);

/**
 * Kiểm tra xem hai người dùng đã là bạn bè hay chưa (tra cứu bảng friendships).
 */
FriendRepoResult friend_repo_are_friends(Database *db, int64_t u1, int64_t u2, bool *out_are_friends);

/**
 * Tạo một lời mời kết bạn mới ở trạng thái 'pending'.
 * Trả về FRIEND_REPO_ERR_SELF_RELATION nếu u1 == u2.
 * Trả về FRIEND_REPO_ERR_ALREADY_EXISTS nếu hai người đã là bạn bè.
 * Trả về FRIEND_REPO_ERR_PENDING_EXISTS nếu đã có lời mời pending giữa hai người (bất kể chiều).
 */
FriendRepoResult friend_repo_create_request(Database *db,
                                           int64_t sender_id,
                                           int64_t recipient_id,
                                           int64_t created_at,
                                           int64_t *out_request_id);

/**
 * Tìm kiếm lời mời kết bạn theo friend_request_id.
 */
FriendRepoResult friend_repo_find_request_by_id(Database *db,
                                               int64_t request_id,
                                               FriendRequestRecord *out_req);

/**
 * Tìm lời mời kết bạn đang 'pending' giữa 2 người dùng (bất kể ai là sender/recipient).
 */
FriendRepoResult friend_repo_find_pending_pair(Database *db,
                                              int64_t u1,
                                              int64_t u2,
                                              FriendRequestRecord *out_req);

/**
 * Cập nhật trạng thái lời mời từ 'pending' sang 'accepted' hoặc 'rejected'.
 */
FriendRepoResult friend_repo_resolve_request(Database *db,
                                            int64_t request_id,
                                            FriendRequestStatus new_status,
                                            int64_t resolved_at);

/**
 * Tạo mối quan hệ bạn bè trong bảng friendships (chuẩn hóa canonical pair).
 */
FriendRepoResult friend_repo_create_friendship(Database *db,
                                              int64_t u1,
                                              int64_t u2,
                                              int64_t created_at);

/**
 * Hủy quan hệ bạn bè trong bảng friendships.
 */
FriendRepoResult friend_repo_remove_friendship(Database *db,
                                              int64_t u1,
                                              int64_t u2);

/**
 * Truy vấn danh sách bạn bè của user_id (Union hai nhánh low/high), có phân trang.
 * Sắp xếp tăng dần theo friend_user_id.
 */
FriendRepoResult friend_repo_list_friends(Database *db,
                                         int64_t user_id,
                                         int64_t after_friend_id,
                                         size_t limit,
                                         FriendRecord *out_friends,
                                         size_t *out_count,
                                         bool *out_has_more);

/**
 * Truy vấn danh sách lời mời kết bạn pending (incoming hoặc outgoing), có phân trang.
 * Sắp xếp tăng dần theo friend_request_id.
 */
FriendRepoResult friend_repo_list_requests(Database *db,
                                          int64_t user_id,
                                          FriendRequestDirection dir,
                                          int64_t after_request_id,
                                          size_t limit,
                                          FriendRequestRecord *out_reqs,
                                          size_t *out_count,
                                          bool *out_has_more);

/**
 * Chuyển enum FriendRequestStatus sang chuỗi database.
 */
const char *friend_request_status_to_string(FriendRequestStatus status);
bool friend_request_status_from_string(const char *str, FriendRequestStatus *out_status);

/**
 * Mô tả kết quả FriendRepoResult thành chuỗi thân thiện.
 */
const char *friend_repo_result_to_string(FriendRepoResult result);

#endif /* TCP_CHAT_FRIEND_REPO_H */
