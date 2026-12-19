#define _POSIX_C_SOURCE 200809L

#include "server/core/rate_limit.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static int64_t monotonic_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    }
    return 1;
}

static void bucket_init(TokenBucket *b, double refill_per_sec, double burst, int64_t now_ms)
{
    b->tokens = burst;
    b->capacity = burst;
    b->refill_per_sec = refill_per_sec;
    b->last_refill_ms = now_ms;
}

static void bucket_refill(TokenBucket *b, int64_t now_ms)
{
    if (b->last_refill_ms <= 0) {
        b->last_refill_ms = now_ms;
        return;
    }
    if (now_ms > b->last_refill_ms) {
        double elapsed_sec = (double)(now_ms - b->last_refill_ms) / 1000.0;
        b->tokens += elapsed_sec * b->refill_per_sec;
        if (b->tokens > b->capacity) {
            b->tokens = b->capacity;
        }
        b->last_refill_ms = now_ms;
    }
}

static int64_t bucket_retry_after_ms(const TokenBucket *b)
{
    if (b->tokens >= 1.0 || b->refill_per_sec <= 0.0) {
        return 1;
    }
    double deficit = 1.0 - b->tokens;
    double wait_ms = (deficit / b->refill_per_sec) * 1000.0;
    int64_t rounded = (int64_t)(wait_ms + 0.999999);
    return rounded < 1 ? 1 : rounded;
}

void rate_limiter_init(RateLimiter *limiter)
{
    if (limiter == NULL) {
        return;
    }
    memset(limiter, 0, sizeof(*limiter));
    int64_t now_ms = monotonic_now_ms();
    bucket_init(&limiter->global_hash_bucket,
                CHAT_RATE_GLOBAL_HASH_PER_SEC,
                CHAT_RATE_GLOBAL_HASH_BURST,
                now_ms);
    limiter->initialized = true;
}

void rate_limiter_remove_connection(RateLimiter *limiter, const char *connection_id)
{
    if (limiter == NULL || !limiter->initialized || connection_id == NULL || connection_id[0] == '\0') {
        return;
    }
    for (size_t i = 0; i < CHAT_RATE_CONN_TABLE_MAX; ++i) {
        if (limiter->conn_entries[i].active &&
            strcmp(limiter->conn_entries[i].connection_id, connection_id) == 0) {
            memset(&limiter->conn_entries[i], 0, sizeof(limiter->conn_entries[i]));
        }
    }
}

static RateConnEntry *find_or_create_conn_entry(RateLimiter *limiter,
                                                const char *connection_id,
                                                uint64_t generation,
                                                int64_t now_ms)
{
    const char *cid = (connection_id != NULL && connection_id[0] != '\0') ? connection_id : "conn-anon";
    size_t free_idx = CHAT_RATE_CONN_TABLE_MAX;
    size_t oldest_idx = 0;
    int64_t oldest_ms = INT64_MAX;

    for (size_t i = 0; i < CHAT_RATE_CONN_TABLE_MAX; ++i) {
        RateConnEntry *e = &limiter->conn_entries[i];
        if (e->active) {
            if (strcmp(e->connection_id, cid) == 0) {
                if (e->generation != generation) {
                    /* Cùng tên conn_id nhưng thế hệ socket mới: khởi tạo lại bucket */
                    memset(e, 0, sizeof(*e));
                    free_idx = i;
                    break;
                }
                e->last_seen_ms = now_ms;
                return e;
            }
            if (e->last_seen_ms < oldest_ms) {
                oldest_ms = e->last_seen_ms;
                oldest_idx = i;
            }
        } else if (free_idx == CHAT_RATE_CONN_TABLE_MAX) {
            free_idx = i;
        }
    }

    size_t target = (free_idx < CHAT_RATE_CONN_TABLE_MAX) ? free_idx : oldest_idx;
    RateConnEntry *entry = &limiter->conn_entries[target];
    memset(entry, 0, sizeof(*entry));
    entry->active = true;
    snprintf(entry->connection_id, sizeof(entry->connection_id), "%s", cid);
    entry->generation = generation;
    entry->last_seen_ms = now_ms;
    bucket_init(&entry->req_bucket, CHAT_RATE_REQ_PER_SEC, CHAT_RATE_REQ_BURST, now_ms);
    bucket_init(&entry->ack_bucket, CHAT_RATE_ACK_PER_SEC, CHAT_RATE_ACK_BURST, now_ms);
    return entry;
}

static bool record_conn_violation(RateConnEntry *entry, int64_t now_ms)
{
    if (entry == NULL) {
        return false;
    }
    if (entry->violation_window_start_ms <= 0 ||
        now_ms - entry->violation_window_start_ms >= CHAT_RATE_VIOLATION_WINDOW_MS) {
        entry->violation_window_start_ms = now_ms;
        entry->violations = 1;
    } else {
        entry->violations++;
    }
    return entry->violations >= CHAT_RATE_MAX_VIOLATIONS;
}

