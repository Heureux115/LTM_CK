#include "server/core/delivery.h"

#include <stdio.h>
#include <string.h>

void delivery_tracker_init(DeliveryTracker *tracker)
{
    if (tracker == NULL) {
        return;
    }
    memset(tracker, 0, sizeof(*tracker));
}

size_t delivery_tracker_count(const DeliveryTracker *tracker)
{
    if (tracker == NULL) {
        return 0;
    }
    return tracker->count;
}

size_t delivery_tracker_available_slots(const DeliveryTracker *tracker)
{
    if (tracker == NULL) {
        return 0;
    }
    if (tracker->count >= CHAT_DELIVERY_INFLIGHT_MAX_SLOTS) {
        return 0;
    }
    return CHAT_DELIVERY_INFLIGHT_MAX_SLOTS - tracker->count;
}

bool delivery_tracker_is_full(const DeliveryTracker *tracker)
{
    if (tracker == NULL) {
        return true;
    }
    return tracker->count >= CHAT_DELIVERY_INFLIGHT_MAX_SLOTS;
}

bool delivery_tracker_has_message(const DeliveryTracker *tracker, int64_t message_id, const char *scope)
{
    if (tracker == NULL || message_id <= 0 || scope == NULL) {
        return false;
    }

    for (size_t i = 0; i < CHAT_DELIVERY_INFLIGHT_MAX_SLOTS; ++i) {
        if (tracker->slots[i].state != DELIVERY_SLOT_EMPTY &&
            tracker->slots[i].message_id == message_id &&
            strncmp(tracker->slots[i].scope, scope, sizeof(tracker->slots[i].scope)) == 0) {
            return true;
        }
    }
    return false;
}

DeliveryResult delivery_tracker_add(DeliveryTracker *tracker, int64_t message_id,
                                    const char *scope, unsigned int attempts)
{
    if (tracker == NULL || message_id <= 0 || scope == NULL || attempts == 0) {
        return DELIVERY_ERR_INVALID_ARGUMENT;
    }

    if (delivery_tracker_has_message(tracker, message_id, scope)) {
        return DELIVERY_ERR_ALREADY_INFLIGHT;
    }

    if (tracker->count >= CHAT_DELIVERY_INFLIGHT_MAX_SLOTS) {
        return DELIVERY_ERR_FULL;
    }

    /* Tìm slot trống đầu tiên */
    for (size_t i = 0; i < CHAT_DELIVERY_INFLIGHT_MAX_SLOTS; ++i) {
        if (tracker->slots[i].state == DELIVERY_SLOT_EMPTY) {
            tracker->slots[i].message_id = message_id;
            snprintf(tracker->slots[i].scope, sizeof(tracker->slots[i].scope), "%s", scope);
            tracker->slots[i].state = DELIVERY_SLOT_QUEUED;
            tracker->slots[i].attempts = attempts;
            tracker->slots[i].ack_deadline_ms = 0;
            tracker->count++;
            return DELIVERY_OK;
        }
    }

    return DELIVERY_ERR_FULL;
}

void delivery_tracker_mark_flushed(DeliveryTracker *tracker, int64_t now_ms)
{
    if (tracker == NULL || now_ms <= 0) {
        return;
    }

    for (size_t i = 0; i < CHAT_DELIVERY_INFLIGHT_MAX_SLOTS; ++i) {
        if (tracker->slots[i].state == DELIVERY_SLOT_QUEUED) {
            tracker->slots[i].state = DELIVERY_SLOT_AWAITING_ACK;
            tracker->slots[i].ack_deadline_ms = now_ms + CHAT_DELIVERY_ACK_TIMEOUT_MS;
        }
    }
}

bool delivery_tracker_on_ack(DeliveryTracker *tracker, int64_t message_id, const char *scope)
{
    if (tracker == NULL || message_id <= 0 || scope == NULL) {
        return false;
    }

    for (size_t i = 0; i < CHAT_DELIVERY_INFLIGHT_MAX_SLOTS; ++i) {
        if (tracker->slots[i].state != DELIVERY_SLOT_EMPTY &&
            tracker->slots[i].message_id == message_id &&
            strncmp(tracker->slots[i].scope, scope, sizeof(tracker->slots[i].scope)) == 0) {
            memset(&tracker->slots[i], 0, sizeof(tracker->slots[i]));
            if (tracker->count > 0) {
                tracker->count--;
            }
            return true;
        }
    }
    return false;
}

