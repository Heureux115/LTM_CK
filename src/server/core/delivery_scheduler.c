#define _POSIX_C_SOURCE 200809L
#include "server/core/delivery_scheduler.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "server/repos/message_repo.h"
#include "shared/protocol.h"

static bool monotonic_milliseconds(int64_t *milliseconds)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return false;
    }
    *milliseconds = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    return true;
}

static size_t schedule_direct(Connection *conn, int64_t user_id, Database *db, size_t batch_cap)
{
    if (batch_cap == 0) {
        return 0;
    }

    DirectMessageRecord pending_msgs[CHAT_DELIVERY_INFLIGHT_MAX_SLOTS];
    size_t pending_count = 0;
    MessageRepoResult mres = message_repo_list_pending_after(
        db, user_id, conn->delivery_cursor_message_id, batch_cap, pending_msgs, &pending_count);
    if (mres != MESSAGE_REPO_OK || pending_count == 0) {
        return 0;
    }

    size_t scheduled = 0;
    for (size_t i = 0; i < pending_count; ++i) {
        if (delivery_tracker_has_message(&conn->delivery_tracker, pending_msgs[i].message_id, "direct")) {
            if (pending_msgs[i].message_id > conn->delivery_cursor_message_id) {
                conn->delivery_cursor_message_id = pending_msgs[i].message_id;
            }
            continue;
        }

        if (delivery_tracker_is_full(&conn->delivery_tracker)) {
            break;
        }

        size_t current_queued = (conn->output.length > conn->output_offset) ?
                                (conn->output.length - conn->output_offset) : 0;
        if (current_queued >= CHAT_DELIVERY_OUTPUT_HIGH_WATER_BYTES) {
            break;
        }

        ByteBuffer frame_buf = {0};
        if (buffer_init(&frame_buf, CHAT_FRAME_HEADER_BYTES + CHAT_MAX_FRAME_BODY_BYTES) != BUFFER_OK) {
            break;
        }

        ProtocolResult pres = protocol_encode_direct_message_event(
            pending_msgs[i].message_id,
            pending_msgs[i].client_msg_id,
            pending_msgs[i].sender_id,
            pending_msgs[i].sender_username,
            pending_msgs[i].recipient_id,
            pending_msgs[i].body,
            pending_msgs[i].created_at,
            &frame_buf);
        if (pres != PROTOCOL_OK) {
            buffer_destroy(&frame_buf);
            break;
        }

        if (conn->output_offset > 0) {
            if (buffer_consume(&conn->output, conn->output_offset) != BUFFER_OK) {
                buffer_destroy(&frame_buf);
                break;
            }
            conn->output_offset = 0;
        }

        bool output_was_empty = (conn->output.length == conn->output_offset);
        if (buffer_append(&conn->output, frame_buf.data, frame_buf.length) != BUFFER_OK) {
            buffer_destroy(&frame_buf);
            break;
        }
        buffer_destroy(&frame_buf);

        if (pending_msgs[i].message_id > conn->delivery_cursor_message_id) {
            conn->delivery_cursor_message_id = pending_msgs[i].message_id;
        }
        delivery_tracker_add(&conn->delivery_tracker, pending_msgs[i].message_id, "direct", 1);

        if (output_was_empty && conn->output_last_progress_ms == 0) {
            monotonic_milliseconds(&conn->output_last_progress_ms);
        }

        scheduled++;
    }
    return scheduled;
}

