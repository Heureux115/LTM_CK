#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server/core/delivery.h"

static void test_delivery_tracker_init_and_empty(void)
{
    printf("1. test_delivery_tracker_init_and_empty: kiểm tra khởi tạo rỗng... ");
    DeliveryTracker tracker;
    delivery_tracker_init(&tracker);

    assert(delivery_tracker_count(&tracker) == 0);
    assert(delivery_tracker_available_slots(&tracker) == CHAT_DELIVERY_INFLIGHT_MAX_SLOTS);
    assert(!delivery_tracker_is_full(&tracker));
    assert(!delivery_tracker_has_message(&tracker, 101, "direct"));

    DeliveryInFlightSlot slot = {0};
    assert(delivery_tracker_get_slot(&tracker, 101, "direct", &slot) == DELIVERY_ERR_NOT_FOUND);

    printf("PASS\n");
}

static void test_delivery_tracker_add_and_duplicate(void)
{
    printf("2. test_delivery_tracker_add_and_duplicate: thêm tin nhắn và chống trùng in-flight... ");
    DeliveryTracker tracker;
    delivery_tracker_init(&tracker);

    /* Thêm tin nhắn hợp lệ */
    DeliveryResult res = delivery_tracker_add(&tracker, 101, "direct", 1);
    assert(res == DELIVERY_OK);
    assert(delivery_tracker_count(&tracker) == 1);
    assert(delivery_tracker_available_slots(&tracker) == CHAT_DELIVERY_INFLIGHT_MAX_SLOTS - 1);
    assert(delivery_tracker_has_message(&tracker, 101, "direct"));
    assert(!delivery_tracker_has_message(&tracker, 102, "direct"));
    assert(!delivery_tracker_has_message(&tracker, 101, "group"));

    /* Kiểm tra trạng thái ban đầu là QUEUED */
    DeliveryInFlightSlot slot = {0};
    assert(delivery_tracker_get_slot(&tracker, 101, "direct", &slot) == DELIVERY_OK);
    assert(slot.message_id == 101);
    assert(strcmp(slot.scope, "direct") == 0);
    assert(slot.state == DELIVERY_SLOT_QUEUED);
    assert(slot.attempts == 1);
    assert(slot.ack_deadline_ms == 0);

    /* Thử thêm trùng cùng (message_id, scope) -> bị từ chối */
    res = delivery_tracker_add(&tracker, 101, "direct", 1);
    assert(res == DELIVERY_ERR_ALREADY_INFLIGHT);
    assert(delivery_tracker_count(&tracker) == 1);

    /* Thêm cùng message_id nhưng khác scope ("group") -> cho phép */
    res = delivery_tracker_add(&tracker, 101, "group", 1);
    assert(res == DELIVERY_OK);
    assert(delivery_tracker_count(&tracker) == 2);
    assert(delivery_tracker_has_message(&tracker, 101, "group"));

    /* Thử tham số không hợp lệ */
    assert(delivery_tracker_add(&tracker, -1, "direct", 1) == DELIVERY_ERR_INVALID_ARGUMENT);
    assert(delivery_tracker_add(&tracker, 0, "direct", 1) == DELIVERY_ERR_INVALID_ARGUMENT);
    assert(delivery_tracker_add(&tracker, 102, NULL, 1) == DELIVERY_ERR_INVALID_ARGUMENT);
    assert(delivery_tracker_add(&tracker, 102, "direct", 0) == DELIVERY_ERR_INVALID_ARGUMENT);

    printf("PASS\n");
}

static void test_delivery_tracker_capacity_limit_32(void)
{
    printf("3. test_delivery_tracker_capacity_limit_32: kiểm tra trần 32 tin in-flight... ");
    DeliveryTracker tracker;
    delivery_tracker_init(&tracker);

    for (size_t i = 1; i <= CHAT_DELIVERY_INFLIGHT_MAX_SLOTS; ++i) {
        assert(!delivery_tracker_is_full(&tracker));
        DeliveryResult res = delivery_tracker_add(&tracker, (int64_t)i, "direct", 1);
        assert(res == DELIVERY_OK);
        assert(delivery_tracker_count(&tracker) == i);
        assert(delivery_tracker_available_slots(&tracker) == CHAT_DELIVERY_INFLIGHT_MAX_SLOTS - i);
    }

    assert(delivery_tracker_is_full(&tracker));
    assert(delivery_tracker_available_slots(&tracker) == 0);

    /* Thêm tin thứ 33 -> báo lỗi FULL */
    DeliveryResult res = delivery_tracker_add(&tracker, 999, "direct", 1);
    assert(res == DELIVERY_ERR_FULL);
    assert(delivery_tracker_count(&tracker) == CHAT_DELIVERY_INFLIGHT_MAX_SLOTS);

    printf("PASS\n");
}

