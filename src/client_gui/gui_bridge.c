#define _POSIX_C_SOURCE 200809L

#include "client_gui/gui_bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cjson/cJSON.h>

#include "shared/buffer.h"
#include "shared/frame.h"
#include "shared/limits.h"
#include "shared/protocol.h"

typedef enum {
    CMD_CONNECT = 1,
    CMD_DISCONNECT,
    CMD_SEND_JSON,
    CMD_SHUTDOWN
} BridgeCmdType;

typedef struct BridgeCmdNode {
    BridgeCmdType type;
    char host[256];
    uint16_t port;
    char *json_body;
    bool contains_secret;
    struct BridgeCmdNode *next;
} BridgeCmdNode;

typedef enum {
    WORKER_IDLE = 0,
    WORKER_CONNECTING,
    WORKER_WAIT_READY,
    WORKER_READY
} WorkerConnState;

struct GuiBridge {
    pthread_t thread;
    pthread_mutex_t mutex;
    int wake_pipe[2];
    BridgeCmdNode *cmd_head;
    BridgeCmdNode *cmd_tail;
    GuiBridgeEventFn on_event;
    void *user_data;
    bool thread_started;
};

static void wipe_memory(void *ptr, size_t len)
{
    if (ptr == NULL || len == 0) {
        return;
    }
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len-- > 0) {
        *p++ = 0;
    }
}

static int64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void free_cmd_node(BridgeCmdNode *node)
{
    if (node == NULL) {
        return;
    }
    if (node->json_body != NULL) {
        if (node->contains_secret) {
            wipe_memory(node->json_body, strlen(node->json_body));
        }
        free(node->json_body);
    }
    free(node);
}

static void emit_event_obj(GuiBridge *bridge, cJSON *obj)
{
    if (obj == NULL) {
        return;
    }
    if (bridge != NULL && bridge->on_event != NULL) {
        char *printed = cJSON_PrintUnformatted(obj);
        if (printed != NULL) {
            bridge->on_event(bridge->user_data, printed);
            cJSON_free(printed);
        }
    }
    cJSON_Delete(obj);
}

static void emit_state_event(GuiBridge *bridge, const char *state,
                             const char *host, uint16_t port,
                             const char *reason_vi)
{
    cJSON *ev = cJSON_CreateObject();
    if (ev == NULL) {
        return;
    }
    cJSON_AddStringToObject(ev, "bridge_event", "state");
    cJSON_AddStringToObject(ev, "state", state);
    if (host != NULL && host[0] != '\0') {
        cJSON_AddStringToObject(ev, "host", host);
    }
    if (port > 0) {
        cJSON_AddNumberToObject(ev, "port", (double)port);
    }
    if (reason_vi != NULL && reason_vi[0] != '\0') {
        cJSON_AddStringToObject(ev, "reason", reason_vi);
    }
    emit_event_obj(bridge, ev);
}

static void close_worker_socket(int *socket_fd, WorkerConnState *state,
                                ByteBuffer *rx_buf, ByteBuffer *tx_buf,
                                size_t *tx_offset, struct addrinfo **addr_list,
                                struct addrinfo **addr_cur)
{
    if (*socket_fd != -1) {
        close(*socket_fd);
        *socket_fd = -1;
    }
    *state = WORKER_IDLE;
    if (rx_buf->data != NULL && rx_buf->length > 0) {
        buffer_consume(rx_buf, rx_buf->length);
    }
    if (tx_buf->data != NULL) {
        wipe_memory(tx_buf->data, tx_buf->capacity);
        if (tx_buf->length > 0) {
            buffer_consume(tx_buf, tx_buf->length);
        }
    }
    *tx_offset = 0;
    if (*addr_list != NULL) {
        freeaddrinfo(*addr_list);
        *addr_list = NULL;
    }
    *addr_cur = NULL;
}