static size_t schedule_group(Connection *conn, int64_t user_id, Database *db, size_t batch_cap)
{
    if (batch_cap == 0) {
        return 0;
    }

    GroupMessageRecord pending_msgs[CHAT_DELIVERY_INFLIGHT_MAX_SLOTS];
    size_t pending_count = 0;
    MessageRepoResult mres = message_repo_list_pending_group_after(
        db, user_id, conn->delivery_cursor_group_message_id, batch_cap, pending_msgs, &pending_count);
    if (mres != MESSAGE_REPO_OK || pending_count == 0) {
        return 0;
    }

    size_t scheduled = 0;
    for (size_t i = 0; i < pending_count; ++i) {
        if (delivery_tracker_has_message(&conn->delivery_tracker, pending_msgs[i].message_id, "group")) {
            if (pending_msgs[i].message_id > conn->delivery_cursor_group_message_id) {
                conn->delivery_cursor_group_message_id = pending_msgs[i].message_id;
            }
            continue;
        }

        if (delivery_tracker_is_full(&conn->delivery_tracker)) {
            break;
        }

        size_t current_queued = (conn->output.length > conn->output_offset) ?
                                (conn->output.length - conn->output_offset) : 0;
        if (current_queued >= CHAT_DELIVERY_OUTPUT_HIGH_WATER_BYTES) {
            break;
        }

        ByteBuffer frame_buf = {0};
        if (buffer_init(&frame_buf, CHAT_FRAME_HEADER_BYTES + CHAT_MAX_FRAME_BODY_BYTES) != BUFFER_OK) {
            break;
        }

        ProtocolResult pres = protocol_encode_group_message_event(
            pending_msgs[i].message_id,
            pending_msgs[i].client_msg_id,
            pending_msgs[i].group_id,
            pending_msgs[i].group_name,
            pending_msgs[i].sender_id,
            pending_msgs[i].sender_username,
            pending_msgs[i].body,
            pending_msgs[i].created_at,
            &frame_buf);
        if (pres != PROTOCOL_OK) {
            buffer_destroy(&frame_buf);
            break;
        }

        if (conn->output_offset > 0) {
            if (buffer_consume(&conn->output, conn->output_offset) != BUFFER_OK) {
                buffer_destroy(&frame_buf);
                break;
            }
            conn->output_offset = 0;
        }

        bool output_was_empty = (conn->output.length == conn->output_offset);
        if (buffer_append(&conn->output, frame_buf.data, frame_buf.length) != BUFFER_OK) {
            buffer_destroy(&frame_buf);
            break;
        }
        buffer_destroy(&frame_buf);

        if (pending_msgs[i].message_id > conn->delivery_cursor_group_message_id) {
            conn->delivery_cursor_group_message_id = pending_msgs[i].message_id;
        }
        delivery_tracker_add(&conn->delivery_tracker, pending_msgs[i].message_id, "group", 1);

        if (output_was_empty && conn->output_last_progress_ms == 0) {
            monotonic_milliseconds(&conn->output_last_progress_ms);
        }

        scheduled++;
    }
    return scheduled;
}

size_t delivery_scheduler_schedule_user(Connection *conn, int64_t user_id, Database *db, size_t max_messages)
{
    if (conn == NULL || conn->fd < 0 || user_id <= 0 || db == NULL || db->handle == NULL) {
        return 0;
    }

    if (conn->peer_eof || conn->close_after_flush || conn->delivery_fatal_timeout) {
        return 0;
    }

    /* 1. Kiểm tra backpressure: dừng replay nếu output queue >= 256 KiB */
    size_t current_queued = (conn->output.length > conn->output_offset) ?
                            (conn->output.length - conn->output_offset) : 0;
    if (current_queued >= CHAT_DELIVERY_OUTPUT_HIGH_WATER_BYTES) {
        return 0;
    }

    /* 2. Kiểm tra dung lượng còn trống trong in-flight tracker */
    size_t available_slots = delivery_tracker_available_slots(&conn->delivery_tracker);
    if (available_slots == 0) {
        return 0;
    }

    /* 3. Tính toán giới hạn quota cho đợt gửi này */
    size_t batch_cap = (max_messages > 0 && max_messages <= CHAT_DELIVERY_BATCH_PER_USER) ?
                       max_messages : CHAT_DELIVERY_BATCH_PER_USER;
    if (batch_cap > available_slots) {
        batch_cap = available_slots;
    }

    /* Reset cursors về 0 nếu toàn bộ in-flight tracker đã trống */
    if (delivery_tracker_count(&conn->delivery_tracker) == 0) {
        conn->delivery_cursor_message_id = 0;
        conn->delivery_cursor_group_message_id = 0;
    }

    /* 4. Quét tin pending luân phiên giữa direct và group theo đặc tả */
    size_t scheduled = 0;
    if (!conn->delivery_scope_turn) {
        scheduled += schedule_direct(conn, user_id, db, batch_cap - scheduled);
        conn->delivery_scope_turn = true;
        if (scheduled < batch_cap) {
            scheduled += schedule_group(conn, user_id, db, batch_cap - scheduled);
        }
    } else {
        scheduled += schedule_group(conn, user_id, db, batch_cap - scheduled);
        conn->delivery_scope_turn = false;
        if (scheduled < batch_cap) {
            scheduled += schedule_direct(conn, user_id, db, batch_cap - scheduled);
        }
    }

    return scheduled;
}


