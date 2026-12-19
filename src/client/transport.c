#define _POSIX_C_SOURCE 200809L

#include "client/transport.h"

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netdb.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "shared/frame.h"
#include "shared/limits.h"
#include "shared/protocol.h"

#define CLIENT_STDIN_BUFFER_BYTES 8192u

static void secure_wipe_bytes(void *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }
    volatile unsigned char *p = (volatile unsigned char *)buf;
    while (len-- > 0) {
        *p++ = 0;
    }
}

static bool monotonic_milliseconds(int64_t *milliseconds)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return false;
    }
    *milliseconds = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    return true;
}

static ClientTransportResult check_deadline(int64_t deadline_ms)
{
    int64_t now_ms;
    if (!monotonic_milliseconds(&now_ms)) {
        return CLIENT_TRANSPORT_IO_ERROR;
    }
    return now_ms < deadline_ms ? CLIENT_TRANSPORT_OK : CLIENT_TRANSPORT_TIMEOUT;
}

static ClientTransportResult wait_for_socket(int socket_fd, short requested_events,
                                              int64_t deadline_ms)
{
    struct pollfd socket_poll = {.fd = socket_fd, .events = requested_events};
    for (;;) {
        int64_t now_ms;
        if (!monotonic_milliseconds(&now_ms)) {
            return CLIENT_TRANSPORT_IO_ERROR;
        }
        if (now_ms >= deadline_ms) {
            return CLIENT_TRANSPORT_TIMEOUT;
        }
        /* EINTR hoặc một byte mới không được đặt lại đồng hồ 5 giây. */
        int ready_count = poll(&socket_poll, 1, (int)(deadline_ms - now_ms));
        if (ready_count == -1 && errno == EINTR) {
            continue;
        }
        if (ready_count == -1) {
            return CLIENT_TRANSPORT_IO_ERROR;
        }
        if (ready_count == 0) {
            return CLIENT_TRANSPORT_TIMEOUT;
        }
        if (socket_poll.revents & requested_events) {
            return CLIENT_TRANSPORT_OK;
        }
        return CLIENT_TRANSPORT_IO_ERROR;
    }
}

static ClientTransportResult connect_to_server(const char *host, uint16_t port,
                                                int64_t deadline_ms, int *socket_fd)
{
    if (socket_fd == NULL || host == NULL || host[0] == '\0' || port == 0) {
        return CLIENT_TRANSPORT_CONNECT_ERROR;
    }
    *socket_fd = -1;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || res == NULL) {
        return CLIENT_TRANSPORT_CONNECT_ERROR;
    }

    ClientTransportResult last_err = CLIENT_TRANSPORT_CONNECT_ERROR;
    for (struct addrinfo *rp = res; rp != NULL; rp = rp->ai_next) {
        int fd = socket(rp->ai_family, rp->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC,
                        rp->ai_protocol);
        if (fd == -1) {
            continue;
        }

        /* connect() có thể chưa xong ngay; POLLOUT và SO_ERROR xác nhận kết quả. */
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == -1) {
            if (errno != EINPROGRESS) {
                close(fd);
                continue;
            }
            ClientTransportResult wait_result = wait_for_socket(fd, POLLOUT, deadline_ms);
            if (wait_result != CLIENT_TRANSPORT_OK) {
                close(fd);
                last_err = wait_result;
                if (wait_result == CLIENT_TRANSPORT_TIMEOUT) {
                    break;
                }
                continue;
            }
        }

        int socket_error = 0;
        socklen_t error_size = sizeof(socket_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_size) == -1 ||
            socket_error != 0) {
            close(fd);
            continue;
        }

        *socket_fd = fd;
        freeaddrinfo(res);
        return CLIENT_TRANSPORT_OK;
    }

    freeaddrinfo(res);
    return last_err;
}

static ClientTransportResult send_frame(int socket_fd, const ByteBuffer *frame,
                                         int64_t deadline_ms)
{
    size_t sent_total = 0;
    while (sent_total < frame->length) {
        ClientTransportResult time_result = check_deadline(deadline_ms);
        if (time_result != CLIENT_TRANSPORT_OK) {
            return time_result;
        }
        ssize_t sent = send(socket_fd, frame->data + sent_total,
                            frame->length - sent_total, MSG_NOSIGNAL);
        if (sent > 0) {
            sent_total += (size_t)sent;
            continue;
        }
        if (sent == -1 && errno == EINTR) {
            continue;
        }
        if (sent == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            ClientTransportResult wait_result = wait_for_socket(socket_fd, POLLOUT,
                                                                 deadline_ms);
            if (wait_result == CLIENT_TRANSPORT_OK) {
                continue;
            }
            return wait_result;
        }
        return CLIENT_TRANSPORT_IO_ERROR;
    }
    return CLIENT_TRANSPORT_OK;
}

static ClientTransportResult receive_frame_buffered(int socket_fd, int64_t deadline_ms,
                                                    ByteBuffer *input, ByteBuffer *reply)
{
    if (input == NULL || input->data == NULL || reply == NULL) {
        return CLIENT_TRANSPORT_ALLOCATION_ERROR;
    }

    ClientTransportResult result = CLIENT_TRANSPORT_OK;
    for (;;) {
        result = check_deadline(deadline_ms);
        if (result != CLIENT_TRANSPORT_OK) {
            break;
        }
        FrameView view = {0};
        FrameResult frame_result = frame_peek(input, &view);
        if (frame_result == FRAME_OK) {
            char ping_nonce[CHAT_HEARTBEAT_NONCE_HEX_LEN + 1];
            if (protocol_parse_heartbeat_ping(view.body, view.length, ping_nonce) == PROTOCOL_OK) {
                /* Tự động phản hồi heartbeat.pong rồi tiếp tục chờ response nghiệp vụ. */
                ByteBuffer pong_frame = {0};
                if (buffer_init(&pong_frame, 256) != BUFFER_OK ||
                    protocol_encode_heartbeat_pong(ping_nonce, &pong_frame) != PROTOCOL_OK) {
                    buffer_destroy(&pong_frame);
                    result = CLIENT_TRANSPORT_ALLOCATION_ERROR;
                    break;
                }
                result = send_frame(socket_fd, &pong_frame, deadline_ms);
                buffer_destroy(&pong_frame);
                if (result != CLIENT_TRANSPORT_OK) {
                    break;
                }
                if (frame_consume(input) != FRAME_OK) {
                    result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
                    break;
                }
                continue;
            }
            if (buffer_init(reply, view.length) != BUFFER_OK ||
                buffer_append(reply, view.body, view.length) != BUFFER_OK) {
                result = CLIENT_TRANSPORT_ALLOCATION_ERROR;
                break;
            }
            if (frame_consume(input) != FRAME_OK) {
                result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
            }
            break;
        }
        if (frame_result != FRAME_NEED_MORE || input->length == input->capacity) {
            result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
            break;
        }

        unsigned char chunk[4096];
        size_t available = input->capacity - input->length;
        size_t read_size = available < sizeof(chunk) ? available : sizeof(chunk);
        ssize_t received = recv(socket_fd, chunk, read_size, 0);
        if (received > 0) {
            if (buffer_append(input, chunk, (size_t)received) != BUFFER_OK) {
                result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
                break;
            }
            continue;
        }
        if (received == -1 && errno == EINTR) {
            continue;
        }
        if (received == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            result = wait_for_socket(socket_fd, POLLIN, deadline_ms);
            if (result == CLIENT_TRANSPORT_OK) {
                continue;
            }
            break;
        }
        result = CLIENT_TRANSPORT_IO_ERROR;
        break;
    }

    if (result != CLIENT_TRANSPORT_OK) {
        buffer_destroy(reply);
    }
    return result;
}

