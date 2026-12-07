#ifndef TCP_CHAT_DELIVERY_SCHEDULER_H
#define TCP_CHAT_DELIVERY_SCHEDULER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "server/core/delivery.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/net/connection.h"

/* Cấu trúc Context cung cấp cho DeliveryScheduler */
typedef struct {
    Connection *connections;
    size_t *connection_count;
    SessionManager *session_mgr;
    Database *db;
    size_t next_start_index; /* Chỉ số xoay vòng Round-Robin giữa các kết nối mỗi lượt tick. */
} DeliverySchedulerContext;

/**
 * Quét và giao các tin nhắn pending từ CSDL cho một kết nối / người dùng cụ thể.
 * Áp dụng các quy tắc backpressure và giới hạn tài nguyên:
 * 1. Backpressure check: tạm dừng replay nếu output queue >= CHAT_DELIVERY_OUTPUT_HIGH_WATER_BYTES (256 KiB).
 * 2. In-flight check: bỏ qua tin đã nằm trong tracker, tạm dừng nếu tracker đầy (32 tin).
 * 3. Quota check: tối đa 8 tin/user/lượt (CHAT_DELIVERY_BATCH_PER_USER).
 *
 * @param conn Con trỏ Connection của người nhận
 * @param user_id ID của người nhận
 * @param db Con trỏ database
 * @param max_messages Giới hạn số tin nhắn tối đa gửi trong lượt này (1..8)
 * @return Số lượng tin nhắn pending đã được đóng gói và xếp vào output queue thành công
 */
size_t delivery_scheduler_schedule_user(Connection *conn, int64_t user_id, Database *db, size_t max_messages);

/**
 * Kiểm tra các tin nhắn đang in-flight của một kết nối đã quá hạn ACK 15 giây (now_ms >= ack_deadline_ms)
 * và thực hiện gửi lại (retry re-delivery) cho recipient.
 * 
 * - Nếu một tin nhắn đã đạt 3 lần gửi (attempts >= CHAT_DELIVERY_MAX_ATTEMPTS) mà vẫn quá hạn không nhận được ACK,
 *   kích hoạt fatal timeout (kịch bản T37): gán connection->delivery_fatal_timeout = true và *out_fatal_timeout = true.
 * - Nếu tin nhắn quá hạn nhưng attempts < 3 (kịch bản T36):
 *   + Nếu output queue >= high-water (256 KiB), tạm hoãn retry.
 *   + Tra cứu tin nhắn từ CSDL; nếu đã được ACK (delivered_at > 0) thì giải phóng slot khỏi tracker.
 *   + Nếu chưa được ACK, mã hóa lại frame direct.message event, append vào conn->output, và cập nhật
 *     attempts lên attempts + 1, đưa slot trở về trạng thái DELIVERY_SLOT_QUEUED.
 *
 * @param conn Con trỏ Connection
 * @param user_id ID người nhận
 * @param db Con trỏ database
 * @param now_ms Thời điểm hiện tại tính bằng milliseconds (CLOCK_MONOTONIC)
 * @param max_retries Số lượng tin retry tối đa cho lượt này (thường bằng quota của user)
 * @param out_fatal_timeout Con trỏ nhận cờ báo hiệu fatal timeout (có thể NULL)
 * @return Số lượng tin nhắn retry đã được xếp vào output queue thành công
 */
size_t delivery_scheduler_retry_user(Connection *conn, int64_t user_id, Database *db,
                                     int64_t now_ms, size_t max_retries, bool *out_fatal_timeout);

/**
 * Quét và giao các tin nhắn pending và retry cho tất cả các user đang online trong một lượt vòng lặp (loop tick).
 * Áp dụng trần tổng CHAT_DELIVERY_BATCH_PER_LOOP (64 tin/lượt) để tránh nghẽn event loop.
 *
 * @param ctx Context gồm danh sách connections, session_mgr, db
 * @return Tổng số lượng tin nhắn đã được xếp vào output queue của các client
 */
size_t delivery_scheduler_tick(DeliverySchedulerContext *ctx);

#endif /* TCP_CHAT_DELIVERY_SCHEDULER_H */
