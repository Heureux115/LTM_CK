/* Cần khai báo sigaction() theo POSIX. */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "server/core/delivery_scheduler.h"
#include "server/core/rate_limit.h"
#include "server/core/router.h"
#include "server/core/session.h"
#include "server/db/db.h"
#include "server/logging/logger.h"
#include "server/net/connection.h"
#include "server/net/listener.h"
#include "server/services/password.h"
#include "shared/limits.h"
#include "shared/protocol.h"

/* Signal handler chỉ đặt cờ; vòng lặp chính mới đóng socket và dọn tài nguyên. */
static volatile sig_atomic_t stop_requested = 0;

static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static bool monotonic_ms_now(int64_t *out_ms)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return false;
    }
    *out_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    return true;
}

static const char *disconnect_reason(ConnectionReceiveResult result)
{
    switch (result) {
    case CONNECTION_RECEIVE_EOF:
        return "peer EOF";
    case CONNECTION_RECEIVE_INVALID_FRAME:
        return "invalid frame";
    case CONNECTION_RECEIVE_IO_ERROR:
        return "socket error";
    case CONNECTION_RECEIVE_INPUT_FULL:
        return "input buffer full";
    case CONNECTION_RECEIVE_OUTPUT_FULL:
        return "response output buffer full";
    case CONNECTION_RECEIVE_OUTPUT_TIMEOUT:
        return "response output stalled";
    case CONNECTION_RECEIVE_CLOSE_AFTER_FLUSH:
        return "final response flushed or close deadline reached";
    case CONNECTION_RECEIVE_HEARTBEAT_TIMEOUT:
        return "heartbeat pong timeout";
    case CONNECTION_RECEIVE_DELIVERY_ACK_TIMEOUT:
        return "delivery ACK timeout";
    case CONNECTION_RECEIVE_PARTIAL_FRAME_TIMEOUT:
        return "partial frame timeout";
    case CONNECTION_RECEIVE_AUTH_TIMEOUT:
        return "unauthenticated timeout";
    case CONNECTION_RECEIVE_OK:
        return "none";
    }
    return "unknown";
}

typedef struct {
    Connection *connections;
    size_t *connection_count;
    SessionManager *session_mgr;
} ServerNotificationContext;

static Connection *find_online_recipient_connection(ServerNotificationContext *ctx,
                                                    int64_t recipient_user_id)
{
    if (ctx == NULL || ctx->connections == NULL || ctx->session_mgr == NULL ||
        ctx->connection_count == NULL) {
        return NULL;
    }
    SessionEntry session;
    if (session_manager_find_by_user(ctx->session_mgr, recipient_user_id, &session) != SESSION_OK) {
        return NULL;
    }
    for (size_t i = 0; i < *ctx->connection_count; ++i) {
        Connection *c = &ctx->connections[i];
        char conn_id[32];
        snprintf(conn_id, sizeof(conn_id), "conn-%d", c->fd);
        if (strcmp(conn_id, session.connection_id) == 0 && c->generation == session.generation) {
            if (c->peer_eof || c->close_after_flush || c->delivery_fatal_timeout) {
                return NULL;
            }
            return c;
        }
    }
    return NULL;
}

static bool server_dispatch_notification(void *user_data,
                                         int64_t recipient_user_id,
                                         const ByteBuffer *frame_buf)
{
    if (frame_buf == NULL || frame_buf->data == NULL) {
        return false;
    }
    Connection *c = find_online_recipient_connection((ServerNotificationContext *)user_data,
                                                     recipient_user_id);
    if (c == NULL) {
        return false;
    }
    if (c->output_offset > 0) {
        if (buffer_consume(&c->output, c->output_offset) != BUFFER_OK) {
            return false;
        }
        c->output_offset = 0;
    }
    bool was_empty = (c->output.length == c->output_offset);
    if (buffer_append(&c->output, frame_buf->data, frame_buf->length) == BUFFER_OK) {
        if (was_empty && c->output_last_progress_ms == 0) {
            monotonic_ms_now(&c->output_last_progress_ms);
        }
        return true;
    }
    return false;
}