ClientTransportResult client_roundtrip_to(const char *host, uint16_t port,
                                           const char *body, size_t length,
                                           int timeout_ms, ByteBuffer *reply)
{
    if (host == NULL || port == 0 || timeout_ms <= 0 || body == NULL ||
        reply == NULL || length == 0 ||
        length > CHAT_MAX_FRAME_BODY_BYTES || reply->data != NULL ||
        reply->length != 0 || reply->capacity != 0) {
        return CLIENT_TRANSPORT_INVALID_BODY;
    }

    int64_t start_ms;
    if (!monotonic_milliseconds(&start_ms)) {
        return CLIENT_TRANSPORT_IO_ERROR;
    }
    int64_t deadline_ms = start_ms + timeout_ms;

    ByteBuffer frame = {0};
    if (buffer_init(&frame, CHAT_FRAME_HEADER_BYTES + length) != BUFFER_OK) {
        return CLIENT_TRANSPORT_ALLOCATION_ERROR;
    }
    if (frame_encode(&frame, body, length) != FRAME_OK) {
        buffer_destroy(&frame);
        return CLIENT_TRANSPORT_INVALID_BODY;
    }

    ByteBuffer input = {0};
    if (buffer_init(&input, CHAT_INPUT_BUFFER_CAPACITY) != BUFFER_OK) {
        buffer_destroy(&frame);
        return CLIENT_TRANSPORT_ALLOCATION_ERROR;
    }

    int socket_fd = -1;
    ClientTransportResult result = connect_to_server(host, port, deadline_ms, &socket_fd);
    if (result == CLIENT_TRANSPORT_OK) {
        ByteBuffer ready = {0};
        /* Client phải kiểm tra ready/version trước khi gửi byte request đầu tiên. */
        result = receive_frame_buffered(socket_fd, deadline_ms, &input, &ready);
        if (result == CLIENT_TRANSPORT_OK &&
            protocol_validate_ready_event(ready.data, ready.length) != PROTOCOL_OK) {
            result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
        }
        buffer_destroy(&ready);
    }
    if (result == CLIENT_TRANSPORT_OK) {
        result = send_frame(socket_fd, &frame, deadline_ms);
    }
    if (result == CLIENT_TRANSPORT_OK) {
        result = receive_frame_buffered(socket_fd, deadline_ms, &input, reply);
    }

    if (socket_fd != -1) {
        close(socket_fd);
    }
    buffer_destroy(&input);
    buffer_destroy(&frame);
    return result;
}

ClientTransportResult client_roundtrip(const char *body, size_t length, ByteBuffer *reply)
{
    return client_roundtrip_to(CHAT_DEFAULT_HOST, CHAT_DEFAULT_PORT, body, length,
                               CHAT_CLIENT_ROUNDTRIP_TIMEOUT_MS, reply);
}