static void test_delivery_tracker_mark_flushed(void)
{
    printf("4. test_delivery_tracker_mark_flushed: chuyển trạng thái AWAITING_ACK sau khi flush... ");
    DeliveryTracker tracker;
    delivery_tracker_init(&tracker);

    delivery_tracker_add(&tracker, 201, "direct", 1);
    delivery_tracker_add(&tracker, 202, "direct", 1);

    DeliveryInFlightSlot s1 = {0};
    delivery_tracker_get_slot(&tracker, 201, "direct", &s1);
    assert(s1.state == DELIVERY_SLOT_QUEUED);
    assert(s1.ack_deadline_ms == 0);

    /* Flush output tại thời điểm now_ms = 5000 */
    int64_t now_ms = 5000;
    delivery_tracker_mark_flushed(&tracker, now_ms);

    delivery_tracker_get_slot(&tracker, 201, "direct", &s1);
    assert(s1.state == DELIVERY_SLOT_AWAITING_ACK);
    assert(s1.ack_deadline_ms == now_ms + CHAT_DELIVERY_ACK_TIMEOUT_MS);
    assert(s1.ack_deadline_ms == 20000);

    DeliveryInFlightSlot s2 = {0};
    delivery_tracker_get_slot(&tracker, 202, "direct", &s2);
    assert(s2.state == DELIVERY_SLOT_AWAITING_ACK);
    assert(s2.ack_deadline_ms == 20000);

    /* Thêm tin thứ 3 sau khi flush: tin mới ở trạng thái QUEUED, không bị ảnh hưởng */
    delivery_tracker_add(&tracker, 203, "direct", 1);
    DeliveryInFlightSlot s3 = {0};
    delivery_tracker_get_slot(&tracker, 203, "direct", &s3);
    assert(s3.state == DELIVERY_SLOT_QUEUED);
    assert(s3.ack_deadline_ms == 0);

    printf("PASS\n");
}

static void test_delivery_tracker_on_ack_releases_slot(void)
{
    printf("5. test_delivery_tracker_on_ack_releases_slot: giải phóng slot khi nhận ACK... ");
    DeliveryTracker tracker;
    delivery_tracker_init(&tracker);

    delivery_tracker_add(&tracker, 301, "direct", 1);
    delivery_tracker_add(&tracker, 302, "direct", 1);
    delivery_tracker_add(&tracker, 303, "direct", 1);
    assert(delivery_tracker_count(&tracker) == 3);

    /* Nhận ACK cho tin 302 */
    bool ack_res = delivery_tracker_on_ack(&tracker, 302, "direct");
    assert(ack_res == true);
    assert(delivery_tracker_count(&tracker) == 2);
    assert(!delivery_tracker_has_message(&tracker, 302, "direct"));
    assert(delivery_tracker_has_message(&tracker, 301, "direct"));
    assert(delivery_tracker_has_message(&tracker, 303, "direct"));

    /* Nhận ACK lặp lại cho tin 302 -> trả về false (không còn in-flight) */
    ack_res = delivery_tracker_on_ack(&tracker, 302, "direct");
    assert(ack_res == false);
    assert(delivery_tracker_count(&tracker) == 2);

    /* Nhận ACK sai scope -> không xóa nhầm */
    ack_res = delivery_tracker_on_ack(&tracker, 301, "group");
    assert(ack_res == false);
    assert(delivery_tracker_count(&tracker) == 2);

    /* Slot đã được giải phóng có thể dùng lại cho tin mới */
    DeliveryResult add_res = delivery_tracker_add(&tracker, 304, "direct", 1);
    assert(add_res == DELIVERY_OK);
    assert(delivery_tracker_count(&tracker) == 3);
    assert(delivery_tracker_has_message(&tracker, 304, "direct"));

    printf("PASS\n");
}