size_t delivery_scheduler_retry_user(Connection *conn, int64_t user_id, Database *db,
                                     int64_t now_ms, size_t max_retries, bool *out_fatal_timeout)
{
    if (out_fatal_timeout != NULL) {
        *out_fatal_timeout = false;
    }

    if (conn == NULL || conn->fd < 0 || user_id <= 0 || db == NULL || db->handle == NULL || now_ms <= 0) {
        return 0;
    }

    if (conn->peer_eof || conn->close_after_flush || conn->delivery_fatal_timeout) {
        return 0;
    }

    /* Thu thập các slot đang AWAITING_ACK bị quá hạn (now_ms >= ack_deadline_ms) */
    DeliveryInFlightSlot expired_slots[CHAT_DELIVERY_INFLIGHT_MAX_SLOTS];
    bool has_fatal = false;
    size_t expired_count = delivery_tracker_collect_expired(&conn->delivery_tracker, now_ms,
                                                            expired_slots, CHAT_DELIVERY_INFLIGHT_MAX_SLOTS,
                                                            &has_fatal);

    if (has_fatal) {
        conn->delivery_fatal_timeout = true;
        if (out_fatal_timeout != NULL) {
            *out_fatal_timeout = true;
        }
        return 0;
    }

    if (expired_count == 0) {
        return 0;
    }

    size_t limit = (max_retries > 0) ? max_retries : CHAT_DELIVERY_BATCH_PER_USER;
    size_t retried = 0;

    for (size_t i = 0; i < expired_count && retried < limit; ++i) {
        /* Kiểm tra backpressure */
        size_t current_queued = (conn->output.length > conn->output_offset) ?
                                (conn->output.length - conn->output_offset) : 0;
        if (current_queued >= CHAT_DELIVERY_OUTPUT_HIGH_WATER_BYTES) {
            break;
        }

        /* Tra cứu tin nhắn từ CSDL */
        if (strncmp(expired_slots[i].scope, "direct", 6) == 0) {
            DirectMessageRecord msg = {0};
            MessageRepoResult mres = message_repo_find_by_id(db, expired_slots[i].message_id, &msg);
            if (mres == MESSAGE_REPO_ERR_NOT_FOUND) {
                /* Tin không tồn tại: giải phóng slot để không kẹt */
                delivery_tracker_on_ack(&conn->delivery_tracker, expired_slots[i].message_id, expired_slots[i].scope);
                continue;
            }
            if (mres != MESSAGE_REPO_OK) {
                /* Lỗi CSDL tạm thời (ví dụ SQLITE_BUSY): thử lại ở tick sau */
                continue;
            }

            /* Nếu tin nhắn đã được ghi nhận delivered trong CSDL (đã ACK trước đó) */
            if (msg.is_delivered) {
                delivery_tracker_on_ack(&conn->delivery_tracker, expired_slots[i].message_id, expired_slots[i].scope);
                continue;
            }

            /* Đóng gói lại frame direct.message event (vẫn giữ nguyên message_id, client_msg_id, timestamps) */
            ByteBuffer frame_buf = {0};
            if (buffer_init(&frame_buf, CHAT_FRAME_HEADER_BYTES + CHAT_MAX_FRAME_BODY_BYTES) != BUFFER_OK) {
                break;
            }

            ProtocolResult pres = protocol_encode_direct_message_event(
                msg.message_id,
                msg.client_msg_id,
                msg.sender_id,
                msg.sender_username,
                msg.recipient_id,
                msg.body,
                msg.created_at,
                &frame_buf);
            if (pres != PROTOCOL_OK) {
                buffer_destroy(&frame_buf);
                break;
            }

            if (conn->output_offset > 0) {
                if (buffer_consume(&conn->output, conn->output_offset) != BUFFER_OK) {
                    buffer_destroy(&frame_buf);
                    break;
                }
                conn->output_offset = 0;
            }

            bool output_was_empty = (conn->output.length == conn->output_offset);
            if (buffer_append(&conn->output, frame_buf.data, frame_buf.length) != BUFFER_OK) {
                buffer_destroy(&frame_buf);
                break;
            }
            buffer_destroy(&frame_buf);

            /* Cập nhật số lần thử (attempts = attempts + 1) và đưa slot về DELIVERY_SLOT_QUEUED */
            delivery_tracker_update_for_retry(&conn->delivery_tracker, expired_slots[i].message_id,
                                              expired_slots[i].scope, expired_slots[i].attempts + 1);

            if (output_was_empty && conn->output_last_progress_ms == 0) {
                monotonic_milliseconds(&conn->output_last_progress_ms);
            }

            retried++;
        } else if (strncmp(expired_slots[i].scope, "group", 5) == 0) {
            GroupMessageRecord msg = {0};
            MessageRepoResult mres = message_repo_find_group_by_id(db, expired_slots[i].message_id, &msg);
            if (mres == MESSAGE_REPO_ERR_NOT_FOUND) {
                delivery_tracker_on_ack(&conn->delivery_tracker, expired_slots[i].message_id, expired_slots[i].scope);
                continue;
            }
            if (mres != MESSAGE_REPO_OK) {
                continue;
            }

            /* Kiểm tra recipient đã ACK tin nhóm này chưa */
            const char *sql = "SELECT delivered_at FROM group_message_recipients WHERE message_id = ? AND recipient_id = ?;";
            sqlite3_stmt *stmt = NULL;
            bool delivered = false;
            bool row_found = false;
            bool query_ok = false;
            if (sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(stmt, 1, expired_slots[i].message_id);
                sqlite3_bind_int64(stmt, 2, user_id);
                int step_rc = sqlite3_step(stmt);
                if (step_rc == SQLITE_ROW) {
                    row_found = true;
                    query_ok = true;
                    delivered = (sqlite3_column_type(stmt, 0) != SQLITE_NULL);
                } else if (step_rc == SQLITE_DONE) {
                    row_found = false;
                    query_ok = true;
                }
                sqlite3_finalize(stmt);
            }

            if (!query_ok) {
                /* Lỗi CSDL tạm thời: hoãn sang tick sau, tuyệt đối không giải phóng slot giả */
                continue;
            }

            if (!row_found || delivered) {
                delivery_tracker_on_ack(&conn->delivery_tracker, expired_slots[i].message_id, expired_slots[i].scope);
                continue;
            }

            /* Đóng gói lại frame group.message event */
            ByteBuffer frame_buf = {0};
            if (buffer_init(&frame_buf, CHAT_FRAME_HEADER_BYTES + CHAT_MAX_FRAME_BODY_BYTES) != BUFFER_OK) {
                break;
            }

            ProtocolResult pres = protocol_encode_group_message_event(
                msg.message_id,
                msg.client_msg_id,
                msg.group_id,
                msg.group_name,
                msg.sender_id,
                msg.sender_username,
                msg.body,
                msg.created_at,
                &frame_buf);
            if (pres != PROTOCOL_OK) {
                buffer_destroy(&frame_buf);
                break;
            }

            if (conn->output_offset > 0) {
                if (buffer_consume(&conn->output, conn->output_offset) != BUFFER_OK) {
                    buffer_destroy(&frame_buf);
                    break;
                }
                conn->output_offset = 0;
            }

            bool output_was_empty = (conn->output.length == conn->output_offset);
            if (buffer_append(&conn->output, frame_buf.data, frame_buf.length) != BUFFER_OK) {
                buffer_destroy(&frame_buf);
                break;
            }
            buffer_destroy(&frame_buf);

            delivery_tracker_update_for_retry(&conn->delivery_tracker, expired_slots[i].message_id,
                                              expired_slots[i].scope, expired_slots[i].attempts + 1);

            if (output_was_empty && conn->output_last_progress_ms == 0) {
                monotonic_milliseconds(&conn->output_last_progress_ms);
            }

            retried++;
        }
    }

    return retried;
}

