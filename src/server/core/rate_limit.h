#ifndef TCP_CHAT_RATE_LIMIT_H
#define TCP_CHAT_RATE_LIMIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "shared/limits.h"

#define CHAT_RATE_CONN_TABLE_MAX 256u
#define CHAT_RATE_VIOLATION_WINDOW_MS 10000
#define CHAT_RATE_MAX_VIOLATIONS 5u

typedef struct {
    double tokens;
    double capacity;
    double refill_per_sec;
    int64_t last_refill_ms;
} TokenBucket;

typedef struct {
    bool active;
    char connection_id[32];
    uint64_t generation;
    TokenBucket req_bucket;
    TokenBucket ack_bucket;
    int64_t violation_window_start_ms;
    unsigned int violations;
    int64_t last_seen_ms;
} RateConnEntry;

typedef struct {
    bool active;
    char ip[46];
    TokenBucket auth_bucket;
    int64_t last_seen_ms;
} RateIpEntry;

typedef struct {
    RateConnEntry conn_entries[CHAT_RATE_CONN_TABLE_MAX];
    RateIpEntry ip_entries[CHAT_RATE_IP_TABLE_MAX];
    TokenBucket global_hash_bucket;
    bool initialized;
} RateLimiter;

/* Khởi tạo toàn bộ bảng token bucket của bộ giới hạn tốc độ. */
void rate_limiter_init(RateLimiter *limiter);

/* Dọn slot theo connection_id khi kết nối đóng. */
void rate_limiter_remove_connection(RateLimiter *limiter, const char *connection_id);

/**
 * Kiểm tra hạn mức request trên một kết nối (20 req/s burst 40; riêng delivery.ack 10/s burst 20;
 * connection.close được miễn để luôn cho phép đóng lịch sự).
 *
 * @param now_ms Mốc thời gian đơn điệu (<= 0 sẽ tự đọc CLOCK_MONOTONIC).
 * @param out_retry_after_ms Số mili-giây cần chờ nếu bị từ chối (>= 1).
 * @param out_close_connection Đặt true nếu kết nối vi phạm >= 5 lần trong cửa sổ 10 giây.
 * @return true nếu được phép xử lý, false nếu vượt ngưỡng RATE_LIMITED.
 */
bool rate_limiter_allow_request(RateLimiter *limiter,
                                const char *connection_id,
                                uint64_t generation,
                                const char *request_type,
                                int64_t now_ms,
                                int64_t *out_retry_after_ms,
                                bool *out_close_connection);

/**
 * Kiểm tra hạn mức xác thực Argon2id (5 lần/phút/IP burst 5 + trần toàn cục 2 băm/giây burst 2).
 * Nếu bảng 1024 IP đang đầy bởi các IP chưa hết hạn 5 phút, từ chối IP mới với RATE_LIMITED
 * thay vì xóa slot đang hoạt động (chống lách luật bằng xoay IP).
 */
bool rate_limiter_allow_auth(RateLimiter *limiter,
                             const char *connection_id,
                             uint64_t generation,
                             const char *peer_ip,
                             int64_t now_ms,
                             int64_t *out_retry_after_ms,
                             bool *out_close_connection);

#endif /* TCP_CHAT_RATE_LIMIT_H */
