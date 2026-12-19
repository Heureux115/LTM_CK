#ifndef TCP_CHAT_GUI_BRIDGE_H
#define TCP_CHAT_GUI_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * Callback nhận sự kiện từ luồng mạng C11.
 * Lưu ý: Hàm này được gọi từ luồng worker mạng; lớp UI (main.c) PHẢI đẩy
 * dữ liệu sang GTK Main Thread bằng g_idle_add_full() trước khi chạm vào widget.
 *
 * event_json là chuỗi JSON UTF-8 hợp lệ kết thúc bằng '\0'.
 */
typedef void (*GuiBridgeEventFn)(void *user_data, const char *event_json);

typedef struct GuiBridge GuiBridge;

/* Khởi tạo luồng worker mạng non-blocking và đường ống đánh thức nội bộ. */
GuiBridge *gui_bridge_create(GuiBridgeEventFn on_event, void *user_data);

/* Dừng luồng mạng an toàn, đóng socket và giải phóng toàn bộ bộ đệm. */
void gui_bridge_destroy(GuiBridge *bridge);

/* Yêu cầu kết nối non-blocking tới host:port (tự động kiểm tra connection.ready). */
bool gui_bridge_connect(GuiBridge *bridge, const char *host, uint16_t port);

/* Ngắt kết nối TCP hiện tại theo yêu cầu từ phía người dùng. */
bool gui_bridge_disconnect(GuiBridge *bridge);

/* Xếp một chuỗi JSON request vào hàng đợi gửi non-blocking (đóng khung 4-byte BE tự động). */
bool gui_bridge_send_json(GuiBridge *bridge, const char *json_body, bool contains_secret);

#endif /* TCP_CHAT_GUI_BRIDGE_H */