DeliveryResult delivery_tracker_get_slot(const DeliveryTracker *tracker, int64_t message_id,
                                         const char *scope, DeliveryInFlightSlot *out_slot)
{
    if (tracker == NULL || message_id <= 0 || scope == NULL || out_slot == NULL) {
        return DELIVERY_ERR_INVALID_ARGUMENT;
    }

    for (size_t i = 0; i < CHAT_DELIVERY_INFLIGHT_MAX_SLOTS; ++i) {
        if (tracker->slots[i].state != DELIVERY_SLOT_EMPTY &&
            tracker->slots[i].message_id == message_id &&
            strncmp(tracker->slots[i].scope, scope, sizeof(tracker->slots[i].scope)) == 0) {
            *out_slot = tracker->slots[i];
            return DELIVERY_OK;
        }
    }
    return DELIVERY_ERR_NOT_FOUND;
}

bool delivery_tracker_update_for_retry(DeliveryTracker *tracker, int64_t message_id,
                                       const char *scope, unsigned int new_attempts)
{
    if (tracker == NULL || message_id <= 0 || scope == NULL || new_attempts == 0) {
        return false;
    }

    for (size_t i = 0; i < CHAT_DELIVERY_INFLIGHT_MAX_SLOTS; ++i) {
        if (tracker->slots[i].state != DELIVERY_SLOT_EMPTY &&
            tracker->slots[i].message_id == message_id &&
            strncmp(tracker->slots[i].scope, scope, sizeof(tracker->slots[i].scope)) == 0) {
            tracker->slots[i].attempts = new_attempts;
            tracker->slots[i].state = DELIVERY_SLOT_QUEUED;
            tracker->slots[i].ack_deadline_ms = 0;
            return true;
        }
    }
    return false;
}

size_t delivery_tracker_collect_expired(DeliveryTracker *tracker, int64_t now_ms,
                                        DeliveryInFlightSlot *out_expired, size_t max_out,
                                        bool *out_has_fatal_timeout)
{
    if (tracker == NULL || now_ms <= 0) {
        return 0;
    }

    if (out_has_fatal_timeout != NULL) {
        *out_has_fatal_timeout = false;
    }

    size_t collected = 0;
    for (size_t i = 0; i < CHAT_DELIVERY_INFLIGHT_MAX_SLOTS; ++i) {
        if (tracker->slots[i].state == DELIVERY_SLOT_AWAITING_ACK &&
            tracker->slots[i].ack_deadline_ms > 0 &&
            now_ms >= tracker->slots[i].ack_deadline_ms) {

            /* Kiểm tra nếu đã chạm giới hạn 3 lần gửi tối đa */
            if (tracker->slots[i].attempts >= CHAT_DELIVERY_MAX_ATTEMPTS) {
                if (out_has_fatal_timeout != NULL) {
                    *out_has_fatal_timeout = true;
                }
            }

            if (out_expired != NULL && collected < max_out) {
                out_expired[collected++] = tracker->slots[i];
            } else if (out_expired == NULL) {
                collected++;
            }
        }
    }

    return collected;
}

void delivery_tracker_clear(DeliveryTracker *tracker)
{
    if (tracker == NULL) {
        return;
    }
    memset(tracker, 0, sizeof(*tracker));
}

const char *delivery_result_to_string(DeliveryResult res)
{
    switch (res) {
    case DELIVERY_OK:
        return "Thao tác thành công";
    case DELIVERY_ERR_INVALID_ARGUMENT:
        return "Tham số không hợp lệ";
    case DELIVERY_ERR_ALREADY_INFLIGHT:
        return "Tin nhắn đã nằm trong cửa sổ in-flight";
    case DELIVERY_ERR_FULL:
        return "Cửa sổ in-flight đã đạt giới hạn 32 tin tối đa";
    case DELIVERY_ERR_NOT_FOUND:
        return "Không tìm thấy tin nhắn trong bộ theo dõi";
    default:
        return "Lỗi delivery không xác định";
    }
}
