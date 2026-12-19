#ifndef TCP_CHAT_GROUP_REPO_H
#define TCP_CHAT_GROUP_REPO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "server/db/db.h"
#include "shared/limits.h"

typedef enum {
    GROUP_REPO_OK = 0,
    GROUP_REPO_ERR_INVALID_ARGUMENT,
    GROUP_REPO_ERR_NOT_FOUND,
    GROUP_REPO_ERR_ALREADY_MEMBER,
    GROUP_REPO_ERR_NOT_MEMBER,
    GROUP_REPO_ERR_FORBIDDEN,
    GROUP_REPO_ERR_CONFLICT,
    GROUP_REPO_ERR_GROUP_CLOSED,
    GROUP_REPO_ERR_LIMIT_EXCEEDED,
    GROUP_REPO_ERR_DB,
    GROUP_REPO_ERR_INTERNAL
} GroupRepoResult;

typedef enum {
    GROUP_VISIBILITY_PUBLIC = 0,
    GROUP_VISIBILITY_PRIVATE
} GroupVisibility;

typedef struct {
    int64_t group_id;
    char name[CHAT_GROUP_NAME_MAX_BYTES + 1];
    char visibility[16];
    int64_t owner_id;
    char owner_username[CHAT_USERNAME_MAX_LEN + 1];
    int64_t created_at;
    int64_t closed_at; /* 0 nếu nhóm đang mở (closed_at IS NULL) */
    bool is_closed;
    size_t member_count;
} ChatGroupRecord;

typedef struct {
    int64_t group_id;
    int64_t user_id;
    char username[CHAT_USERNAME_MAX_LEN + 1];
    int64_t joined_at;
    bool is_owner;
} GroupMemberRecord;

typedef struct {
    int64_t invitation_id;
    int64_t group_id;
    char group_name[CHAT_GROUP_NAME_MAX_BYTES + 1];
    int64_t inviter_id;
    char inviter_username[CHAT_USERNAME_MAX_LEN + 1];
    int64_t invitee_id;
    char invitee_username[CHAT_USERNAME_MAX_LEN + 1];
    char status[16]; /* "pending", "accepted", "rejected", "canceled" */
    int64_t created_at;
    int64_t resolved_at;
} GroupInvitationRecord;

/**
 * Kiểm tra tính hợp lệ của tên nhóm:
 * - Không NULL
 * - Độ dài từ CHAT_GROUP_NAME_MIN_BYTES (1) đến CHAT_GROUP_NAME_MAX_BYTES (128)
 */
bool group_repo_validate_name(const char *name);

/**
 * Kiểm tra tính hợp lệ của visibility:
 * - Phải là "public" hoặc "private"
 */
bool group_repo_validate_visibility(const char *visibility);

/**
 * Tạo một chat group mới:
 * 1. Mở transaction BEGIN IMMEDIATE.
 * 2. Kiểm tra owner_id tồn tại.
 * 3. INSERT vào bảng chat_groups.
 * 4. INSERT đồng thời owner_id vào group_members với joined_at = created_at.
 * 5. COMMIT transaction và điền thông tin nhóm vào out_group.
 */
GroupRepoResult group_repo_create_group(Database *db,
                                        const char *name,
                                        const char *visibility,
                                        int64_t owner_id,
                                        int64_t created_at,
                                        ChatGroupRecord *out_group);

/**
 * Tìm thông tin nhóm theo group_id (kèm username của owner).
 */
GroupRepoResult group_repo_find_by_id(Database *db,
                                      int64_t group_id,
                                      ChatGroupRecord *out_group);

/**
 * Kiểm tra một user có phải là thành viên của nhóm đang mở hay không.
 */
GroupRepoResult group_repo_is_member(Database *db,
                                     int64_t group_id,
                                     int64_t user_id,
                                     bool *out_is_member);

/**
 * Kiểm tra một user có nằm trong bảng group_members (kể cả khi nhóm đã đóng) hay không.
 */
GroupRepoResult group_repo_is_in_member_snapshot(Database *db,
                                                 int64_t group_id,
                                                 int64_t user_id,
                                                 bool *out_in_snapshot);

/**
 * Lấy danh sách lời mời đang pending của một nhóm (phục vụ thông báo hủy khi đóng nhóm).
 */
GroupRepoResult group_repo_list_pending_invitations_by_group(Database *db,
                                                             int64_t group_id,
                                                             GroupInvitationRecord *out_invs,
                                                             size_t max_invs,
                                                             size_t *out_count);

/**
 * Đếm số lượng thành viên hiện tại trong nhóm.
 */
GroupRepoResult group_repo_get_member_count(Database *db,
                                            int64_t group_id,
                                            size_t *out_count);

/**
 * Lấy danh sách thành viên của nhóm, phân trang theo user_id ASC.
 */
GroupRepoResult group_repo_list_members(Database *db,
                                        int64_t group_id,
                                        int64_t after_user_id,
                                        size_t limit,
                                        GroupMemberRecord *out_members,
                                        size_t *out_count,
                                        bool *out_has_more);

