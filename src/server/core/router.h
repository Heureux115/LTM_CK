#ifndef TCP_CHAT_ROUTER_H
#define TCP_CHAT_ROUTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "server/core/delivery.h"
#include "server/core/rate_limit.h"
#include "server/core/request_cache.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "shared/buffer.h"

typedef enum {
    ROUTER_OK = 0,
    ROUTER_CLOSE_AFTER_FLUSH,
    ROUTER_OUTPUT_FULL,
    ROUTER_INTERNAL_ERROR
} RouterResult;

/* Con trỏ hàm điều phối server push event tới connection của người nhận online */
typedef bool (*RouterNotificationFn)(void *user_data, int64_t recipient_user_id, const ByteBuffer *frame_buf);

/* Con trỏ hàm điều phối live message event có gắn theo dõi DeliveryTracker & high-water */
typedef bool (*RouterMessageDeliveryFn)(void *user_data,
                                        int64_t recipient_user_id,
                                        int64_t message_id,
                                        const char *scope,
                                        const ByteBuffer *frame_buf);

/* Đăng ký notification dispatcher toàn server */
void router_set_notification_dispatcher(RouterNotificationFn fn, void *user_data);

/* Đăng ký live message delivery dispatcher (nếu NULL sẽ fallback về notification dispatcher) */
void router_set_message_delivery_dispatcher(RouterMessageDeliveryFn fn, void *user_data);

/* Gắn bộ giới hạn tốc độ RateLimiter toàn server (NULL để tắt trong các bài test đơn vị riêng lẻ) */
void router_set_rate_limiter(RateLimiter *limiter);

/* Thông báo kết nối đã đóng để dọn trạng thái rate-limit theo connection_id */
void router_notify_connection_closed(const char *connection_id);

/* Phát sự kiện presence.changed (server push) tới tất cả bạn bè đang online */
void router_broadcast_presence(Database *db, const SessionManager *session_mgr,
                               int64_t user_id, bool online, const char *reason, int64_t now_ms);

/* Phiên bản đầy đủ của router nhận thêm DeliveryTracker của connection và địa chỉ IP peer */
RouterResult router_handle_frame_ex(const unsigned char *body, size_t length,
                                    ByteBuffer *output,
                                    RequestCache *cache,
                                    uint64_t *high_water_request_id,
                                    Database *db,
                                    SessionManager *session_mgr,
                                    const char *connection_id,
                                    uint64_t connection_generation,
                                    DeliveryTracker *delivery_tracker,
                                    const char *peer_ip);

/* Nhận body frame, kiểm tra replay cache / high_water, router nghiệp vụ (ping, close, auth.register...),
   kiểm tra Authentication Gate (A, U, B), trả response/error; lỗi envelope nghiêm trọng cần flush rồi đóng. */
RouterResult router_handle_frame(const unsigned char *body, size_t length,
                                  ByteBuffer *output,
                                  RequestCache *cache,
                                  uint64_t *high_water_request_id,
                                  Database *db,
                                  SessionManager *session_mgr,
                                  const char *connection_id,
                                  uint64_t connection_generation);

#endif