size_t delivery_scheduler_tick(DeliverySchedulerContext *ctx)
{
    if (ctx == NULL || ctx->connections == NULL || ctx->connection_count == NULL ||
        ctx->session_mgr == NULL || ctx->db == NULL) {
        return 0;
    }

    size_t conn_count = *ctx->connection_count;
    if (conn_count == 0) {
        ctx->next_start_index = 0;
        return 0;
    }

    int64_t now_ms = 0;
    if (!monotonic_milliseconds(&now_ms)) {
        return 0;
    }

    size_t remaining_loop_budget = CHAT_DELIVERY_BATCH_PER_LOOP;
    size_t total_scheduled = 0;
    size_t start = ctx->next_start_index % conn_count;
    size_t visited = 0;

    for (size_t step = 0; step < conn_count && remaining_loop_budget > 0; ++step) {
        size_t idx = (start + step) % conn_count;
        visited = step + 1;
        Connection *conn = &ctx->connections[idx];
        if (conn->fd < 0 || conn->peer_eof || conn->close_after_flush || conn->delivery_fatal_timeout) {
            continue;
        }

        char conn_id[32];
        snprintf(conn_id, sizeof(conn_id), "conn-%d", conn->fd);
        int64_t user_id = 0;
        if (!session_manager_is_connection_authenticated(ctx->session_mgr, conn_id, &user_id)) {
            continue;
        }
        if (user_id <= 0) {
            continue;
        }

        size_t user_limit = (remaining_loop_budget < CHAT_DELIVERY_BATCH_PER_USER) ?
                            remaining_loop_budget : CHAT_DELIVERY_BATCH_PER_USER;

        /* Bước 1: Ưu tiên xử lý retry các tin nhắn đang in-flight bị quá hạn ACK 15s */
        bool fatal = false;
        size_t retried = delivery_scheduler_retry_user(conn, user_id, ctx->db, now_ms, user_limit, &fatal);
        if (fatal) {
            /* Client bị fatal ACK timeout sau 3 lần gửi không ACK (kịch bản T37) */
            continue;
        }

        total_scheduled += retried;
        if (remaining_loop_budget >= retried) {
            remaining_loop_budget -= retried;
        } else {
            remaining_loop_budget = 0;
        }

        if (user_limit >= retried) {
            user_limit -= retried;
        } else {
            user_limit = 0;
        }

        /* Bước 2: Nếu còn quota cho user và ngân sách loop, quét tiếp tin pending mới từ CSDL */
        if (user_limit > 0 && remaining_loop_budget > 0) {
            size_t scheduled = delivery_scheduler_schedule_user(conn, user_id, ctx->db, user_limit);
            total_scheduled += scheduled;
            if (remaining_loop_budget >= scheduled) {
                remaining_loop_budget -= scheduled;
            } else {
                remaining_loop_budget = 0;
            }
        }
    }

    ctx->next_start_index = (start + visited) % conn_count;
    return total_scheduled;
}