static bool extract_line(ByteBuffer *buf, char *line_out, size_t max_out)
{
    if (buf == NULL || buf->length == 0 || line_out == NULL || max_out == 0) {
        return false;
    }
    size_t newline_pos = 0;
    bool found = false;
    for (size_t i = 0; i < buf->length; ++i) {
        if (buf->data[i] == '\n') {
            newline_pos = i;
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }
    size_t copy_len = newline_pos;
    if (copy_len > 0 && buf->data[copy_len - 1] == '\r') {
        --copy_len;
    }
    if (copy_len >= max_out) {
        copy_len = max_out - 1;
    }
    memcpy(line_out, buf->data, copy_len);
    line_out[copy_len] = '\0';
    buffer_consume(buf, newline_pos + 1);
    return true;
}

static void sanitize_terminal_text(const char *src, size_t len,
                                   char *dst, size_t dst_size,
                                   bool allow_newlines)
{
    if (dst == NULL || dst_size == 0) {
        return;
    }
    if (src == NULL || len == 0) {
        dst[0] = '\0';
        return;
    }
    size_t out = 0;
    for (size_t i = 0; i < len && out + 1 < dst_size; ++i) {
        unsigned char c = (unsigned char)src[i];
        /* Chặn chuỗi điều khiển UTF-8 C1 (U+0080..U+009F -> 0xC2 0x80..0x9F) */
        if (c == 0xC2u && i + 1 < len) {
            unsigned char next = (unsigned char)src[i + 1];
            if (next >= 0x80u && next <= 0x9Fu) {
                dst[out++] = '?';
                ++i;
                continue;
            }
        }
        if (c == '\t' || (allow_newlines && c == '\n')) {
            dst[out++] = (char)c;
        } else if (c < 0x20u || c == 0x7Fu) {
            dst[out++] = '?';
        } else {
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
}

static void sanitize_cstr(const char *src, char *dst, size_t dst_size, bool allow_newlines)
{
    if (src == NULL) {
        if (dst != NULL && dst_size > 0) {
            dst[0] = '\0';
        }
        return;
    }
    sanitize_terminal_text(src, strlen(src), dst, dst_size, allow_newlines);
}

static void dprintf_sanitized_frame(int out_fd, const unsigned char *body, size_t length)
{
    char stack_buf[4096];
    if (length + 1 <= sizeof(stack_buf)) {
        sanitize_terminal_text((const char *)body, length, stack_buf, sizeof(stack_buf), false);
        dprintf(out_fd, "< %s\n", stack_buf);
        return;
    }
    char *heap_buf = (char *)malloc(length + 1);
    if (heap_buf == NULL) {
        return;
    }
    sanitize_terminal_text((const char *)body, length, heap_buf, length + 1, false);
    dprintf(out_fd, "< %s\n", heap_buf);
    free(heap_buf);
}

static ClientTransportResult send_json_request(int socket_fd, const char *json_body, int64_t deadline_ms)
{
    size_t len = strlen(json_body);
    ByteBuffer frame = {0};
    if (buffer_init(&frame, CHAT_FRAME_HEADER_BYTES + len) != BUFFER_OK) {
        return CLIENT_TRANSPORT_ALLOCATION_ERROR;
    }
    if (frame_encode(&frame, json_body, len) != FRAME_OK) {
        buffer_destroy(&frame);
        return CLIENT_TRANSPORT_INVALID_BODY;
    }
    ClientTransportResult res = send_frame(socket_fd, &frame, deadline_ms);
    secure_wipe_bytes(frame.data, frame.capacity);
    buffer_destroy(&frame);
    return res;
}

/* Tạo và gửi request JSON an toàn qua cJSON (tự động escape và che mật khẩu trên output). */
static ClientTransportResult build_and_send_request(int socket_fd,
                                                    int out_fd,
                                                    uint64_t *next_request_id,
                                                    const char *type,
                                                    cJSON *data,
                                                    bool redact_password)
{
    if (data == NULL) {
        return CLIENT_TRANSPORT_ALLOCATION_ERROR;
    }
    cJSON *env = cJSON_CreateObject();
    if (env == NULL) {
        cJSON_Delete(data);
        return CLIENT_TRANSPORT_ALLOCATION_ERROR;
    }

    char req_id_str[32];
    snprintf(req_id_str, sizeof(req_id_str), "%" PRIu64, (*next_request_id)++);

    if (cJSON_AddNumberToObject(env, "v", 1) == NULL ||
        cJSON_AddStringToObject(env, "kind", "request") == NULL ||
        cJSON_AddStringToObject(env, "type", type) == NULL ||
        cJSON_AddStringToObject(env, "request_id", req_id_str) == NULL ||
        !cJSON_AddItemToObject(env, "data", data)) {
        cJSON_Delete(data);
        cJSON_Delete(env);
        return CLIENT_TRANSPORT_ALLOCATION_ERROR;
    }

    char *wire_json = cJSON_PrintUnformatted(env);
    if (wire_json == NULL) {
        cJSON_Delete(env);
        return CLIENT_TRANSPORT_ALLOCATION_ERROR;
    }

    if (redact_password) {
        cJSON *pw_item = cJSON_GetObjectItemCaseSensitive(data, "password");
        if (cJSON_IsString(pw_item) && pw_item->valuestring != NULL) {
            secure_wipe_bytes(pw_item->valuestring, strlen(pw_item->valuestring));
        }
        cJSON_ReplaceItemInObjectCaseSensitive(data, "password", cJSON_CreateString("***"));
        char *display_json = cJSON_PrintUnformatted(env);
        if (display_json != NULL) {
            dprintf(out_fd, "> %s\n", display_json);
            cJSON_free(display_json);
        }
    } else {
        dprintf(out_fd, "> %s\n", wire_json);
    }

    int64_t send_now = 0;
    monotonic_milliseconds(&send_now);
    ClientTransportResult res = send_json_request(socket_fd, wire_json, send_now + 5000);
    if (redact_password) {
        secure_wipe_bytes(wire_json, strlen(wire_json));
    }
    cJSON_free(wire_json);
    cJSON_Delete(env);
    return res;
}

static bool generate_client_msg_id(char *out_hex, size_t out_size)
{
    if (out_hex == NULL || out_size < CHAT_CLIENT_MSG_ID_HEX_LEN + 1) {
        return false;
    }
    if (protocol_generate_nonce_hex(out_hex, out_size)) {
        return true;
    }
    static uint64_t fallback_seq = 0;
    struct timespec rt = {0}, mt = {0};
    clock_gettime(CLOCK_REALTIME, &rt);
    clock_gettime(CLOCK_MONOTONIC, &mt);
    uint64_t a = ((uint64_t)rt.tv_sec << 32) ^ (uint64_t)rt.tv_nsec ^ (uint64_t)getpid();
    uint64_t b = ((uint64_t)mt.tv_sec << 32) ^ (uint64_t)mt.tv_nsec ^ (++fallback_seq * 0x9e3779b97f4a7c15ULL);
    snprintf(out_hex, out_size, "%016" PRIx64 "%016" PRIx64, a, b);
    return true;
}

static bool read_hidden_password(int in_fd, int out_fd, char *pw_out, size_t pw_size)
{
    if (pw_out == NULL || pw_size == 0 || !isatty(in_fd)) {
        return false;
    }
    struct termios old_term, new_term;
    bool term_changed = false;
    if (tcgetattr(in_fd, &old_term) == 0) {
        new_term = old_term;
        new_term.c_lflag &= (tcflag_t)~ECHO;
        if (tcsetattr(in_fd, TCSANOW, &new_term) == 0) {
            term_changed = true;
        }
    }
    dprintf(out_fd, "Password: ");
    size_t pos = 0;
    bool got_newline = false;
    char ch = '\0';
    while (read(in_fd, &ch, 1) == 1) {
        if (ch == '\n') {
            got_newline = true;
            break;
        }
        if (ch == '\r') {
            continue;
        }
        if (pos + 1 < pw_size) {
            pw_out[pos++] = ch;
        }
    }
    pw_out[pos] = '\0';
    secure_wipe_bytes(&ch, 1);
    if (term_changed) {
        (void)tcsetattr(in_fd, TCSANOW, &old_term);
        dprintf(out_fd, "\n");
    }
    return got_newline && pos > 0;
}

/* Tách đối số dạng "<arg1> [phần còn lại]" */
static bool split_two_tokens_preserve_rest(const char *args,
                                           char *first_out, size_t first_size,
                                           const char **rest_out)
{
    while (*args == ' ' || *args == '\t') {
        ++args;
    }
    if (*args == '\0') {
        return false;
    }
    const char *sp = args;
    while (*sp != '\0' && *sp != ' ' && *sp != '\t') {
        ++sp;
    }
    size_t len = (size_t)(sp - args);
    if (len == 0 || len >= first_size) {
        return false;
    }
    memcpy(first_out, args, len);
    first_out[len] = '\0';
    while (*sp == ' ' || *sp == '\t') {
        ++sp;
    }
    *rest_out = sp;
    return true;
}

static bool process_server_frames(int socket_fd,
                                  int out_fd,
                                  ByteBuffer *socket_input,
                                  uint64_t *next_request_id,
                                  int64_t *dedup_cache,
                                  size_t *dedup_count,
                                  size_t *dedup_head,
                                  int64_t *group_dedup_cache,
                                  size_t *group_dedup_count,
                                  size_t *group_dedup_head,
                                  char *active_chat_peer_id,
                                  char *active_group_id,
                                  bool *running,
                                  ClientTransportResult *out_result)
{
    FrameView view = {0};
    FrameResult peek_rc;
    while ((peek_rc = frame_peek(socket_input, &view)) == FRAME_OK) {
        char ping_nonce[CHAT_HEARTBEAT_NONCE_HEX_LEN + 1];
        if (protocol_parse_heartbeat_ping(view.body, view.length, ping_nonce) == PROTOCOL_OK) {
            ByteBuffer pong_frame = {0};
            if (buffer_init(&pong_frame, 256) == BUFFER_OK &&
                protocol_encode_heartbeat_pong(ping_nonce, &pong_frame) == PROTOCOL_OK) {
                int64_t pong_now = 0;
                monotonic_milliseconds(&pong_now);
                send_frame(socket_fd, &pong_frame, pong_now + 5000);
            }
            buffer_destroy(&pong_frame);
            dprintf(out_fd, "[Heartbeat] Responded pong (%s)\n", ping_nonce);
            frame_consume(socket_input);
            continue;
        }

        dprintf_sanitized_frame(out_fd, view.body, view.length);

        cJSON *doc = cJSON_ParseWithLength((const char *)view.body, view.length);
        if (doc == NULL || !cJSON_IsObject(doc)) {
            cJSON_Delete(doc);
            *out_result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
            *running = false;
            return false;
        }

        const cJSON *kind = cJSON_GetObjectItemCaseSensitive(doc, "kind");
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(doc, "type");
        const cJSON *ok = cJSON_GetObjectItemCaseSensitive(doc, "ok");
        const cJSON *data = cJSON_GetObjectItemCaseSensitive(doc, "data");

        if (!cJSON_IsString(kind) || kind->valuestring == NULL ||
            !cJSON_IsString(type) || type->valuestring == NULL) {
            cJSON_Delete(doc);
            *out_result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
            *running = false;
            return false;
        }

        const char *kind_str = kind->valuestring;
        const char *type_str = type->valuestring;

        if (strcmp(kind_str, "response") == 0 &&
            strcmp(type_str, "connection.close") == 0 &&
            cJSON_IsTrue(ok)) {
            *running = false;
        } else if (strcmp(kind_str, "response") == 0 &&
                   strcmp(type_str, "auth.logout") == 0 &&
                   cJSON_IsTrue(ok)) {
            active_chat_peer_id[0] = '\0';
            active_group_id[0] = '\0';
            *running = false;
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "direct.message") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *mid_item = cJSON_GetObjectItemCaseSensitive(data, "message_id");
            const cJSON *text_item = cJSON_GetObjectItemCaseSensitive(data, "text");
            const cJSON *sender_obj = cJSON_GetObjectItemCaseSensitive(data, "sender");
            const cJSON *sname_item = cJSON_IsObject(sender_obj) ? cJSON_GetObjectItemCaseSensitive(sender_obj, "username") : NULL;
            const cJSON *sid_item = cJSON_IsObject(sender_obj) ? cJSON_GetObjectItemCaseSensitive(sender_obj, "user_id") : NULL;

            if (cJSON_IsString(mid_item) && mid_item->valuestring != NULL) {
                const char *mid_str = mid_item->valuestring;
                char *endptr = NULL;
                long long mid_val = strtoll(mid_str, &endptr, 10);

                bool already_received = false;
                for (size_t di = 0; di < *dedup_count; ++di) {
                    if (dedup_cache[di] == (int64_t)mid_val) {
                        already_received = true;
                        break;
                    }
                }

                if (!already_received) {
                    if (*dedup_count < 1024) {
                        dedup_cache[(*dedup_count)++] = (int64_t)mid_val;
                    } else {
                        dedup_cache[*dedup_head] = (int64_t)mid_val;
                        *dedup_head = (*dedup_head + 1) % 1024;
                    }

                    char safe_sender[64], safe_sid[32], safe_text[CHAT_MESSAGE_BODY_MAX_BYTES + 1];
                    sanitize_cstr((cJSON_IsString(sname_item) && sname_item->valuestring) ? sname_item->valuestring : "Unknown",
                                  safe_sender, sizeof(safe_sender), false);
                    sanitize_cstr((cJSON_IsString(sid_item) && sid_item->valuestring) ? sid_item->valuestring : "?",
                                  safe_sid, sizeof(safe_sid), false);
                    sanitize_cstr((cJSON_IsString(text_item) && text_item->valuestring) ? text_item->valuestring : "",
                                  safe_text, sizeof(safe_text), true);

                    dprintf(out_fd, "[Message from %s (%s)]: %s\n", safe_sender, safe_sid, safe_text);
                }

                /* Tự động gửi delivery.ack theo spec Q03 và mục 7 */
                cJSON *ack_data = cJSON_CreateObject();
                cJSON *msgs_arr = cJSON_CreateArray();
                cJSON *ack_elem = cJSON_CreateObject();
                if (ack_data != NULL && msgs_arr != NULL && ack_elem != NULL) {
                    cJSON_AddStringToObject(ack_elem, "scope", "direct");
                    cJSON_AddStringToObject(ack_elem, "message_id", mid_str);
                    cJSON_AddItemToArray(msgs_arr, ack_elem);
                    cJSON_AddItemToObject(ack_data, "messages", msgs_arr);
                    build_and_send_request(socket_fd, out_fd, next_request_id,
                                           "delivery.ack", ack_data, false);
                    char safe_mid[32];
                    sanitize_cstr(mid_str, safe_mid, sizeof(safe_mid), false);
                    dprintf(out_fd, "[Auto-ACK] Sent delivery.ack for message_id %s\n", safe_mid);
                } else {
                    cJSON_Delete(ack_elem);
                    cJSON_Delete(msgs_arr);
                    cJSON_Delete(ack_data);
                }
            }
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "group.message") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *mid_item = cJSON_GetObjectItemCaseSensitive(data, "message_id");
            const cJSON *text_item = cJSON_GetObjectItemCaseSensitive(data, "text");
            const cJSON *gid_item = cJSON_GetObjectItemCaseSensitive(data, "group_id");
            const cJSON *gname_item = cJSON_GetObjectItemCaseSensitive(data, "group_name");
            const cJSON *sender_obj = cJSON_GetObjectItemCaseSensitive(data, "sender");
            const cJSON *sname_item = cJSON_IsObject(sender_obj) ? cJSON_GetObjectItemCaseSensitive(sender_obj, "username") : NULL;
            const cJSON *sid_item = cJSON_IsObject(sender_obj) ? cJSON_GetObjectItemCaseSensitive(sender_obj, "user_id") : NULL;

            if (cJSON_IsString(mid_item) && mid_item->valuestring != NULL) {
                const char *mid_str = mid_item->valuestring;
                char *endptr = NULL;
                long long mid_val = strtoll(mid_str, &endptr, 10);

                bool already_received = false;
                for (size_t di = 0; di < *group_dedup_count; ++di) {
                    if (group_dedup_cache[di] == (int64_t)mid_val) {
                        already_received = true;
                        break;
                    }
                }

                if (!already_received) {
                    if (*group_dedup_count < 1024) {
                        group_dedup_cache[(*group_dedup_count)++] = (int64_t)mid_val;
                    } else {
                        group_dedup_cache[*group_dedup_head] = (int64_t)mid_val;
                        *group_dedup_head = (*group_dedup_head + 1) % 1024;
                    }

                    char safe_gname[CHAT_GROUP_NAME_MAX_BYTES + 1];
                    char safe_gid[32], safe_sender[64], safe_sid[32];
                    char safe_text[CHAT_MESSAGE_BODY_MAX_BYTES + 1];
                    sanitize_cstr((cJSON_IsString(gname_item) && gname_item->valuestring) ? gname_item->valuestring : "Group",
                                  safe_gname, sizeof(safe_gname), false);
                    sanitize_cstr((cJSON_IsString(gid_item) && gid_item->valuestring) ? gid_item->valuestring : "?",
                                  safe_gid, sizeof(safe_gid), false);
                    sanitize_cstr((cJSON_IsString(sname_item) && sname_item->valuestring) ? sname_item->valuestring : "Unknown",
                                  safe_sender, sizeof(safe_sender), false);
                    sanitize_cstr((cJSON_IsString(sid_item) && sid_item->valuestring) ? sid_item->valuestring : "?",
                                  safe_sid, sizeof(safe_sid), false);
                    sanitize_cstr((cJSON_IsString(text_item) && text_item->valuestring) ? text_item->valuestring : "",
                                  safe_text, sizeof(safe_text), true);

                    dprintf(out_fd, "[Group %s (%s) from %s (%s)]: %s\n",
                            safe_gname, safe_gid, safe_sender, safe_sid, safe_text);
                }

                cJSON *ack_data = cJSON_CreateObject();
                cJSON *msgs_arr = cJSON_CreateArray();
                cJSON *ack_elem = cJSON_CreateObject();
                if (ack_data != NULL && msgs_arr != NULL && ack_elem != NULL) {
                    cJSON_AddStringToObject(ack_elem, "scope", "group");
                    cJSON_AddStringToObject(ack_elem, "message_id", mid_str);
                    cJSON_AddItemToArray(msgs_arr, ack_elem);
                    cJSON_AddItemToObject(ack_data, "messages", msgs_arr);
                    build_and_send_request(socket_fd, out_fd, next_request_id,
                                           "delivery.ack", ack_data, false);
                    char safe_mid[32];
                    sanitize_cstr(mid_str, safe_mid, sizeof(safe_mid), false);
                    dprintf(out_fd, "[Auto-ACK] Sent delivery.ack for group message_id %s\n", safe_mid);
                } else {
                    cJSON_Delete(ack_elem);
                    cJSON_Delete(msgs_arr);
                    cJSON_Delete(ack_data);
                }
            }
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "friend.request.received") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *req_obj = cJSON_GetObjectItemCaseSensitive(data, "request");
            const cJSON *src = cJSON_IsObject(req_obj) ? req_obj : data;
            const cJSON *rid = cJSON_GetObjectItemCaseSensitive(src, "friend_request_id");
            const cJSON *from_obj = cJSON_GetObjectItemCaseSensitive(src, "from");
            const cJSON *fname = cJSON_IsObject(from_obj) ? cJSON_GetObjectItemCaseSensitive(from_obj, "username") : NULL;
            char safe_rid[32], safe_from[64];
            sanitize_cstr((cJSON_IsString(rid) && rid->valuestring) ? rid->valuestring : "?", safe_rid, sizeof(safe_rid), false);
            sanitize_cstr((cJSON_IsString(fname) && fname->valuestring) ? fname->valuestring : "?", safe_from, sizeof(safe_from), false);
            dprintf(out_fd, "[Friend Request Received] request_id=%s, from=%s\n", safe_rid, safe_from);
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "friend.changed") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *act = cJSON_GetObjectItemCaseSensitive(data, "action");
            const cJSON *fr_obj = cJSON_GetObjectItemCaseSensitive(data, "friend");
            const cJSON *fname = cJSON_IsObject(fr_obj) ? cJSON_GetObjectItemCaseSensitive(fr_obj, "username") : NULL;
            const cJSON *fuid = cJSON_IsObject(fr_obj) ? cJSON_GetObjectItemCaseSensitive(fr_obj, "user_id") : NULL;
            char safe_act[32], safe_name[64], safe_uid[32];
            sanitize_cstr((cJSON_IsString(act) && act->valuestring) ? act->valuestring : "?", safe_act, sizeof(safe_act), false);
            sanitize_cstr((cJSON_IsString(fname) && fname->valuestring) ? fname->valuestring : "?", safe_name, sizeof(safe_name), false);
            sanitize_cstr((cJSON_IsString(fuid) && fuid->valuestring) ? fuid->valuestring : "?", safe_uid, sizeof(safe_uid), false);
            dprintf(out_fd, "[Friend Changed] action=%s, user=%s (%s)\n", safe_act, safe_name, safe_uid);
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "presence.changed") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *uid = cJSON_GetObjectItemCaseSensitive(data, "user_id");
            const cJSON *onl = cJSON_GetObjectItemCaseSensitive(data, "online");
            char safe_uid[32];
            sanitize_cstr((cJSON_IsString(uid) && uid->valuestring) ? uid->valuestring : "?", safe_uid, sizeof(safe_uid), false);
            dprintf(out_fd, "[Presence] user_id=%s is now %s\n", safe_uid, cJSON_IsTrue(onl) ? "online" : "offline");
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "group.invite.received") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *inv_obj = cJSON_GetObjectItemCaseSensitive(data, "invitation");
            const cJSON *src = cJSON_IsObject(inv_obj) ? inv_obj : data;
            const cJSON *invid = cJSON_GetObjectItemCaseSensitive(src, "invitation_id");
            const cJSON *gid = cJSON_GetObjectItemCaseSensitive(src, "group_id");
            const cJSON *gname = cJSON_GetObjectItemCaseSensitive(src, "group_name");
            const cJSON *inviter = cJSON_GetObjectItemCaseSensitive(src, "inviter");
            const cJSON *iname = cJSON_IsObject(inviter) ? cJSON_GetObjectItemCaseSensitive(inviter, "username") : NULL;
            char s_invid[32], s_gname[CHAT_GROUP_NAME_MAX_BYTES + 1], s_gid[32], s_iname[64];
            sanitize_cstr((cJSON_IsString(invid) && invid->valuestring) ? invid->valuestring : "?", s_invid, sizeof(s_invid), false);
            sanitize_cstr((cJSON_IsString(gname) && gname->valuestring) ? gname->valuestring : "?", s_gname, sizeof(s_gname), false);
            sanitize_cstr((cJSON_IsString(gid) && gid->valuestring) ? gid->valuestring : "?", s_gid, sizeof(s_gid), false);
            sanitize_cstr((cJSON_IsString(iname) && iname->valuestring) ? iname->valuestring : "?", s_iname, sizeof(s_iname), false);
            dprintf(out_fd, "[Group Invite Received] invitation_id=%s, group=%s (%s), inviter=%s\n",
                    s_invid, s_gname, s_gid, s_iname);
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "group.invite.resolved") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *invid = cJSON_GetObjectItemCaseSensitive(data, "invitation_id");
            const cJSON *st = cJSON_GetObjectItemCaseSensitive(data, "status");
            char s_invid[32], s_st[32];
            sanitize_cstr((cJSON_IsString(invid) && invid->valuestring) ? invid->valuestring : "?", s_invid, sizeof(s_invid), false);
            sanitize_cstr((cJSON_IsString(st) && st->valuestring) ? st->valuestring : "?", s_st, sizeof(s_st), false);
            dprintf(out_fd, "[Group Invite Resolved] invitation_id=%s, status=%s\n", s_invid, s_st);
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "group.member.changed") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *gid = cJSON_GetObjectItemCaseSensitive(data, "group_id");
            const cJSON *act = cJSON_GetObjectItemCaseSensitive(data, "action");
            if (act == NULL) {
                act = cJSON_GetObjectItemCaseSensitive(data, "change");
            }
            const cJSON *user_obj = cJSON_GetObjectItemCaseSensitive(data, "user");
            const cJSON *uid = cJSON_IsObject(user_obj) ?
                               cJSON_GetObjectItemCaseSensitive(user_obj, "user_id") :
                               cJSON_GetObjectItemCaseSensitive(data, "user_id");
            const cJSON *uname = cJSON_IsObject(user_obj) ?
                                 cJSON_GetObjectItemCaseSensitive(user_obj, "username") : NULL;
            char s_gid[32], s_uid[32], s_uname[64], s_act[32];
            sanitize_cstr((cJSON_IsString(gid) && gid->valuestring) ? gid->valuestring : "?", s_gid, sizeof(s_gid), false);
            sanitize_cstr((cJSON_IsString(uid) && uid->valuestring) ? uid->valuestring : "?", s_uid, sizeof(s_uid), false);
            sanitize_cstr((cJSON_IsString(uname) && uname->valuestring) ? uname->valuestring : "?", s_uname, sizeof(s_uname), false);
            sanitize_cstr((cJSON_IsString(act) && act->valuestring) ? act->valuestring : "?", s_act, sizeof(s_act), false);
            dprintf(out_fd, "[Group Member Changed] group_id=%s, user=%s (%s), action=%s\n",
                    s_gid, s_uname, s_uid, s_act);
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "group.owner.changed") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *gid = cJSON_GetObjectItemCaseSensitive(data, "group_id");
            const cJSON *noid = cJSON_GetObjectItemCaseSensitive(data, "new_owner_user_id");
            char s_gid[32], s_noid[32];
            sanitize_cstr((cJSON_IsString(gid) && gid->valuestring) ? gid->valuestring : "?", s_gid, sizeof(s_gid), false);
            sanitize_cstr((cJSON_IsString(noid) && noid->valuestring) ? noid->valuestring : "?", s_noid, sizeof(s_noid), false);
            dprintf(out_fd, "[Group Owner Changed] group_id=%s, new_owner_id=%s\n", s_gid, s_noid);
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "group.closed") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *gid = cJSON_GetObjectItemCaseSensitive(data, "group_id");
            const cJSON *gname = cJSON_GetObjectItemCaseSensitive(data, "group_name");
            const cJSON *buid = cJSON_GetObjectItemCaseSensitive(data, "by_user_id");
            char s_gname[CHAT_GROUP_NAME_MAX_BYTES + 1], s_gid[32], s_buid[32];
            sanitize_cstr((cJSON_IsString(gname) && gname->valuestring) ? gname->valuestring : "?", s_gname, sizeof(s_gname), false);
            sanitize_cstr((cJSON_IsString(gid) && gid->valuestring) ? gid->valuestring : "?", s_gid, sizeof(s_gid), false);
            sanitize_cstr((cJSON_IsString(buid) && buid->valuestring) ? buid->valuestring : "?", s_buid, sizeof(s_buid), false);
            dprintf(out_fd, "[Group Closed] Group %s (%s) closed by owner %s\n", s_gname, s_gid, s_buid);
        } else if (strcmp(kind_str, "event") == 0 &&
                   strcmp(type_str, "server.shutdown") == 0 &&
                   cJSON_IsObject(data)) {
            const cJSON *rsn = cJSON_GetObjectItemCaseSensitive(data, "reason");
            char s_rsn[64];
            sanitize_cstr((cJSON_IsString(rsn) && rsn->valuestring) ? rsn->valuestring : "maintenance", s_rsn, sizeof(s_rsn), false);
            dprintf(out_fd, "[Server Shutdown] reason=%s\n", s_rsn);
        }

        cJSON_Delete(doc);
        frame_consume(socket_input);
    }

    if (peek_rc != FRAME_NEED_MORE) {
        *out_result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
        *running = false;
        return false;
    }
    return true;
}