static bool server_dispatch_live_message(void *user_data,
                                         int64_t recipient_user_id,
                                         int64_t message_id,
                                         const char *scope,
                                         const ByteBuffer *frame_buf)
{
    if (frame_buf == NULL || frame_buf->data == NULL || scope == NULL || message_id <= 0) {
        return false;
    }
    Connection *c = find_online_recipient_connection((ServerNotificationContext *)user_data,
                                                     recipient_user_id);
    if (c == NULL) {
        return false;
    }
    if (delivery_tracker_has_message(&c->delivery_tracker, message_id, scope)) {
        return true;
    }
    /* Tôn trọng cửa sổ 32 tin in-flight và ngưỡng 256 KiB; tin chưa đẩy vẫn an toàn trong SQLite */
    if (delivery_tracker_is_full(&c->delivery_tracker)) {
        return false;
    }
    size_t current_queued = (c->output.length > c->output_offset) ?
                            (c->output.length - c->output_offset) : 0;
    if (current_queued >= CHAT_DELIVERY_OUTPUT_HIGH_WATER_BYTES) {
        return false;
    }
    if (c->output_offset > 0) {
        if (buffer_consume(&c->output, c->output_offset) != BUFFER_OK) {
            return false;
        }
        c->output_offset = 0;
    }
    bool was_empty = (c->output.length == c->output_offset);
    if (buffer_append(&c->output, frame_buf->data, frame_buf->length) != BUFFER_OK) {
        return false;
    }
    delivery_tracker_add(&c->delivery_tracker, message_id, scope, 1);
    if (was_empty && c->output_last_progress_ms == 0) {
        monotonic_ms_now(&c->output_last_progress_ms);
    }
    return true;
}