static bool try_start_next_addr(int *socket_fd, WorkerConnState *state,
                                struct addrinfo **addr_cur, int64_t *deadline_ms)
{
    while (*addr_cur != NULL) {
        struct addrinfo *rp = *addr_cur;
        *addr_cur = rp->ai_next;

        int fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == -1) {
            continue;
        }
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
            close(fd);
            continue;
        }
        int cloexec = fcntl(fd, F_GETFD, 0);
        if (cloexec != -1) {
            (void)fcntl(fd, F_SETFD, cloexec | FD_CLOEXEC);
        }

        int rc = connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            *socket_fd = fd;
            *state = WORKER_WAIT_READY;
            *deadline_ms = monotonic_ms() + CHAT_CLIENT_ROUNDTRIP_TIMEOUT_MS;
            return true;
        }
        if (errno == EINPROGRESS) {
            *socket_fd = fd;
            *state = WORKER_CONNECTING;
            *deadline_ms = monotonic_ms() + CHAT_CLIENT_ROUNDTRIP_TIMEOUT_MS;
            return true;
        }
        close(fd);
    }
    return false;
}

static bool queue_framed_json(ByteBuffer *tx_buf, size_t *tx_offset, const char *json_str)
{
    if (tx_buf == NULL || json_str == NULL) {
        return false;
    }
    if (*tx_offset > 0 && *tx_offset <= tx_buf->length) {
        buffer_consume(tx_buf, *tx_offset);
        *tx_offset = 0;
    }
    size_t len = strlen(json_str);
    return frame_encode(tx_buf, json_str, len) == FRAME_OK;
}

