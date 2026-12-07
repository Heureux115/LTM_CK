#ifndef TCP_CHAT_DELIVERY_H
#define TCP_CHAT_DELIVERY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "shared/limits.h"

/* Trạng thái vòng đời của một tin nhắn đang in-flight trong RAM */
typedef enum {
    DELIVERY_SLOT_EMPTY = 0,
    DELIVERY_SLOT_QUEUED,        /* Đã xếp vào output queue của socket nhưng chưa flush hết qua TCP */
    DELIVERY_SLOT_AWAITING_ACK   /* Đã flush hoàn toàn frame qua TCP, đang chờ client gửi delivery.ack (hạn 15s) */
} DeliverySlotState;

/* Kết quả thao tác với bộ theo dõi in-flight delivery */
typedef enum {
    DELIVERY_OK = 0,
    DELIVERY_ERR_INVALID_ARGUMENT,
    DELIVERY_ERR_ALREADY_INFLIGHT,  /* Tin nhắn này đã nằm trong cửa sổ in-flight */
    DELIVERY_ERR_FULL,              /* Cửa sổ in-flight đã đầy (đạt trần 32 tin) */
    DELIVERY_ERR_NOT_FOUND          /* Không tìm thấy tin nhắn trong bộ theo dõi */
} DeliveryResult;

/* Thông tin chi tiết một slot tin nhắn in-flight */
typedef struct {
    int64_t message_id;
    char scope[16];                 /* "direct" hoặc "group" */
    DeliverySlotState state;
    unsigned int attempts;          /* Số lần đã gửi: 1..3 */
    int64_t ack_deadline_ms;        /* CLOCK_MONOTONIC deadline nhận ACK (now + 15000ms) */
} DeliveryInFlightSlot;

/* Bộ theo dõi cửa sổ in-flight cho một kết nối / người dùng (tối đa 32 tin) */
typedef struct {
    DeliveryInFlightSlot slots[CHAT_DELIVERY_INFLIGHT_MAX_SLOTS];
    size_t count;
} DeliveryTracker;

/* Khởi tạo DeliveryTracker rỗng */
void delivery_tracker_init(DeliveryTracker *tracker);

/* Số lượng tin nhắn hiện đang in-flight */
size_t delivery_tracker_count(const DeliveryTracker *tracker);

/* Số slot in-flight còn trống */
size_t delivery_tracker_available_slots(const DeliveryTracker *tracker);

/* Kiểm tra xem cửa sổ in-flight đã đạt trần (32 tin) hay chưa */
bool delivery_tracker_is_full(const DeliveryTracker *tracker);

/* Kiểm tra xem một tin nhắn (message_id, scope) đã nằm trong in-flight hay chưa */
bool delivery_tracker_has_message(const DeliveryTracker *tracker, int64_t message_id, const char *scope);

/**
 * Thêm một tin nhắn mới vào cửa sổ in-flight với trạng thái ban đầu là DELIVERY_SLOT_QUEUED.
 * @param tracker Con trỏ tracker
 * @param message_id ID tin nhắn
 * @param scope "direct" hoặc "group"
 * @param attempts Số lần gửi ban đầu (thường là 1 cho tin mới hoặc retry lần đầu)
 */
DeliveryResult delivery_tracker_add(DeliveryTracker *tracker, int64_t message_id,
                                    const char *scope, unsigned int attempts);

/**
 * Chuyển các slot từ DELIVERY_SLOT_QUEUED sang DELIVERY_SLOT_AWAITING_ACK
 * khi toàn bộ frame trong output buffer đã được flush thành công qua socket.
 * Thiết lập ack_deadline_ms = now_ms + CHAT_DELIVERY_ACK_TIMEOUT_MS (15 giây).
 */
void delivery_tracker_mark_flushed(DeliveryTracker *tracker, int64_t now_ms);

/**
 * Xử lý khi nhận được delivery.ack cho một tin nhắn:
 * Nếu tin nhắn đang in-flight, giải phóng slot và giảm count, trả về true.
 * Nếu không tìm thấy (duplicate ACK hoặc đã dọn), trả về false.
 */
bool delivery_tracker_on_ack(DeliveryTracker *tracker, int64_t message_id, const char *scope);

/**
 * Tra cứu thông tin một slot in-flight theo message_id và scope.
 */
DeliveryResult delivery_tracker_get_slot(const DeliveryTracker *tracker, int64_t message_id,
                                         const char *scope, DeliveryInFlightSlot *out_slot);

/**
 * Cập nhật số lần gửi và đưa slot trở lại trạng thái DELIVERY_SLOT_QUEUED khi chuẩn bị gửi retry.
 */
bool delivery_tracker_update_for_retry(DeliveryTracker *tracker, int64_t message_id,
                                       const char *scope, unsigned int new_attempts);

/**
 * Quét các slot đang AWAITING_ACK đã quá hạn ACK (now_ms >= ack_deadline_ms).
 * Thu thập danh sách các slot hết hạn vào out_expired.
 * Nếu có bất kỳ slot nào hết hạn mà attempts >= CHAT_DELIVERY_MAX_ATTEMPTS (3 lần),
 * đặt *out_has_fatal_timeout = true (yêu cầu đóng kết nối recipient theo kịch bản T37).
 * @return Số lượng slot hết hạn được thu thập
 */
size_t delivery_tracker_collect_expired(DeliveryTracker *tracker, int64_t now_ms,
                                        DeliveryInFlightSlot *out_expired, size_t max_out,
                                        bool *out_has_fatal_timeout);

/**
 * Xóa sạch toàn bộ slot in-flight (dùng khi client disconnect hoặc reset).
 */
void delivery_tracker_clear(DeliveryTracker *tracker);

/**
 * Chuyển đổi mã DeliveryResult sang chuỗi thông báo.
 */
const char *delivery_result_to_string(DeliveryResult res);

#endif /* TCP_CHAT_DELIVERY_H */
