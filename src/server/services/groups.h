#ifndef TCP_CHAT_GROUPS_H
#define TCP_CHAT_GROUPS_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "server/db/db.h"
#include "server/repos/group_repo.h"
#include "server/repos/message_repo.h"
#include "server/repos/user_repo.h"
#include "shared/limits.h"

typedef enum {
    GROUP_SERVICE_OK = 0,
    GROUP_SERVICE_IDEMPOTENT_HIT,
    GROUP_SERVICE_IDEMPOTENCY_CONFLICT,
    GROUP_SERVICE_INVALID_ARGUMENT,
    GROUP_SERVICE_VALIDATION_ERROR,
    GROUP_SERVICE_NOT_FOUND,
    GROUP_SERVICE_FORBIDDEN,
    GROUP_SERVICE_CONFLICT,
    GROUP_SERVICE_GROUP_CLOSED,
    GROUP_SERVICE_LIMIT_EXCEEDED,
    GROUP_SERVICE_STORAGE_ERROR,
    GROUP_SERVICE_INTERNAL_ERROR
} GroupServiceResult;

/* Chuyển enum sang chuỗi mô tả thân thiện */
const char *group_service_result_to_string(GroupServiceResult result);

/* Nghiệp vụ tạo nhóm mới (W09):
   - actor_user_id: ID người tạo (sẽ là owner và member đầu tiên)
   - name: tên nhóm (1..128 byte)
   - visibility: "public" hoặc "private"
   - out_group: trả về thông tin nhóm vừa tạo (member_count = 1) */
GroupServiceResult group_service_create_group(Database *db,
                                              int64_t actor_user_id,
                                              const char *name,
                                              const char *visibility,
                                              const char *connection_id,
                                              int64_t now_ms,
                                              ChatGroupRecord *out_group);

/* Nghiệp vụ truy vấn danh sách nhóm đang tham gia (group.list):
   - Chỉ trả về các nhóm chưa đóng (closed_at IS NULL) */
GroupServiceResult group_service_list_groups(Database *db,
                                             int64_t actor_user_id,
                                             int64_t after_group_id,
                                             size_t limit,
                                             ChatGroupRecord *out_groups,
                                             size_t *out_count,
                                             bool *out_has_more);

/* Nghiệp vụ truy vấn danh sách nhóm đã đóng mà actor từng tham gia (group.closed.list) */
GroupServiceResult group_service_list_closed_groups(Database *db,
                                                    int64_t actor_user_id,
                                                    int64_t after_group_id,
                                                    size_t limit,
                                                    ChatGroupRecord *out_groups,
                                                    size_t *out_count,
                                                    bool *out_has_more);

/* Nghiệp vụ xem danh sách thành viên nhóm (group.members):
   - Yêu cầu nhóm đang mở và actor là member hiện tại */
GroupServiceResult group_service_list_members(Database *db,
                                              int64_t actor_user_id,
                                              int64_t group_id,
                                              int64_t after_user_id,
                                              size_t limit,
                                              GroupMemberRecord *out_members,
                                              size_t *out_count,
                                              bool *out_has_more);

/* Nghiệp vụ gửi lời mời vào nhóm (group.invite.send / W10):
   - Public: mọi user login đều có thể mời
   - Private: chỉ owner mới có quyền mời
   - Đích phải khác actor, tồn tại, chưa là member, chưa có pending, nhóm chưa đủ 50 */
GroupServiceResult group_service_send_invitation(Database *db,
                                                 int64_t actor_user_id,
                                                 int64_t group_id,
                                                 const char *recipient_username,
                                                 const char *connection_id,
                                                 int64_t now_ms,
                                                 GroupInvitationRecord *out_invitation,
                                                 UserRecord *out_recipient_user);

/* Nghiệp vụ truy vấn danh sách lời mời pending gửi đến actor (group.invite.list) */
GroupServiceResult group_service_list_pending_invitations(Database *db,
                                                          int64_t actor_user_id,
                                                          int64_t after_invitation_id,
                                                          size_t limit,
                                                          GroupInvitationRecord *out_invitations,
                                                          size_t *out_count,
                                                          bool *out_has_more);

/* Nghiệp vụ chấp nhận lời mời vào nhóm (group.invite.accept / W10):
   - actor phải đúng invitee, invitation status pending, nhóm mở, member < 50
   - Atomic update status='accepted' và insert group_members */