static void *net_worker_main(void *arg)
{
    GuiBridge *bridge = (GuiBridge *)arg;
    int socket_fd = -1;
    WorkerConnState state = WORKER_IDLE;
    char current_host[256] = {0};
    uint16_t current_port = 0;
    int64_t handshake_deadline_ms = 0;
    struct addrinfo *addr_list = NULL;
    struct addrinfo *addr_cur = NULL;

    ByteBuffer rx_buf = {0};
    ByteBuffer tx_buf = {0};
    size_t tx_offset = 0;

    if (buffer_init(&rx_buf, CHAT_INPUT_BUFFER_CAPACITY) != BUFFER_OK ||
        buffer_init(&tx_buf, CHAT_OUTPUT_BUFFER_CAPACITY) != BUFFER_OK) {
        buffer_destroy(&rx_buf);
        buffer_destroy(&tx_buf);
        emit_state_event(bridge, "error", NULL, 0, "Không đủ bộ nhớ khởi tạo bộ đệm mạng.");
        return NULL;
    }

    bool running = true;
    while (running) {
        int timeout_ms = -1;
        if (state == WORKER_CONNECTING || state == WORKER_WAIT_READY) {
            int64_t now = monotonic_ms();
            if (now >= handshake_deadline_ms) {
                if (state == WORKER_CONNECTING && addr_cur != NULL) {
                    close(socket_fd);
                    socket_fd = -1;
                    if (try_start_next_addr(&socket_fd, &state, &addr_cur, &handshake_deadline_ms)) {
                        continue;
                    }
                }
                close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                    &tx_offset, &addr_list, &addr_cur);
                emit_state_event(bridge, "error", current_host, current_port,
                                 "Máy chủ không phản hồi kịp thời (quá thời gian chờ 5 giây).");
                continue;
            }
            timeout_ms = (int)(handshake_deadline_ms - now);
            if (timeout_ms > 250) {
                timeout_ms = 250;
            }
        }

        struct pollfd fds[2];
        fds[0].fd = bridge->wake_pipe[0];
        fds[0].events = POLLIN;
        fds[0].revents = 0;

        nfds_t nfds = 1;
        if (socket_fd != -1) {
            fds[1].fd = socket_fd;
            fds[1].events = 0;
            if (state == WORKER_CONNECTING) {
                fds[1].events = POLLOUT;
            } else {
                fds[1].events = POLLIN;
                if (state == WORKER_READY && tx_buf.length > tx_offset) {
                    fds[1].events |= POLLOUT;
                }
            }
            fds[1].revents = 0;
            nfds = 2;
        }

        int rc = poll(fds, nfds, timeout_ms);
        if (rc == -1) {
            if (errno == EINTR) {
                continue;
            }
            close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                &tx_offset, &addr_list, &addr_cur);
            emit_state_event(bridge, "error", current_host, current_port,
                             "Lỗi hệ thống khi theo dõi kết nối mạng.");
            continue;
        }

        /* 1. Xử lý các lệnh gửi xuống từ UI thread */
        if (fds[0].revents & POLLIN) {
            char drain[64];
            while (read(bridge->wake_pipe[0], drain, sizeof(drain)) > 0) {
            }

            BridgeCmdNode *batch = NULL;
            pthread_mutex_lock(&bridge->mutex);
            batch = bridge->cmd_head;
            bridge->cmd_head = NULL;
            bridge->cmd_tail = NULL;
            pthread_mutex_unlock(&bridge->mutex);

            while (batch != NULL) {
                BridgeCmdNode *cmd = batch;
                batch = batch->next;

                if (cmd->type == CMD_SHUTDOWN) {
                    free_cmd_node(cmd);
                    while (batch != NULL) {
                        BridgeCmdNode *rest = batch;
                        batch = batch->next;
                        free_cmd_node(rest);
                    }
                    running = false;
                    break;
                } else if (cmd->type == CMD_DISCONNECT) {
                    close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                        &tx_offset, &addr_list, &addr_cur);
                    emit_state_event(bridge, "disconnected", current_host, current_port,
                                     "Đã ngắt kết nối theo yêu cầu.");
                } else if (cmd->type == CMD_CONNECT) {
                    close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                        &tx_offset, &addr_list, &addr_cur);
                    snprintf(current_host, sizeof(current_host), "%s", cmd->host);
                    current_port = cmd->port;
                    emit_state_event(bridge, "connecting", current_host, current_port, NULL);

                    char port_str[16];
                    snprintf(port_str, sizeof(port_str), "%u", (unsigned)current_port);
                    struct addrinfo hints = {0};
                    hints.ai_family = AF_UNSPEC;
                    hints.ai_socktype = SOCK_STREAM;

                    if (getaddrinfo(current_host, port_str, &hints, &addr_list) != 0 ||
                        addr_list == NULL) {
                        addr_list = NULL;
                        emit_state_event(bridge, "error", current_host, current_port,
                                         "Không phân giải được địa chỉ máy chủ. Vui lòng kiểm tra lại Host.");
                    } else {
                        addr_cur = addr_list;
                        if (!try_start_next_addr(&socket_fd, &state, &addr_cur, &handshake_deadline_ms)) {
                            close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                                &tx_offset, &addr_list, &addr_cur);
                            emit_state_event(bridge, "error", current_host, current_port,
                                             "Không thể kết nối tới máy chủ. Hãy kiểm tra máy chủ đã bật chưa.");
                        }
                    }
                } else if (cmd->type == CMD_SEND_JSON && cmd->json_body != NULL) {
                    if (state == WORKER_READY && socket_fd != -1) {
                        if (!queue_framed_json(&tx_buf, &tx_offset, cmd->json_body)) {
                            emit_state_event(bridge, "send_overflow", current_host, current_port,
                                             "Hàng đợi gửi tạm thời đầy, vui lòng thử lại sau giây lát.");
                        }
                    }
                }
                free_cmd_node(cmd);
            }
        }

        if (!running || socket_fd == -1 || nfds < 2) {
            continue;
        }

        short revents = fds[1].revents;
        if (revents == 0) {
            /* Vẫn xả ngay nếu vừa xếp frame mới vào tx_buf ở bước trên */
            if (state == WORKER_READY && tx_buf.length > tx_offset) {
                revents = POLLOUT;
            } else {
                continue;
            }
        }

        /* 2. Xử lý kết nối non-blocking hoàn tất */
        if (state == WORKER_CONNECTING && (revents & (POLLOUT | POLLERR | POLLHUP))) {
            int sock_err = 0;
            socklen_t err_len = sizeof(sock_err);
            if (getsockopt(socket_fd, SOL_SOCKET, SO_ERROR, &sock_err, &err_len) == -1 ||
                sock_err != 0) {
                close(socket_fd);
                socket_fd = -1;
                if (!try_start_next_addr(&socket_fd, &state, &addr_cur, &handshake_deadline_ms)) {
                    close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                        &tx_offset, &addr_list, &addr_cur);
                    emit_state_event(bridge, "error", current_host, current_port,
                                     "Máy chủ từ chối kết nối (Connection refused).");
                }
                continue;
            }
            if (addr_list != NULL) {
                freeaddrinfo(addr_list);
                addr_list = NULL;
                addr_cur = NULL;
            }
            state = WORKER_WAIT_READY;
            handshake_deadline_ms = monotonic_ms() + CHAT_CLIENT_ROUNDTRIP_TIMEOUT_MS;
            continue;
        }

        /* 3. Xả dữ liệu gửi non-blocking */
        if (state == WORKER_READY && (revents & POLLOUT) && tx_buf.length > tx_offset) {
            size_t rem = tx_buf.length - tx_offset;
            ssize_t sent = send(socket_fd, tx_buf.data + tx_offset, rem, MSG_NOSIGNAL);
            if (sent > 0) {
                wipe_memory(tx_buf.data + tx_offset, (size_t)sent);
                tx_offset += (size_t)sent;
                if (tx_offset == tx_buf.length) {
                    buffer_consume(&tx_buf, tx_buf.length);
                    tx_offset = 0;
                }
            } else if (sent == -1 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                    &tx_offset, &addr_list, &addr_cur);
                emit_state_event(bridge, "disconnected", current_host, current_port,
                                 "Đường truyền mạng bị gián đoạn khi đang gửi dữ liệu.");
                continue;
            }
        }

        /* 4. Đọc và bóc tách frame 4-byte big-endian từ socket */
        if (revents & (POLLIN | POLLHUP | POLLERR)) {
            unsigned char chunk[8192];
            size_t avail = rx_buf.capacity - rx_buf.length;
            if (avail == 0) {
                close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                    &tx_offset, &addr_list, &addr_cur);
                emit_state_event(bridge, "error", current_host, current_port,
                                 "Bộ đệm nhận vượt giới hạn an toàn.");
                continue;
            }
            size_t to_read = avail < sizeof(chunk) ? avail : sizeof(chunk);
            ssize_t n = recv(socket_fd, chunk, to_read, 0);
            if (n > 0) {
                if (buffer_append(&rx_buf, chunk, (size_t)n) != BUFFER_OK) {
                    close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                        &tx_offset, &addr_list, &addr_cur);
                    emit_state_event(bridge, "error", current_host, current_port,
                                     "Lỗi ghép dữ liệu vào bộ đệm nhận.");
                    continue;
                }

                FrameView view = {0};
                FrameResult peek_res;
                bool frame_err = false;
                while ((peek_res = frame_peek(&rx_buf, &view)) == FRAME_OK) {
                    if (state == WORKER_WAIT_READY) {
                        if (protocol_validate_ready_event(view.body, view.length) != PROTOCOL_OK) {
                            frame_err = true;
                            close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                                &tx_offset, &addr_list, &addr_cur);
                            emit_state_event(bridge, "error", current_host, current_port,
                                             "Phiên bản giao thức máy chủ không tương thích (yêu cầu protocol v1).");
                            break;
                        }
                        state = WORKER_READY;
                        cJSON *ready_doc = cJSON_ParseWithLength((const char *)view.body, view.length);
                        cJSON *ev = cJSON_CreateObject();
                        if (ev != NULL) {
                            cJSON_AddStringToObject(ev, "bridge_event", "state");
                            cJSON_AddStringToObject(ev, "state", "connected");
                            cJSON_AddStringToObject(ev, "host", current_host);
                            cJSON_AddNumberToObject(ev, "port", (double)current_port);
                            if (ready_doc != NULL) {
                                cJSON_AddItemToObject(ev, "ready", ready_doc);
                            }
                            emit_event_obj(bridge, ev);
                        } else {
                            cJSON_Delete(ready_doc);
                        }
                        frame_consume(&rx_buf);
                        continue;
                    }

                    /* Tự động trả lời heartbeat.pong ngay tại luồng C11 để không bao giờ trễ hạn 10s */
                    char ping_nonce[CHAT_HEARTBEAT_NONCE_HEX_LEN + 1];
                    if (protocol_parse_heartbeat_ping(view.body, view.length, ping_nonce) == PROTOCOL_OK) {
                        ByteBuffer pong_buf = {0};
                        if (buffer_init(&pong_buf, 256) == BUFFER_OK &&
                            protocol_encode_heartbeat_pong(ping_nonce, &pong_buf) == PROTOCOL_OK) {
                            if (tx_offset > 0 && tx_offset <= tx_buf.length) {
                                buffer_consume(&tx_buf, tx_offset);
                                tx_offset = 0;
                            }
                            (void)buffer_append(&tx_buf, pong_buf.data, pong_buf.length);
                        }
                        buffer_destroy(&pong_buf);

                        cJSON *hb_ev = cJSON_CreateObject();
                        if (hb_ev != NULL) {
                            cJSON_AddStringToObject(hb_ev, "bridge_event", "heartbeat");
                            cJSON_AddStringToObject(hb_ev, "nonce", ping_nonce);
                            emit_event_obj(bridge, hb_ev);
                        }
                        frame_consume(&rx_buf);
                        continue;
                    }

                    cJSON *parsed = cJSON_ParseWithLength((const char *)view.body, view.length);
                    if (parsed == NULL || !cJSON_IsObject(parsed)) {
                        cJSON_Delete(parsed);
                        frame_err = true;
                        close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                            &tx_offset, &addr_list, &addr_cur);
                        emit_state_event(bridge, "error", current_host, current_port,
                                         "Nhận được gói tin không hợp lệ từ máy chủ, đã đóng kết nối an toàn.");
                        break;
                    }

                    cJSON *frame_ev = cJSON_CreateObject();
                    if (frame_ev != NULL) {
                        cJSON_AddStringToObject(frame_ev, "bridge_event", "frame");
                        cJSON_AddItemToObject(frame_ev, "packet", parsed);
                        emit_event_obj(bridge, frame_ev);
                    } else {
                        cJSON_Delete(parsed);
                    }
                    frame_consume(&rx_buf);
                }

                if (!frame_err && peek_res != FRAME_NEED_MORE) {
                    close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                        &tx_offset, &addr_list, &addr_cur);
                    emit_state_event(bridge, "error", current_host, current_port,
                                     "Khung dữ liệu TCP bị hỏng độ dài (Invalid frame length).");
                }
            } else if (n == 0) {
                close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                    &tx_offset, &addr_list, &addr_cur);
                emit_state_event(bridge, "disconnected", current_host, current_port,
                                 "Máy chủ đã đóng kết nối.");
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                                    &tx_offset, &addr_list, &addr_cur);
                emit_state_event(bridge, "disconnected", current_host, current_port,
                                 "Mất kết nối mạng đột ngột tới máy chủ.");
            }
        }
    }

    close_worker_socket(&socket_fd, &state, &rx_buf, &tx_buf,
                        &tx_offset, &addr_list, &addr_cur);
    buffer_destroy(&rx_buf);
    buffer_destroy(&tx_buf);
    return NULL;
}