/**
 * Thêm một thành viên mới vào nhóm:
 * - Kiểm tra nhóm đang mở (closed_at IS NULL).
 * - Kiểm tra chưa phải là thành viên.
 * - Kiểm tra chưa vượt quá giới hạn CHAT_GROUP_MAX_MEMBERS (50).
 */
GroupRepoResult group_repo_add_member(Database *db,
                                      int64_t group_id,
                                      int64_t user_id,
                                      int64_t joined_at);

/**
 * Xóa một thành viên thường khỏi nhóm:
 * - Chỉ áp dụng khi nhóm đang mở.
 * - Cấm xóa owner qua hàm này (owner phải chuyển quyền hoặc close nhóm).
 */
GroupRepoResult group_repo_remove_member(Database *db,
                                         int64_t group_id,
                                         int64_t user_id);

/**
 * Chuyển quyền sở hữu nhóm cho một thành viên khác trong nhóm (atomic transaction):
 * - Kiểm tra current_owner_id đúng là owner hiện tại.
 * - new_owner_id phải là thành viên hiện tại của nhóm và khác current_owner_id.
 * - Cập nhật owner_id trong bảng chat_groups.
 */
GroupRepoResult group_repo_transfer_ownership(Database *db,
                                              int64_t group_id,
                                              int64_t current_owner_id,
                                              int64_t new_owner_id);

/**
 * Đóng nhóm logic (xóa nhóm khi owner rời nhóm mà không chuyển quyền):
 * - Cập nhật closed_at = ? trong bảng chat_groups.
 * - Hủy toàn bộ lời mời pending thành 'canceled' trong group_invitations.
 * - Giữ nguyên snapshot group_members để phục vụ truy vấn danh sách nhóm đã đóng.
 */
GroupRepoResult group_repo_close_group(Database *db,
                                       int64_t group_id,
                                       int64_t closed_at);

/**
 * Truy vấn danh sách các nhóm đang mở mà user là thành viên, phân trang theo group_id ASC.
 */
GroupRepoResult group_repo_list_user_groups(Database *db,
                                            int64_t user_id,
                                            int64_t after_group_id,
                                            size_t limit,
                                            ChatGroupRecord *out_groups,
                                            size_t *out_count,
                                            bool *out_has_more);

/**
 * Truy vấn danh sách các nhóm đã đóng mà user từng là thành viên, phân trang theo group_id ASC.
 */
GroupRepoResult group_repo_list_user_closed_groups(Database *db,
                                                   int64_t user_id,
                                                   int64_t after_group_id,
                                                   size_t limit,
                                                   ChatGroupRecord *out_groups,
                                                   size_t *out_count,
                                                   bool *out_has_more);

/**
 * Kiểm tra xem có lời mời pending cho invitee trong nhóm hay chưa.
 */
GroupRepoResult group_repo_has_pending_invitation(Database *db,
                                                  int64_t group_id,
                                                  int64_t invitee_id,
                                                  bool *out_has_pending);

/**
 * Tạo một lời mời vào nhóm mới:
 * - Kiểm tra nhóm đang mở.
 * - Kiểm tra invitee chưa là member và chưa có lời mời pending.
 * - Kiểm tra nhóm chưa đủ 50 member.
 */
GroupRepoResult group_repo_create_invitation(Database *db,
                                             int64_t group_id,
                                             int64_t inviter_id,
                                             int64_t invitee_id,
                                             int64_t created_at,
                                             GroupInvitationRecord *out_inv);

/**
 * Tra cứu lời mời theo invitation_id (kèm tên nhóm và username hai bên).
 */
GroupRepoResult group_repo_find_invitation_by_id(Database *db,
                                                 int64_t invitation_id,
                                                 GroupInvitationRecord *out_inv);

/**
 * Lấy danh sách lời mời đang pending gửi tới user, phân trang theo invitation_id ASC.
 */
GroupRepoResult group_repo_list_pending_invitations_for_user(Database *db,
                                                             int64_t user_id,
                                                             int64_t after_invitation_id,
                                                             size_t limit,
                                                             GroupInvitationRecord *out_invs,
                                                             size_t *out_count,
                                                             bool *out_has_more);

/**
 * Chấp nhận lời mời vào nhóm (atomic transaction):
 * - Kiểm tra invitation đang pending và invitee_id khớp.
 * - Kiểm tra nhóm đang mở và số lượng thành viên < 50.
 * - Cập nhật status = 'accepted', resolved_at.
 * - Thêm invitee vào group_members.
 * - Trả về thông tin nhóm sau khi tham gia trong out_group.
 */
GroupRepoResult group_repo_accept_invitation(Database *db,
                                             int64_t invitation_id,
                                             int64_t invitee_id,
                                             int64_t resolved_at,
                                             ChatGroupRecord *out_group);

/**
 * Từ chối lời mời vào nhóm:
 * - Kiểm tra invitation đang pending và invitee_id khớp.
 * - Cập nhật status = 'rejected', resolved_at.
 * - Trả về group_id tương ứng trong out_group_id.
 */
GroupRepoResult group_repo_reject_invitation(Database *db,
                                             int64_t invitation_id,
                                             int64_t invitee_id,
                                             int64_t resolved_at,
                                             int64_t *out_group_id);

#endif /* TCP_CHAT_GROUP_REPO_H */