GroupServiceResult group_service_accept_invitation(Database *db,
                                                   int64_t actor_user_id,
                                                   int64_t invitation_id,
                                                   const char *connection_id,
                                                   int64_t now_ms,
                                                   ChatGroupRecord *out_group,
                                                   GroupInvitationRecord *out_invitation,
                                                   size_t *out_member_count);

/* Nghiệp vụ từ chối lời mời vào nhóm (group.invite.reject / W10):
   - actor phải đúng invitee, invitation status pending
   - Atomic update status='rejected' */
GroupServiceResult group_service_reject_invitation(Database *db,
                                                   int64_t actor_user_id,
                                                   int64_t invitation_id,
                                                   const char *connection_id,
                                                   int64_t now_ms,
                                                   GroupInvitationRecord *out_invitation);

/* Nghiệp vụ xóa thành viên (group.member.remove / W13):
   - actor phải là owner, group mở, đích là member khác
   - out_removed_user: thông tin user bị xóa
   - out_new_member_count: số lượng thành viên còn lại */
GroupServiceResult group_service_remove_member(Database *db,
                                               int64_t actor_user_id,
                                               int64_t group_id,
                                               int64_t member_user_id,
                                               const char *connection_id,
                                               int64_t now_ms,
                                               UserRecord *out_removed_user,
                                               size_t *out_new_member_count);

/* Nghiệp vụ chuyển quyền chủ nhóm (group.owner.transfer / W17):
   - actor phải là owner, group mở, đích là member khác actor
   - update owner_id, actor trở thành member thường */
GroupServiceResult group_service_transfer_ownership(Database *db,
                                                    int64_t actor_user_id,
                                                    int64_t group_id,
                                                    int64_t new_owner_user_id,
                                                    const char *connection_id,
                                                    int64_t now_ms,
                                                    ChatGroupRecord *out_group);

/* Nghiệp vụ rời nhóm (group.leave / W12):
   - actor phải là member, group mở
   - Nếu actor là regular member: xóa khỏi group_members, *out_closed = false
   - Nếu actor là owner: đóng nhóm (closed_at = now_ms), hủy pending invites, *out_closed = true
   - out_snapshot_members: danh sách thành viên trong nhóm lúc rời/đóng (tối đa 50) */
GroupServiceResult group_service_leave(Database *db,
                                       int64_t actor_user_id,
                                       int64_t group_id,
                                       const char *connection_id,
                                       int64_t now_ms,
                                       bool *out_closed,
                                       ChatGroupRecord *out_group,
                                       GroupMemberRecord *out_snapshot_members,
                                       size_t *out_snapshot_count,
                                       size_t *out_new_member_count);

GroupServiceResult group_service_leave_ex(Database *db,
                                          int64_t actor_user_id,
                                          int64_t group_id,
                                          const char *connection_id,
                                          int64_t now_ms,
                                          bool *out_closed,
                                          ChatGroupRecord *out_group,
                                          GroupMemberRecord *out_snapshot_members,
                                          size_t *out_snapshot_count,
                                          size_t *out_new_member_count,
                                          GroupInvitationRecord *out_canceled_invites,
                                          size_t max_canceled_invites,
                                          size_t *out_canceled_count);

/* Nghiệp vụ gửi tin nhắn vào nhóm (group.send / W11):
   - actor_user_id: ID người gửi (phải là member của nhóm)
   - group_id: ID của nhóm (nhóm phải đang mở)
   - client_msg_id: Hex32
   - body: 1..4096 byte
   - out_msg: bản ghi GroupMessageRecord được điền sau commit
   - out_recipient_ids: mảng nhận danh sách user_id của các recipient (để server push online)
   - max_recipients: kích thước tối đa của out_recipient_ids (thường là 64 hoặc 50)
   - out_recipient_count: số lượng recipient được tạo receipt */
GroupServiceResult group_service_send_message(Database *db,
                                              int64_t actor_user_id,
                                              int64_t group_id,
                                              const char *client_msg_id,
                                              const char *body,
                                              const char *connection_id,
                                              int64_t now_ms,
                                              GroupMessageRecord *out_msg,
                                              int64_t *out_recipient_ids,
                                              size_t max_recipients,
                                              size_t *out_recipient_count);

#endif /* TCP_CHAT_GROUPS_H */