static bool enqueue_cmd(GuiBridge *bridge, BridgeCmdNode *node)
{
    if (bridge == NULL || node == NULL) {
        free_cmd_node(node);
        return false;
    }
    node->next = NULL;
    pthread_mutex_lock(&bridge->mutex);
    if (bridge->cmd_tail != NULL) {
        bridge->cmd_tail->next = node;
    } else {
        bridge->cmd_head = node;
    }
    bridge->cmd_tail = node;
    pthread_mutex_unlock(&bridge->mutex);

    char wake = 1;
    ssize_t w = write(bridge->wake_pipe[1], &wake, 1);
    (void)w;
    return true;
}

GuiBridge *gui_bridge_create(GuiBridgeEventFn on_event, void *user_data)
{
    GuiBridge *bridge = (GuiBridge *)calloc(1, sizeof(*bridge));
    if (bridge == NULL) {
        return NULL;
    }
    bridge->wake_pipe[0] = -1;
    bridge->wake_pipe[1] = -1;
    bridge->on_event = on_event;
    bridge->user_data = user_data;

    if (pipe(bridge->wake_pipe) != 0) {
        free(bridge);
        return NULL;
    }
    for (int i = 0; i < 2; ++i) {
        int fl = fcntl(bridge->wake_pipe[i], F_GETFL, 0);
        if (fl != -1) {
            (void)fcntl(bridge->wake_pipe[i], F_SETFL, fl | O_NONBLOCK);
        }
        int fdfl = fcntl(bridge->wake_pipe[i], F_GETFD, 0);
        if (fdfl != -1) {
            (void)fcntl(bridge->wake_pipe[i], F_SETFD, fdfl | FD_CLOEXEC);
        }
    }

    if (pthread_mutex_init(&bridge->mutex, NULL) != 0) {
        close(bridge->wake_pipe[0]);
        close(bridge->wake_pipe[1]);
        free(bridge);
        return NULL;
    }

    if (pthread_create(&bridge->thread, NULL, net_worker_main, bridge) != 0) {
        pthread_mutex_destroy(&bridge->mutex);
        close(bridge->wake_pipe[0]);
        close(bridge->wake_pipe[1]);
        free(bridge);
        return NULL;
    }
    bridge->thread_started = true;
    return bridge;
}