static void test_delivery_tracker_timeout_and_retry_attempts(void)
{
    printf("6. test_delivery_tracker_timeout_and_retry_attempts: kiểm tra quá hạn và tăng số lần thử... ");
    DeliveryTracker tracker;
    delivery_tracker_init(&tracker);

    delivery_tracker_add(&tracker, 401, "direct", 1);
    delivery_tracker_mark_flushed(&tracker, 10000); /* Deadline = 25000 */

    /* Trước hạn chót: không có slot hết hạn */
    DeliveryInFlightSlot expired[4];
    bool has_fatal = false;
    size_t exp_count = delivery_tracker_collect_expired(&tracker, 24999, expired, 4, &has_fatal);
    assert(exp_count == 0);
    assert(!has_fatal);

    /* Đúng mốc hạn chót (now = 25000) */
    exp_count = delivery_tracker_collect_expired(&tracker, 25000, expired, 4, &has_fatal);
    assert(exp_count == 1);
    assert(expired[0].message_id == 401);
    assert(expired[0].attempts == 1);
    assert(!has_fatal); /* attempts=1 < 3, chưa fatal */

    /* Chuẩn bị retry lần 2: cập nhật state về QUEUED và attempts = 2 */
    bool upd_res = delivery_tracker_update_for_retry(&tracker, 401, "direct", 2);
    assert(upd_res == true);

    DeliveryInFlightSlot s1 = {0};
    delivery_tracker_get_slot(&tracker, 401, "direct", &s1);
    assert(s1.state == DELIVERY_SLOT_QUEUED);
    assert(s1.attempts == 2);
    assert(s1.ack_deadline_ms == 0);

    /* Flush frame retry tại now = 26000 -> Deadline mới = 41000 */
    delivery_tracker_mark_flushed(&tracker, 26000);
    delivery_tracker_get_slot(&tracker, 401, "direct", &s1);
    assert(s1.state == DELIVERY_SLOT_AWAITING_ACK);
    assert(s1.ack_deadline_ms == 41000);

    /* Quá hạn lần 2 tại now = 41000 */
    exp_count = delivery_tracker_collect_expired(&tracker, 41000, expired, 4, &has_fatal);
    assert(exp_count == 1);
    assert(expired[0].attempts == 2);
    assert(!has_fatal); /* attempts=2 < 3, vẫn chưa fatal */

    printf("PASS\n");
}

static void test_delivery_tracker_fatal_timeout_after_3_attempts(void)
{
    printf("7. test_delivery_tracker_fatal_timeout_after_3_attempts: phát hiện quá hạn sau 3 lần gửi (T37)... ");
    DeliveryTracker tracker;
    delivery_tracker_init(&tracker);

    /* Giả lập tin nhắn đã retry lần thứ 3 (attempts = 3) */
    delivery_tracker_add(&tracker, 501, "direct", 1);
    delivery_tracker_update_for_retry(&tracker, 501, "direct", 3);
    delivery_tracker_mark_flushed(&tracker, 50000); /* Deadline = 65000 */

    /* Tại now = 65000: hết hạn sau 3 lần gửi */
    DeliveryInFlightSlot expired[4];
    bool has_fatal = false;
    size_t exp_count = delivery_tracker_collect_expired(&tracker, 65000, expired, 4, &has_fatal);
    assert(exp_count == 1);
    assert(expired[0].message_id == 501);
    assert(expired[0].attempts == 3);
    assert(has_fatal == true); /* Yêu cầu đóng kết nối recipient để bảo vệ tài nguyên */

    printf("PASS\n");
}

static void test_delivery_tracker_clear(void)
{
    printf("8. test_delivery_tracker_clear: dọn dẹp toàn bộ slot khi disconnect... ");
    DeliveryTracker tracker;
    delivery_tracker_init(&tracker);

    for (int64_t i = 1; i <= 10; ++i) {
        delivery_tracker_add(&tracker, i, "direct", 1);
    }
    assert(delivery_tracker_count(&tracker) == 10);

    delivery_tracker_clear(&tracker);
    assert(delivery_tracker_count(&tracker) == 0);
    assert(delivery_tracker_available_slots(&tracker) == CHAT_DELIVERY_INFLIGHT_MAX_SLOTS);
    assert(!delivery_tracker_is_full(&tracker));
    assert(!delivery_tracker_has_message(&tracker, 1, "direct"));

    printf("PASS\n");
}

int main(void)
{
    puts("=== Chạy kiểm thử Module Delivery Tracker (M6.1) ===");
    test_delivery_tracker_init_and_empty();
    test_delivery_tracker_add_and_duplicate();
    test_delivery_tracker_capacity_limit_32();
    test_delivery_tracker_mark_flushed();
    test_delivery_tracker_on_ack_releases_slot();
    test_delivery_tracker_timeout_and_retry_attempts();
    test_delivery_tracker_fatal_timeout_after_3_attempts();
    test_delivery_tracker_clear();
    puts("=== Hoàn tất: 8/8 test cases của Module Delivery Tracker (M6.1) thành công! ===");
    return EXIT_SUCCESS;
}