bool rate_limiter_allow_request(RateLimiter *limiter,
                                const char *connection_id,
                                uint64_t generation,
                                const char *request_type,
                                int64_t now_ms,
                                int64_t *out_retry_after_ms,
                                bool *out_close_connection)
{
    if (out_retry_after_ms != NULL) {
        *out_retry_after_ms = 0;
    }
    if (out_close_connection != NULL) {
        *out_close_connection = false;
    }
    if (limiter == NULL || !limiter->initialized) {
        return true;
    }
    if (request_type != NULL && strcmp(request_type, "connection.close") == 0) {
        return true;
    }

    if (now_ms <= 0) {
        now_ms = monotonic_now_ms();
    }

    RateConnEntry *conn = find_or_create_conn_entry(limiter, connection_id, generation, now_ms);
    TokenBucket *bucket = (request_type != NULL && strcmp(request_type, "delivery.ack") == 0) ?
                          &conn->ack_bucket : &conn->req_bucket;

    bucket_refill(bucket, now_ms);
    if (bucket->tokens >= 1.0) {
        bucket->tokens -= 1.0;
        return true;
    }

    if (out_retry_after_ms != NULL) {
        *out_retry_after_ms = bucket_retry_after_ms(bucket);
    }
    bool should_close = record_conn_violation(conn, now_ms);
    if (out_close_connection != NULL) {
        *out_close_connection = should_close;
    }
    return false;
}

bool rate_limiter_allow_auth(RateLimiter *limiter,
                             const char *connection_id,
                             uint64_t generation,
                             const char *peer_ip,
                             int64_t now_ms,
                             int64_t *out_retry_after_ms,
                             bool *out_close_connection)
{
    if (out_retry_after_ms != NULL) {
        *out_retry_after_ms = 0;
    }
    if (out_close_connection != NULL) {
        *out_close_connection = false;
    }
    if (limiter == NULL || !limiter->initialized) {
        return true;
    }
    if (now_ms <= 0) {
        now_ms = monotonic_now_ms();
    }

    const char *ip = (peer_ip != NULL && peer_ip[0] != '\0') ? peer_ip : "127.0.0.1";
    RateIpEntry *ip_entry = NULL;
    size_t free_idx = CHAT_RATE_IP_TABLE_MAX;
    int64_t earliest_expire_wait_ms = CHAT_RATE_IP_EXPIRE_MS;

    for (size_t i = 0; i < CHAT_RATE_IP_TABLE_MAX; ++i) {
        RateIpEntry *e = &limiter->ip_entries[i];
        if (e->active) {
            if (now_ms - e->last_seen_ms >= CHAT_RATE_IP_EXPIRE_MS) {
                memset(e, 0, sizeof(*e));
                if (free_idx == CHAT_RATE_IP_TABLE_MAX) {
                    free_idx = i;
                }
                continue;
            }
            if (strcmp(e->ip, ip) == 0) {
                ip_entry = e;
                break;
            }
            int64_t rem = CHAT_RATE_IP_EXPIRE_MS - (now_ms - e->last_seen_ms);
            if (rem < earliest_expire_wait_ms) {
                earliest_expire_wait_ms = rem;
            }
        } else if (free_idx == CHAT_RATE_IP_TABLE_MAX) {
            free_idx = i;
        }
    }

    RateConnEntry *conn = find_or_create_conn_entry(limiter, connection_id, generation, now_ms);

    if (ip_entry == NULL) {
        if (free_idx == CHAT_RATE_IP_TABLE_MAX) {
            /* Bảng 1024 IP đang kín: từ chối IP mới thay vì ghi đè slot chống brute-force */
            if (out_retry_after_ms != NULL) {
                *out_retry_after_ms = earliest_expire_wait_ms < 1000 ? 1000 : earliest_expire_wait_ms;
            }
            bool should_close = record_conn_violation(conn, now_ms);
            if (out_close_connection != NULL) {
                *out_close_connection = should_close;
            }
            return false;
        }
        ip_entry = &limiter->ip_entries[free_idx];
        memset(ip_entry, 0, sizeof(*ip_entry));
        ip_entry->active = true;
        snprintf(ip_entry->ip, sizeof(ip_entry->ip), "%s", ip);
        bucket_init(&ip_entry->auth_bucket,
                    CHAT_RATE_AUTH_PER_MIN / 60.0,
                    CHAT_RATE_AUTH_BURST,
                    now_ms);
    }

    ip_entry->last_seen_ms = now_ms;
    bucket_refill(&ip_entry->auth_bucket, now_ms);
    bucket_refill(&limiter->global_hash_bucket, now_ms);

    if (ip_entry->auth_bucket.tokens < 1.0 || limiter->global_hash_bucket.tokens < 1.0) {
        int64_t ip_wait = (ip_entry->auth_bucket.tokens < 1.0) ?
                          bucket_retry_after_ms(&ip_entry->auth_bucket) : 0;
        int64_t global_wait = (limiter->global_hash_bucket.tokens < 1.0) ?
                              bucket_retry_after_ms(&limiter->global_hash_bucket) : 0;
        int64_t wait_ms = ip_wait > global_wait ? ip_wait : global_wait;
        if (wait_ms < 1) {
            wait_ms = 1;
        }
        if (out_retry_after_ms != NULL) {
            *out_retry_after_ms = wait_ms;
        }
        bool should_close = record_conn_violation(conn, now_ms);
        if (out_close_connection != NULL) {
            *out_close_connection = should_close;
        }
        return false;
    }

    ip_entry->auth_bucket.tokens -= 1.0;
    limiter->global_hash_bucket.tokens -= 1.0;
    return true;
}