void gui_bridge_destroy(GuiBridge *bridge)
{
    if (bridge == NULL) {
        return;
    }
    if (bridge->thread_started) {
        BridgeCmdNode *stop = (BridgeCmdNode *)calloc(1, sizeof(*stop));
        if (stop != NULL) {
            stop->type = CMD_SHUTDOWN;
            enqueue_cmd(bridge, stop);
        }
        pthread_join(bridge->thread, NULL);
        bridge->thread_started = false;
    }

    pthread_mutex_lock(&bridge->mutex);
    BridgeCmdNode *cur = bridge->cmd_head;
    bridge->cmd_head = NULL;
    bridge->cmd_tail = NULL;
    pthread_mutex_unlock(&bridge->mutex);

    while (cur != NULL) {
        BridgeCmdNode *next = cur->next;
        free_cmd_node(cur);
        cur = next;
    }

    pthread_mutex_destroy(&bridge->mutex);
    if (bridge->wake_pipe[0] != -1) {
        close(bridge->wake_pipe[0]);
    }
    if (bridge->wake_pipe[1] != -1) {
        close(bridge->wake_pipe[1]);
    }
    free(bridge);
}

bool gui_bridge_connect(GuiBridge *bridge, const char *host, uint16_t port)
{
    if (bridge == NULL || host == NULL || host[0] == '\0' || port == 0) {
        return false;
    }
    BridgeCmdNode *cmd = (BridgeCmdNode *)calloc(1, sizeof(*cmd));
    if (cmd == NULL) {
        return false;
    }
    cmd->type = CMD_CONNECT;
    snprintf(cmd->host, sizeof(cmd->host), "%s", host);
    cmd->port = port;
    return enqueue_cmd(bridge, cmd);
}

bool gui_bridge_disconnect(GuiBridge *bridge)
{
    if (bridge == NULL) {
        return false;
    }
    BridgeCmdNode *cmd = (BridgeCmdNode *)calloc(1, sizeof(*cmd));
    if (cmd == NULL) {
        return false;
    }
    cmd->type = CMD_DISCONNECT;
    return enqueue_cmd(bridge, cmd);
}

bool gui_bridge_send_json(GuiBridge *bridge, const char *json_body, bool contains_secret)
{
    if (bridge == NULL || json_body == NULL || json_body[0] == '\0') {
        return false;
    }
    size_t len = strlen(json_body);
    if (len > CHAT_MAX_FRAME_BODY_BYTES) {
        return false;
    }
    BridgeCmdNode *cmd = (BridgeCmdNode *)calloc(1, sizeof(*cmd));
    if (cmd == NULL) {
        return false;
    }
    cmd->json_body = (char *)malloc(len + 1);
    if (cmd->json_body == NULL) {
        free(cmd);
        return false;
    }
    memcpy(cmd->json_body, json_body, len + 1);
    cmd->type = CMD_SEND_JSON;
    cmd->contains_secret = contains_secret;
    return enqueue_cmd(bridge, cmd);
}