static void flush_shutdown_events(Connection *connections, size_t connection_count)
{
    if (connection_count == 0) {
        return;
    }
    for (size_t i = 0; i < connection_count; ++i) {
        Connection *c = &connections[i];
        if (c->fd < 0) {
            continue;
        }
        if (c->output_offset > 0 && c->output_offset <= c->output.length) {
            (void)buffer_consume(&c->output, c->output_offset);
            c->output_offset = 0;
        }
        (void)protocol_encode_server_shutdown_event("maintenance", 3000, &c->output);
        c->close_after_flush = true;
    }

    int64_t start_ms = 0;
    if (!monotonic_ms_now(&start_ms)) {
        return;
    }
    int64_t deadline_ms = start_ms + CHAT_CLOSE_FLUSH_TIMEOUT_MS;
    struct pollfd pfds[CHAT_MAX_CONNECTIONS];

    for (;;) {
        int64_t now_ms = 0;
        if (!monotonic_ms_now(&now_ms) || now_ms >= deadline_ms) {
            break;
        }
        nfds_t active = 0;
        size_t map_idx[CHAT_MAX_CONNECTIONS];
        for (size_t i = 0; i < connection_count; ++i) {
            if (connections[i].fd >= 0 &&
                connections[i].output.length > connections[i].output_offset) {
                pfds[active] = (struct pollfd){.fd = connections[i].fd, .events = POLLOUT};
                map_idx[active] = i;
                active++;
            }
        }
        if (active == 0) {
            break;
        }
        int timeout_ms = (int)(deadline_ms - now_ms);
        int rc = poll(pfds, active, timeout_ms > 100 ? 100 : timeout_ms);
        if (rc <= 0) {
            if (rc == -1 && errno == EINTR) {
                continue;
            }
            if (rc == -1) {
                break;
            }
            continue;
        }
        for (nfds_t k = 0; k < active; ++k) {
            Connection *c = &connections[map_idx[k]];
            if (pfds[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                c->output_offset = c->output.length;
            } else if (pfds[k].revents & POLLOUT) {
                if (!connection_flush(c)) {
                    c->output_offset = c->output.length;
                }
            }
        }
    }
}

static const char *resolve_env_or_default(const char *env_name, const char *default_val)
{
    const char *val = getenv(env_name);
    if (val == NULL || val[0] == '\0') {
        return default_val;
    }
    return val;
}

static bool resolve_port_env(const char *env_name, uint16_t default_port, uint16_t *out_port)
{
    const char *val = getenv(env_name);
    if (val == NULL || val[0] == '\0') {
        *out_port = default_port;
        return true;
    }
    char *endptr = NULL;
    errno = 0;
    long parsed = strtol(val, &endptr, 10);
    if (errno != 0 || endptr == val || *endptr != '\0' || parsed < 0 || parsed > 65535) {
        return false;
    }
    *out_port = (uint16_t)parsed;
    return true;
}

int main(void)
{
    const char *bind_host = resolve_env_or_default("CHAT_HOST", CHAT_DEFAULT_HOST);
    uint16_t bind_port = 0;
    if (!resolve_port_env("CHAT_PORT", CHAT_DEFAULT_PORT, &bind_port)) {
        fputs("Invalid CHAT_PORT environment value (expected 0..65535)\n", stderr);
        return EXIT_FAILURE;
    }
    const char *db_path = resolve_env_or_default("CHAT_DB_PATH", CHAT_DEFAULT_DB_PATH);
    const char *log_path = resolve_env_or_default("CHAT_LOG_PATH", CHAT_DEFAULT_LOG_PATH);
    const char *disable_rl_env = getenv("CHAT_DISABLE_RATE_LIMIT");
    bool disable_rate_limit = (disable_rl_env != NULL && strcmp(disable_rl_env, "1") == 0);

    puts("TCP Chat Server");
    printf("Configured address: %s:%u\n", bind_host, (unsigned)bind_port);

    logger_global_init(log_path);
    log_info("server.start", "SUCCESS", NULL, "none", "network", bind_host);

    if (!password_init()) {
        fputs("Cannot initialize libsodium\n", stderr);
        log_error("server.start", "FAILURE", NULL, "none", "crypto", "libsodium", "INIT_FAILED");
        logger_global_close();
        return EXIT_FAILURE;
    }
    /* Tính sẵn dummy Argon2id hash khi khởi động để không chặn vòng poll() ở login đầu tiên */
    (void)password_get_dummy_hash();

    signal(SIGPIPE, SIG_IGN);

    int listener_fd = listener_open(bind_host, bind_port, CHAT_LISTEN_BACKLOG);
    if (listener_fd == -1) {
        perror("Cannot open listening socket");
        log_error("server.start", "FAILURE", NULL, "none", "socket", bind_host, "EADDRINUSE");
        logger_global_close();
        return EXIT_FAILURE;
    }

    uint16_t actual_port = bind_port;
    struct sockaddr_in bound_addr = {0};
    socklen_t bound_len = sizeof(bound_addr);
    if (getsockname(listener_fd, (struct sockaddr *)&bound_addr, &bound_len) == 0) {
        actual_port = ntohs(bound_addr.sin_port);
    }

    struct sigaction stop_action = {0};
    stop_action.sa_handler = request_stop;
    if (sigemptyset(&stop_action.sa_mask) == -1 ||
        sigaction(SIGINT, &stop_action, NULL) == -1 ||
        sigaction(SIGTERM, &stop_action, NULL) == -1) {
        perror("Cannot install shutdown handler");
        close(listener_fd);
        logger_global_close();
        return EXIT_FAILURE;
    }

    int exit_status = EXIT_SUCCESS;

    Database db = {0};
    DbResult db_res = db_open(db_path, &db);
    if (db_res != DB_OK) {
        fprintf(stderr, "Cannot open database '%s': %s\n",
                db_path, db_result_name(db_res));
        log_error("db.open", "FAILURE", NULL, "none", "database", db_path, db_result_name(db_res));
        close(listener_fd);
        logger_global_close();
        return EXIT_FAILURE;
    }

    printf("Listening on %s:%u\n", bind_host, (unsigned)actual_port);
    puts("Listening for TCP connections; press Ctrl+C to stop.");
    fflush(stdout);

    SessionManager session_mgr;
    session_manager_init(&session_mgr);

    static RateLimiter rate_limiter;
    rate_limiter_init(&rate_limiter);
    if (!disable_rate_limit) {
        router_set_rate_limiter(&rate_limiter);
    } else {
        router_set_rate_limiter(NULL);
        log_info("server.rate_limit", "DISABLED", NULL, "none", "config", "CHAT_DISABLE_RATE_LIMIT");
    }

    /* Mỗi slot đang dùng có một fd và input buffer; pollfds được dựng lại mỗi lượt. */
    Connection connections[CHAT_MAX_CONNECTIONS] = {0};
    size_t connection_count = 0;
    struct pollfd pollfds[CHAT_MAX_CONNECTIONS + 1] = {0};

    ServerNotificationContext notif_ctx = {
        .connections = connections,
        .connection_count = &connection_count,
        .session_mgr = &session_mgr
    };
    router_set_notification_dispatcher(server_dispatch_notification, &notif_ctx);
    router_set_message_delivery_dispatcher(server_dispatch_live_message, &notif_ctx);

    DeliverySchedulerContext delivery_sched_ctx = {
        .connections = connections,
        .connection_count = &connection_count,
        .session_mgr = &session_mgr,
        .db = &db
    };

    while (!stop_requested) {
        pollfds[0] = (struct pollfd){.fd = listener_fd, .events = POLLIN};
        bool pending_frame = false;
        for (size_t index = 0; index < connection_count; ++index) {
            pollfds[index + 1] = (struct pollfd){.fd = connections[index].fd,
                                                .events = connections[index].peer_eof ||
                                                          connections[index].close_after_flush ?
                                                          0 : POLLIN};
            /* Chỉ theo dõi POLLOUT khi có byte chờ gửi, tránh busy loop. */
            if (connections[index].output.length > connections[index].output_offset) {
                pollfds[index + 1].events |= POLLOUT;
            }
            pending_frame |= connections[index].pending_frame ||
                             connections[index].delivery_fatal_timeout;
        }

        /* Frame còn sẵn trong RAM phải được xử lý ngay, không đợi thêm byte TCP. */
        int ready_count = poll(pollfds, connection_count + 1, pending_frame ? 0 : 1000);
        if (ready_count == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("Cannot poll listening socket");
            exit_status = EXIT_FAILURE;
            break;
        }
        if (pollfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fputs("Listening socket failed\n", stderr);
            exit_status = EXIT_FAILURE;
            break;
        }

        /* Duyệt ngược để swap-remove client đã đóng mà không lệch chỉ số poll. */
        for (size_t cursor = connection_count; cursor > 0; --cursor) {
            size_t index = cursor - 1;
            short events = pollfds[index + 1].revents;
            bool output_timed_out = connection_output_timed_out(&connections[index]);
            bool close_timed_out = connection_close_timed_out(&connections[index]);
            bool heartbeat_timed_out = connection_heartbeat_timed_out(&connections[index]);
            bool fatal_ack_timed_out = connection_delivery_fatal_timed_out(&connections[index]);
            bool partial_timed_out = connection_partial_frame_timed_out(&connections[index]);
            bool unauth_timed_out = connection_unauth_timed_out(&connections[index]);
            if (!(events & (POLLIN | POLLOUT | POLLHUP | POLLERR | POLLNVAL)) &&
                !connections[index].pending_frame && !output_timed_out &&
                !close_timed_out && !heartbeat_timed_out && !fatal_ack_timed_out &&
                !partial_timed_out && !unauth_timed_out &&
                !(connections[index].close_after_flush &&
                  connections[index].output.length == connections[index].output_offset)) {
                continue;
            }

            size_t frames_processed = 0;
            ConnectionReceiveResult result = CONNECTION_RECEIVE_OK;
            if (close_timed_out) {
                result = CONNECTION_RECEIVE_CLOSE_AFTER_FLUSH;
            } else if (heartbeat_timed_out) {
                result = CONNECTION_RECEIVE_HEARTBEAT_TIMEOUT;
            } else if (output_timed_out) {
                result = CONNECTION_RECEIVE_OUTPUT_TIMEOUT;
            } else if (fatal_ack_timed_out) {
                result = CONNECTION_RECEIVE_DELIVERY_ACK_TIMEOUT;
            } else if (partial_timed_out) {
                result = CONNECTION_RECEIVE_PARTIAL_FRAME_TIMEOUT;
            } else if (unauth_timed_out) {
                result = CONNECTION_RECEIVE_AUTH_TIMEOUT;
            } else if (events & (POLLERR | POLLNVAL)) {
                result = CONNECTION_RECEIVE_IO_ERROR;
            } else {
                /* Xả output cũ trước khi xếp thêm frame để giảm nguy cơ đầy queue. */
                if ((events & POLLOUT) && !connection_flush(&connections[index])) {
                    result = CONNECTION_RECEIVE_IO_ERROR;
                }
                if (result == CONNECTION_RECEIVE_OK &&
                    !connections[index].peer_eof && !connections[index].close_after_flush &&
                    ((events & (POLLIN | POLLHUP)) || connections[index].pending_frame)) {
                    result = connection_receive(&connections[index], &frames_processed);
                }
            }
            if (frames_processed != 0) {
                printf("Received %zu complete frame(s) from a client.\n", frames_processed);
            }
            /* Peer ngừng gửi không có nghĩa peer đã ngừng đọc: xả hết response rồi đóng. */
            if (result == CONNECTION_RECEIVE_EOF &&
                connections[index].output.length > connections[index].output_offset) {
                continue;
            }
            if (result == CONNECTION_RECEIVE_OK && connections[index].peer_eof &&
                connections[index].output.length == connections[index].output_offset) {
                result = CONNECTION_RECEIVE_EOF;
            }
            if (result == CONNECTION_RECEIVE_OK && connections[index].close_after_flush &&
                connections[index].output.length == connections[index].output_offset) {
                result = CONNECTION_RECEIVE_CLOSE_AFTER_FLUSH;
            }
            if (result == CONNECTION_RECEIVE_OK) {
                if (connection_needs_heartbeat_ping(&connections[index])) {
                    char nonce[CHAT_HEARTBEAT_NONCE_HEX_LEN + 1];
                    int64_t now_ms = 0;
                    if (monotonic_ms_now(&now_ms) &&
                        protocol_generate_nonce_hex(nonce, sizeof(nonce))) {
                        if (connection_queue_heartbeat_ping(
                                &connections[index], nonce,
                                now_ms + CHAT_HEARTBEAT_PONG_TIMEOUT_MS)) {
                            puts("Idle connection; queued heartbeat.ping.");
                        }
                    }
                }
                continue;
            }

            char conn_id_str[32];
            snprintf(conn_id_str, sizeof(conn_id_str), "conn-%d", connections[index].fd);
            log_info("transport.disconnect", "SUCCESS", NULL, conn_id_str, "connection", disconnect_reason(result));
            printf("Client disconnected (%s).\n", disconnect_reason(result));
            connection_destroy(&connections[index]);
            --connection_count;
            if (index != connection_count) {
                connections[index] = connections[connection_count];
            }
            connections[connection_count] = (Connection){0};
        }

        if (pollfds[0].revents & POLLIN) {
            /* Mỗi lượt xử lý tối đa 16 kết nối đang chờ, không phải 16 client tối đa. */
            for (int accepted_count = 0; accepted_count < 16; ++accepted_count) {
                struct sockaddr_in peer_address = {0};
                int client_fd = listener_accept(listener_fd, &peer_address);
                if (client_fd == -1) {
                    /* Hàng đợi đã rỗng: trở lại poll(), không xem là lỗi. */
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    if (errno == EINTR || errno == ECONNABORTED) {
                        continue;
                    }
                    perror("Cannot accept TCP connection");
                    exit_status = EXIT_FAILURE;
                    stop_requested = 1;
                    break;
                }
                if (connection_count == CHAT_MAX_CONNECTIONS) {
                    puts("Connection limit reached; closing new client.");
                    close(client_fd);
                    continue;
                }

                if (connection_init(&connections[connection_count], client_fd) != BUFFER_OK) {
                    fputs("Cannot initialize client input buffer\n", stderr);
                    close(client_fd);
                    continue;
                }
                char peer_ip[INET_ADDRSTRLEN] = "127.0.0.1";
                (void)inet_ntop(AF_INET, &peer_address.sin_addr, peer_ip, sizeof(peer_ip));
                connection_set_peer_ip(&connections[connection_count], peer_ip);
                connection_set_db(&connections[connection_count], &db);
                connection_set_session_manager(&connections[connection_count], &session_mgr);
                if (!connection_queue_ready(&connections[connection_count])) {
                    fputs("Cannot queue connection.ready event\n", stderr);
                    connection_destroy(&connections[connection_count]);
                    continue;
                }
                ++connection_count;
                char conn_id_str[32];
                snprintf(conn_id_str, sizeof(conn_id_str), "conn-%d", client_fd);
                log_info("transport.accept", "SUCCESS", NULL, conn_id_str, "connection", peer_ip);
                puts("Accepted TCP client; connection.ready queued.");
            }
        }

        /* Chạy ở MỌI lượt poll() để giao tin offline và retry ACK hết hạn 15s (vá P0-1) */
        delivery_scheduler_tick(&delivery_sched_ctx);
    }

    if (close(listener_fd) == -1) {
        perror("Cannot close listening socket");
        exit_status = EXIT_FAILURE;
    }

    flush_shutdown_events(connections, connection_count);

    for (size_t index = 0; index < connection_count; ++index) {
        connection_destroy(&connections[index]);
    }
    router_set_rate_limiter(NULL);
    router_set_message_delivery_dispatcher(NULL, NULL);
    router_set_notification_dispatcher(NULL, NULL);
    db_close(&db);
    log_info("server.stop", "SUCCESS", NULL, "none", "server", "shutdown");
    logger_global_close();
    puts("Server stopped.");

    return exit_status;
}