ClientTransportResult client_interactive_loop(const char *host, uint16_t port,
                                              int in_fd, int out_fd)
{
    if (host == NULL || port == 0 || in_fd < 0 || out_fd < 0) {
        return CLIENT_TRANSPORT_INVALID_BODY;
    }

    int64_t start_ms;
    if (!monotonic_milliseconds(&start_ms)) {
        return CLIENT_TRANSPORT_IO_ERROR;
    }
    int64_t deadline_ms = start_ms + CHAT_CLIENT_ROUNDTRIP_TIMEOUT_MS;

    int socket_fd = -1;
    ClientTransportResult result = connect_to_server(host, port, deadline_ms, &socket_fd);
    if (result != CLIENT_TRANSPORT_OK) {
        return result;
    }

    ByteBuffer socket_input = {0};
    ByteBuffer stdin_input = {0};
    if (buffer_init(&socket_input, CHAT_INPUT_BUFFER_CAPACITY) != BUFFER_OK ||
        buffer_init(&stdin_input, CLIENT_STDIN_BUFFER_BYTES) != BUFFER_OK) {
        buffer_destroy(&socket_input);
        buffer_destroy(&stdin_input);
        close(socket_fd);
        return CLIENT_TRANSPORT_ALLOCATION_ERROR;
    }

    ByteBuffer ready = {0};
    result = receive_frame_buffered(socket_fd, deadline_ms, &socket_input, &ready);
    if (result != CLIENT_TRANSPORT_OK) {
        buffer_destroy(&socket_input);
        buffer_destroy(&stdin_input);
        close(socket_fd);
        return result;
    }
    if (protocol_validate_ready_event(ready.data, ready.length) != PROTOCOL_OK) {
        buffer_destroy(&ready);
        buffer_destroy(&socket_input);
        buffer_destroy(&stdin_input);
        close(socket_fd);
        return CLIENT_TRANSPORT_PROTOCOL_ERROR;
    }
    buffer_destroy(&ready);

    dprintf(out_fd, "Connected to %s:%u (protocol v1 ready).\n", host, (unsigned)port);
    dprintf(out_fd, "Commands: /login, /register, /logout, /friends, /send, /chat, /back, /history, /help, /close, /quit or raw JSON.\n");

    uint64_t next_request_id = 1;
    bool running = true;
    bool close_requested = false;
    bool dropping_overlong_line = false;
    int64_t close_deadline_ms = 0;

    int64_t dedup_cache[1024];
    size_t dedup_count = 0;
    size_t dedup_head = 0;

    int64_t group_dedup_cache[1024];
    size_t group_dedup_count = 0;
    size_t group_dedup_head = 0;

    char active_chat_peer_id[32] = {0};
    char active_group_id[32] = {0};

    /* Xử lý ngay các frame đi kèm (coalesced) sau connection.ready nếu đã nằm sẵn trong socket_input */
    if (socket_input.length > 0) {
        process_server_frames(socket_fd, out_fd, &socket_input, &next_request_id,
                              dedup_cache, &dedup_count, &dedup_head,
                              group_dedup_cache, &group_dedup_count, &group_dedup_head,
                              active_chat_peer_id, active_group_id, &running, &result);
    }

    while (running) {
        int64_t now_ms;
        if (!monotonic_milliseconds(&now_ms)) {
            result = CLIENT_TRANSPORT_IO_ERROR;
            break;
        }

        if (close_requested && now_ms >= close_deadline_ms) {
            break;
        }

        struct pollfd fds[2];
        fds[0].fd = in_fd;
        fds[0].events = (!close_requested) ? POLLIN : 0;
        fds[0].revents = 0;

        fds[1].fd = socket_fd;
        fds[1].events = POLLIN;
        fds[1].revents = 0;

        int timeout = close_requested ? 100 : 500;
        int poll_rc = poll(fds, 2, timeout);
        if (poll_rc == -1) {
            if (errno == EINTR) {
                continue;
            }
            result = CLIENT_TRANSPORT_IO_ERROR;
            break;
        }

        /* 1. Xử lý dữ liệu đến từ socket */
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            unsigned char chunk[4096];
            size_t available = socket_input.capacity - socket_input.length;
            if (available == 0) {
                result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
                break;
            }
            size_t to_read = available < sizeof(chunk) ? available : sizeof(chunk);
            ssize_t n = recv(socket_fd, chunk, to_read, 0);
            if (n > 0) {
                if (buffer_append(&socket_input, chunk, (size_t)n) != BUFFER_OK) {
                    result = CLIENT_TRANSPORT_PROTOCOL_ERROR;
                    break;
                }
                if (!process_server_frames(socket_fd, out_fd, &socket_input, &next_request_id,
                                           dedup_cache, &dedup_count, &dedup_head,
                                           group_dedup_cache, &group_dedup_count, &group_dedup_head,
                                           active_chat_peer_id, active_group_id, &running, &result)) {
                    break;
                }
            } else if (n == 0) {
                dprintf(out_fd, "Server closed connection.\n");
                running = false;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                result = CLIENT_TRANSPORT_IO_ERROR;
                break;
            }
        }

        if (!running) {
            break;
        }

        /* 2. Xử lý dữ liệu nhập từ in_fd (stdin hoặc pipe) */
        if (!close_requested && (fds[0].revents & (POLLIN | POLLHUP))) {
            char in_chunk[1024];
            ssize_t in_n = read(in_fd, in_chunk, sizeof(in_chunk));
            if (in_n > 0) {
                size_t start_off = 0;
                if (dropping_overlong_line) {
                    const void *nl = memchr(in_chunk, '\n', (size_t)in_n);
                    secure_wipe_bytes(in_chunk, nl ? (size_t)((const char *)nl - in_chunk + 1) : (size_t)in_n);
                    if (nl == NULL) {
                        continue;
                    }
                    dropping_overlong_line = false;
                    start_off = (size_t)((const char *)nl - in_chunk + 1);
                    dprintf(out_fd, "Input line exceeded %u bytes and was ignored.\n",
                            CLIENT_STDIN_BUFFER_BYTES - 1);
                }

                size_t rem_in = (size_t)in_n - start_off;
                if (rem_in > 0) {
                    if (stdin_input.length + rem_in > stdin_input.capacity) {
                        /* Quá dung lượng 8 KiB mà chưa có '\n': xả an toàn chống kẹt cứng stdin */
                        const void *nl = memchr(in_chunk + start_off, '\n', rem_in);
                        secure_wipe_bytes(stdin_input.data, stdin_input.capacity);
                        buffer_consume(&stdin_input, stdin_input.length);
                        if (nl == NULL) {
                            dropping_overlong_line = true;
                            secure_wipe_bytes(in_chunk, sizeof(in_chunk));
                            continue;
                        }
                        dprintf(out_fd, "Input line exceeded %u bytes and was ignored.\n",
                                CLIENT_STDIN_BUFFER_BYTES - 1);
                        size_t after_nl = (size_t)((const char *)nl - in_chunk + 1);
                        if (after_nl < (size_t)in_n) {
                            (void)buffer_append(&stdin_input,
                                                (const unsigned char *)(in_chunk + after_nl),
                                                (size_t)in_n - after_nl);
                        }
                    } else {
                        (void)buffer_append(&stdin_input,
                                            (const unsigned char *)(in_chunk + start_off),
                                            rem_in);
                    }
                }
                secure_wipe_bytes(in_chunk, sizeof(in_chunk));

                char line[CLIENT_STDIN_BUFFER_BYTES];
                while (!close_requested && extract_line(&stdin_input, line, sizeof(line))) {
                    char *start = line;
                    while (*start == ' ' || *start == '\t') {
                        ++start;
                    }
                    if (*start == '\0') {
                        continue;
                    }

                    if (strcmp(start, "/ping") == 0) {
                        build_and_send_request(socket_fd, out_fd, &next_request_id,
                                               "system.ping", cJSON_CreateObject(), false);
                    } else if (strcmp(start, "/close") == 0 || strcmp(start, "/quit") == 0) {
                        build_and_send_request(socket_fd, out_fd, &next_request_id,
                                               "connection.close", cJSON_CreateObject(), false);
                        int64_t send_now = 0;
                        monotonic_milliseconds(&send_now);
                        close_requested = true;
                        close_deadline_ms = send_now + 2000;
                    } else if (strcmp(start, "/logout") == 0) {
                        build_and_send_request(socket_fd, out_fd, &next_request_id,
                                               "auth.logout", cJSON_CreateObject(), false);
                        int64_t send_now = 0;
                        monotonic_milliseconds(&send_now);
                        close_requested = true;
                        close_deadline_ms = send_now + 2000;
                    } else if (strcmp(start, "/login") == 0 || strncmp(start, "/login ", 7) == 0) {
                        char username[64] = {0};
                        char password[CHAT_PASSWORD_MAX_BYTES + 32] = {0};
                        const char *rest = NULL;
                        bool ok_args = false;
                        if (start[6] == ' ' &&
                            split_two_tokens_preserve_rest(start + 7, username, sizeof(username), &rest)) {
                            if (*rest != '\0') {
                                snprintf(password, sizeof(password), "%s", rest);
                                ok_args = true;
                            } else if (read_hidden_password(in_fd, out_fd, password, sizeof(password))) {
                                ok_args = true;
                            }
                        }
                        if (ok_args) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "username", username);
                                cJSON_AddStringToObject(d, "password", password);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "auth.login", d, true);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /login <username> [password]\n");
                        }
                        secure_wipe_bytes(password, sizeof(password));
                        secure_wipe_bytes(line, sizeof(line));
                    } else if (strcmp(start, "/register") == 0 || strncmp(start, "/register ", 10) == 0) {
                        char username[64] = {0};
                        char password[CHAT_PASSWORD_MAX_BYTES + 32] = {0};
                        const char *rest = NULL;
                        bool ok_args = false;
                        if (start[9] == ' ' &&
                            split_two_tokens_preserve_rest(start + 10, username, sizeof(username), &rest)) {
                            if (*rest != '\0') {
                                snprintf(password, sizeof(password), "%s", rest);
                                ok_args = true;
                            } else if (read_hidden_password(in_fd, out_fd, password, sizeof(password))) {
                                ok_args = true;
                            }
                        }
                        if (ok_args) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "username", username);
                                cJSON_AddStringToObject(d, "password", password);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "auth.register", d, true);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /register <username> [password]\n");
                        }
                        secure_wipe_bytes(password, sizeof(password));
                        secure_wipe_bytes(line, sizeof(line));
                    } else if (strcmp(start, "/friends") == 0 || strncmp(start, "/friends ", 9) == 0) {
                        char after_id[32] = {0};
                        int parts = (start[8] == ' ') ? sscanf(start + 9, "%31s", after_id) : 0;
                        cJSON *d = cJSON_CreateObject();
                        if (d != NULL) {
                            if (parts >= 1 && after_id[0] != '\0') {
                                cJSON_AddStringToObject(d, "after_id", after_id);
                            }
                            build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                   "friend.list", d, false);
                        }
                    } else if (strcmp(start, "/friend_request") == 0 || strncmp(start, "/friend_request ", 16) == 0) {
                        char target_user[64] = {0};
                        if (start[15] == ' ' && sscanf(start + 16, "%63s", target_user) == 1) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "username", target_user);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "friend.request.send", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /friend_request <username>\n");
                        }
                    } else if (strcmp(start, "/friend_requests") == 0 || strncmp(start, "/friend_requests ", 17) == 0) {
                        char arg1[32] = {0};
                        char arg2[32] = {0};
                        int parts = (start[16] == ' ') ? sscanf(start + 17, "%31s %31s", arg1, arg2) : 0;
                        const char *dir = "incoming";
                        const char *after_ptr = NULL;
                        if (parts >= 1) {
                            if (strcmp(arg1, "incoming") == 0 || strcmp(arg1, "outgoing") == 0) {
                                dir = arg1;
                                if (parts >= 2 && arg2[0] != '\0') {
                                    after_ptr = arg2;
                                }
                            } else {
                                after_ptr = arg1;
                            }
                        }
                        cJSON *d = cJSON_CreateObject();
                        if (d != NULL) {
                            cJSON_AddStringToObject(d, "direction", dir);
                            if (after_ptr != NULL) {
                                cJSON_AddStringToObject(d, "after_id", after_ptr);
                            }
                            build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                   "friend.request.list", d, false);
                        }
                    } else if (strcmp(start, "/friend_accept") == 0 || strncmp(start, "/friend_accept ", 15) == 0) {
                        char req_id[32] = {0};
                        if (start[14] == ' ' && sscanf(start + 15, "%31s", req_id) == 1) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "friend_request_id", req_id);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "friend.request.accept", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /friend_accept <friend_request_id>\n");
                        }
                    } else if (strcmp(start, "/friend_reject") == 0 || strncmp(start, "/friend_reject ", 15) == 0) {
                        char req_id[32] = {0};
                        if (start[14] == ' ' && sscanf(start + 15, "%31s", req_id) == 1) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "friend_request_id", req_id);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "friend.request.reject", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /friend_reject <friend_request_id>\n");
                        }
                    } else if (strcmp(start, "/friend_remove") == 0 || strncmp(start, "/friend_remove ", 15) == 0) {
                        char fuid[32] = {0};
                        if (start[14] == ' ' && sscanf(start + 15, "%31s", fuid) == 1) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "friend_user_id", fuid);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "friend.remove", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /friend_remove <friend_user_id>\n");
                        }
                    } else if (strcmp(start, "/send") == 0 || strncmp(start, "/send ", 6) == 0) {
                        char recip_id[32] = {0};
                        const char *msg_text = NULL;
                        if (start[5] == ' ' &&
                            split_two_tokens_preserve_rest(start + 6, recip_id, sizeof(recip_id), &msg_text) &&
                            msg_text != NULL && *msg_text != '\0') {
                            char cid[CHAT_CLIENT_MSG_ID_HEX_LEN + 1];
                            generate_client_msg_id(cid, sizeof(cid));
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "recipient_user_id", recip_id);
                                cJSON_AddStringToObject(d, "client_msg_id", cid);
                                cJSON_AddStringToObject(d, "text", msg_text);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "direct.send", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /send <recipient_user_id> <text>\n");
                        }
                    } else if (strcmp(start, "/chat") == 0 || strncmp(start, "/chat ", 6) == 0) {
                        char peer[32] = {0};
                        if (start[5] == ' ' && sscanf(start + 6, "%31s", peer) == 1) {
                            snprintf(active_chat_peer_id, sizeof(active_chat_peer_id), "%s", peer);
                            active_group_id[0] = '\0';
                            dprintf(out_fd, "Entered chat mode with user %s. Type messages to send, or /back to exit.\n",
                                    active_chat_peer_id);
                        } else {
                            dprintf(out_fd, "Usage: /chat <peer_user_id>\n");
                        }
                    } else if (strcmp(start, "/back") == 0) {
                        if (active_chat_peer_id[0] != '\0') {
                            dprintf(out_fd, "Exited chat mode with user %s.\n", active_chat_peer_id);
                            active_chat_peer_id[0] = '\0';
                        } else if (active_group_id[0] != '\0') {
                            dprintf(out_fd, "Exited group chat mode for group %s.\n", active_group_id);
                            active_group_id[0] = '\0';
                        } else {
                            dprintf(out_fd, "Not currently in chat mode.\n");
                        }
                    } else if (strcmp(start, "/group_create") == 0 || strncmp(start, "/group_create ", 14) == 0) {
                        bool parsed_grp = false;
                        char gname[CHAT_GROUP_NAME_MAX_BYTES + 1] = {0};
                        char vis_norm[32] = {0};
                        if (start[13] == ' ') {
                            const char *args = start + 14;
                            while (*args == ' ' || *args == '\t') {
                                ++args;
                            }
                            size_t alen = strlen(args);
                            while (alen > 0 && (args[alen - 1] == ' ' || args[alen - 1] == '\t')) {
                                --alen;
                            }
                            /* Tách token cuối cùng làm visibility, phần trước là tên nhóm (hỗ trợ khoảng trắng) */
                            size_t split = alen;
                            while (split > 0 && args[split - 1] != ' ' && args[split - 1] != '\t') {
                                --split;
                            }
                            if (split > 0 && split < alen) {
                                size_t vis_len = alen - split;
                                char raw_vis[32] = {0};
                                if (vis_len < sizeof(raw_vis)) {
                                    memcpy(raw_vis, args + split, vis_len);
                                    raw_vis[vis_len] = '\0';
                                    if (strcmp(raw_vis, "pub") == 0 || strcmp(raw_vis, "public") == 0) {
                                        snprintf(vis_norm, sizeof(vis_norm), "public");
                                    } else if (strcmp(raw_vis, "priv") == 0 || strcmp(raw_vis, "private") == 0) {
                                        snprintf(vis_norm, sizeof(vis_norm), "private");
                                    } else {
                                        snprintf(vis_norm, sizeof(vis_norm), "%s", raw_vis);
                                    }
                                    size_t name_end = split;
                                    while (name_end > 0 && (args[name_end - 1] == ' ' || args[name_end - 1] == '\t')) {
                                        --name_end;
                                    }
                                    if (name_end > 0 && name_end < sizeof(gname)) {
                                        memcpy(gname, args, name_end);
                                        gname[name_end] = '\0';
                                        parsed_grp = true;
                                    }
                                }
                            }
                        }
                        if (parsed_grp) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "name", gname);
                                cJSON_AddStringToObject(d, "visibility", vis_norm);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "group.create", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /group_create <name> <public|private|pub|priv>\n");
                        }
                    } else if (strcmp(start, "/group_list") == 0 || strncmp(start, "/group_list ", 12) == 0) {
                        char after_id[32] = {0};
                        int parts = (start[11] == ' ') ? sscanf(start + 12, "%31s", after_id) : 0;
                        cJSON *d = cJSON_CreateObject();
                        if (d != NULL) {
                            if (parts >= 1 && after_id[0] != '\0') {
                                cJSON_AddStringToObject(d, "after_id", after_id);
                            }
                            build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                   "group.list", d, false);
                        }
                    } else if (strcmp(start, "/group_closed_list") == 0 || strncmp(start, "/group_closed_list ", 19) == 0) {
                        char after_id[32] = {0};
                        int parts = (start[18] == ' ') ? sscanf(start + 19, "%31s", after_id) : 0;
                        cJSON *d = cJSON_CreateObject();
                        if (d != NULL) {
                            if (parts >= 1 && after_id[0] != '\0') {
                                cJSON_AddStringToObject(d, "after_id", after_id);
                            }
                            build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                   "group.closed.list", d, false);
                        }
                    } else if (strcmp(start, "/group_members") == 0 || strncmp(start, "/group_members ", 15) == 0) {
                        char gid[32] = {0};
                        char after_id[32] = {0};
                        int parts = (start[14] == ' ') ? sscanf(start + 15, "%31s %31s", gid, after_id) : 0;
                        if (parts >= 1) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "group_id", gid);
                                if (parts >= 2 && after_id[0] != '\0') {
                                    cJSON_AddStringToObject(d, "after_id", after_id);
                                }
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "group.members", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /group_members <group_id> [after_id]\n");
                        }
                    } else if (strcmp(start, "/group_invite") == 0 || strncmp(start, "/group_invite ", 14) == 0) {
                        char gid[32] = {0};
                        char target_username[64] = {0};
                        if (start[13] == ' ' && sscanf(start + 14, "%31s %63s", gid, target_username) == 2) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "group_id", gid);
                                cJSON_AddStringToObject(d, "username", target_username);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "group.invite.send", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /group_invite <group_id> <username>\n");
                        }
                    } else if (strcmp(start, "/group_invites") == 0 || strncmp(start, "/group_invites ", 15) == 0) {
                        char after_id[32] = {0};
                        int parts = (start[14] == ' ') ? sscanf(start + 15, "%31s", after_id) : 0;
                        cJSON *d = cJSON_CreateObject();
                        if (d != NULL) {
                            if (parts >= 1 && after_id[0] != '\0') {
                                cJSON_AddStringToObject(d, "after_id", after_id);
                            }
                            build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                   "group.invite.list", d, false);
                        }
                    } else if (strcmp(start, "/group_accept") == 0 || strncmp(start, "/group_accept ", 14) == 0) {
                        char inv_id[32] = {0};
                        if (start[13] == ' ' && sscanf(start + 14, "%31s", inv_id) == 1) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "invitation_id", inv_id);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "group.invite.accept", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /group_accept <invitation_id>\n");
                        }
                    } else if (strcmp(start, "/group_reject") == 0 || strncmp(start, "/group_reject ", 14) == 0) {
                        char inv_id[32] = {0};
                        if (start[13] == ' ' && sscanf(start + 14, "%31s", inv_id) == 1) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "invitation_id", inv_id);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "group.invite.reject", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /group_reject <invitation_id>\n");
                        }
                    } else if (strcmp(start, "/group_remove") == 0 || strncmp(start, "/group_remove ", 14) == 0) {
                        char gid[32] = {0};
                        char mem_uid[32] = {0};
                        if (start[13] == ' ' && sscanf(start + 14, "%31s %31s", gid, mem_uid) == 2) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "group_id", gid);
                                cJSON_AddStringToObject(d, "member_user_id", mem_uid);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "group.member.remove", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /group_remove <group_id> <member_user_id>\n");
                        }
                    } else if (strcmp(start, "/group_transfer") == 0 || strncmp(start, "/group_transfer ", 16) == 0) {
                        char gid[32] = {0};
                        char new_owner[32] = {0};
                        if (start[15] == ' ' && sscanf(start + 16, "%31s %31s", gid, new_owner) == 2) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "group_id", gid);
                                cJSON_AddStringToObject(d, "new_owner_user_id", new_owner);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "group.owner.transfer", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /group_transfer <group_id> <new_owner_user_id>\n");
                        }
                    } else if (strcmp(start, "/group_leave") == 0 || strncmp(start, "/group_leave ", 13) == 0) {
                        char gid[32] = {0};
                        if (start[12] == ' ' && sscanf(start + 13, "%31s", gid) == 1) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "group_id", gid);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "group.leave", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /group_leave <group_id>\n");
                        }
                    } else if (strcmp(start, "/group_send") == 0 || strncmp(start, "/group_send ", 12) == 0) {
                        char gid[32] = {0};
                        const char *msg_text = NULL;
                        if (start[11] == ' ' &&
                            split_two_tokens_preserve_rest(start + 12, gid, sizeof(gid), &msg_text) &&
                            msg_text != NULL && *msg_text != '\0') {
                            char cid[CHAT_CLIENT_MSG_ID_HEX_LEN + 1];
                            generate_client_msg_id(cid, sizeof(cid));
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "group_id", gid);
                                cJSON_AddStringToObject(d, "client_msg_id", cid);
                                cJSON_AddStringToObject(d, "text", msg_text);
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "group.send", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /group_send <group_id> <text>\n");
                        }
                    } else if (strcmp(start, "/group_chat") == 0 || strncmp(start, "/group_chat ", 12) == 0) {
                        char gid[32] = {0};
                        if (start[11] == ' ' && sscanf(start + 12, "%31s", gid) == 1) {
                            snprintf(active_group_id, sizeof(active_group_id), "%s", gid);
                            active_chat_peer_id[0] = '\0';
                            dprintf(out_fd, "Entered group chat mode for group %s. Type messages to send, or /back to exit.\n",
                                    active_group_id);
                        } else {
                            dprintf(out_fd, "Usage: /group_chat <group_id>\n");
                        }
                    } else if (strcmp(start, "/history") == 0 || strncmp(start, "/history ", 9) == 0) {
                        char peer_id[32] = {0};
                        char after_id[32] = {0};
                        int parts = (start[8] == ' ') ? sscanf(start + 9, "%31s %31s", peer_id, after_id) : 0;
                        if (parts >= 1) {
                            cJSON *d = cJSON_CreateObject();
                            if (d != NULL) {
                                cJSON_AddStringToObject(d, "peer_user_id", peer_id);
                                if (parts >= 2 && after_id[0] != '\0') {
                                    cJSON_AddStringToObject(d, "after_id", after_id);
                                }
                                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                       "direct.history", d, false);
                            }
                        } else {
                            dprintf(out_fd, "Usage: /history <peer_user_id> [after_id]\n");
                        }
                    } else if (strcmp(start, "/help") == 0) {
                        dprintf(out_fd, "Available commands:\n"
                                        "  /register <user> [pass]     Register account\n"
                                        "  /login <user> [pass]        Login\n"
                                        "  /logout                     Logout current session\n"
                                        "  /friends [after]            List friends & online status\n"
                                        "  /friend_request <user>      Send friend request\n"
                                        "  /friend_requests [dir] [id] List pending friend requests\n"
                                        "  /friend_accept <req_id>     Accept friend request\n"
                                        "  /friend_reject <req_id>     Reject friend request\n"
                                        "  /friend_remove <user_id>    Remove friend\n"
                                        "  /send <peer_id> <text>      Send direct message\n"
                                        "  /chat <peer_id>             Enter 1-on-1 chat mode\n"
                                        "  /history <peer_id> [after]  Query message history\n"
                                        "  /group_create <name> <pub|priv>  Create group\n"
                                        "  /group_list [after]         List open groups\n"
                                        "  /group_closed_list [after]  List closed groups\n"
                                        "  /group_members <gid> [after] List group members\n"
                                        "  /group_invite <gid> <user>  Invite to group\n"
                                        "  /group_invites [after]      List pending invites\n"
                                        "  /group_accept <inv_id>      Accept group invite\n"
                                        "  /group_reject <inv_id>      Reject group invite\n"
                                        "  /group_send <gid> <text>    Send message to group\n"
                                        "  /group_chat <gid>           Enter group chat mode\n"
                                        "  /group_leave <gid>          Leave group\n"
                                        "  /group_remove <gid> <uid>   Remove member (owner only)\n"
                                        "  /group_transfer <gid> <uid> Transfer ownership\n"
                                        "  /back                       Exit chat mode\n"
                                        "  /ping                       Ping server\n"
                                        "  /close or /quit             Close session and exit\n"
                                        "  <JSON>                      Raw JSON request\n");
                    } else if (start[0] == '{') {
                        /* Đồng bộ next_request_id nếu người dùng gửi JSON thô có request_id cao hơn */
                        cJSON *raw_doc = cJSON_Parse(start);
                        bool has_pw = false;
                        if (raw_doc != NULL && cJSON_IsObject(raw_doc)) {
                            const cJSON *rid_item = cJSON_GetObjectItemCaseSensitive(raw_doc, "request_id");
                            uint64_t parsed_rid = 0;
                            if (cJSON_IsString(rid_item) && rid_item->valuestring != NULL &&
                                protocol_parse_request_id(rid_item->valuestring, &parsed_rid)) {
                                if (parsed_rid >= next_request_id && parsed_rid < UINT64_MAX) {
                                    next_request_id = parsed_rid + 1;
                                }
                            }
                            const cJSON *rdata = cJSON_GetObjectItemCaseSensitive(raw_doc, "data");
                            if (cJSON_IsObject(rdata) &&
                                cJSON_GetObjectItemCaseSensitive(rdata, "password") != NULL) {
                                has_pw = true;
                            }
                        }
                        cJSON_Delete(raw_doc);
                        if (has_pw) {
                            dprintf(out_fd, "> [raw JSON request with redacted password]\n");
                        } else {
                            dprintf(out_fd, "> %s\n", start);
                        }
                        int64_t send_now = 0;
                        monotonic_milliseconds(&send_now);
                        send_json_request(socket_fd, start, send_now + 5000);
                        if (has_pw) {
                            secure_wipe_bytes(line, sizeof(line));
                        }
                    } else if (active_chat_peer_id[0] != '\0') {
                        char cid[CHAT_CLIENT_MSG_ID_HEX_LEN + 1];
                        generate_client_msg_id(cid, sizeof(cid));
                        cJSON *d = cJSON_CreateObject();
                        if (d != NULL) {
                            cJSON_AddStringToObject(d, "recipient_user_id", active_chat_peer_id);
                            cJSON_AddStringToObject(d, "client_msg_id", cid);
                            cJSON_AddStringToObject(d, "text", start);
                            build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                   "direct.send", d, false);
                        }
                    } else if (active_group_id[0] != '\0') {
                        char cid[CHAT_CLIENT_MSG_ID_HEX_LEN + 1];
                        generate_client_msg_id(cid, sizeof(cid));
                        cJSON *d = cJSON_CreateObject();
                        if (d != NULL) {
                            cJSON_AddStringToObject(d, "group_id", active_group_id);
                            cJSON_AddStringToObject(d, "client_msg_id", cid);
                            cJSON_AddStringToObject(d, "text", start);
                            build_and_send_request(socket_fd, out_fd, &next_request_id,
                                                   "group.send", d, false);
                        }
                    } else {
                        dprintf(out_fd, "Unknown command '%s'. Type /help for commands or enter JSON.\n",
                                start);
                    }
                }
                secure_wipe_bytes(line, sizeof(line));
            } else if (in_n == 0) {
                /* Stdin EOF (ví dụ Ctrl+D) */
                dprintf(out_fd, "Exiting...\n");
                build_and_send_request(socket_fd, out_fd, &next_request_id,
                                       "connection.close", cJSON_CreateObject(), false);
                int64_t send_now = 0;
                monotonic_milliseconds(&send_now);
                close_requested = true;
                close_deadline_ms = send_now + 2000;
            }
        }
    }

    secure_wipe_bytes(stdin_input.data, stdin_input.capacity);
    buffer_destroy(&socket_input);
    buffer_destroy(&stdin_input);
    close(socket_fd);
    return result;
}

const char *client_transport_result_name(ClientTransportResult result)
{
    switch (result) {
    case CLIENT_TRANSPORT_OK:
        return "success";
    case CLIENT_TRANSPORT_INVALID_BODY:
        return "invalid endpoint, timeout, body or reply buffer";
    case CLIENT_TRANSPORT_ALLOCATION_ERROR:
        return "memory allocation failed";
    case CLIENT_TRANSPORT_CONNECT_ERROR:
        return "cannot connect to server";
    case CLIENT_TRANSPORT_IO_ERROR:
        return "socket closed or I/O failed";
    case CLIENT_TRANSPORT_PROTOCOL_ERROR:
        return "invalid connection.ready or response frame";
    case CLIENT_TRANSPORT_TIMEOUT:
        return "server did not respond in time";
    }
    return "unknown error";
}
