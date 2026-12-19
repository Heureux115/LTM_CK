#define _POSIX_C_SOURCE 200809L

#include "server/core/router.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <limits.h>

#include "server/logging/logger.h"
#include "server/services/auth.h"
#include "server/services/friends.h"
#include "server/services/groups.h"
#include "server/services/messages.h"
#include "server/services/password.h"
#include "server/repos/activity_repo.h"
#include "server/repos/group_repo.h"
#include "server/repos/user_repo.h"
#include "shared/protocol.h"

static RouterNotificationFn g_notification_dispatcher = NULL;
static void *g_notification_user_data = NULL;
static RouterMessageDeliveryFn g_message_delivery_dispatcher = NULL;
static void *g_message_delivery_user_data = NULL;
static RateLimiter *g_rate_limiter = NULL;

void router_set_notification_dispatcher(RouterNotificationFn fn, void *user_data)
{
    g_notification_dispatcher = fn;
    g_notification_user_data = user_data;
}

void router_set_message_delivery_dispatcher(RouterMessageDeliveryFn fn, void *user_data)
{
    g_message_delivery_dispatcher = fn;
    g_message_delivery_user_data = user_data;
}

void router_set_rate_limiter(RateLimiter *limiter)
{
    g_rate_limiter = limiter;
}

void router_notify_connection_closed(const char *connection_id)
{
    if (g_rate_limiter != NULL) {
        rate_limiter_remove_connection(g_rate_limiter, connection_id);
    }
}

static bool dispatch_live_message_event(int64_t recipient_user_id,
                                        int64_t message_id,
                                        const char *scope,
                                        const ByteBuffer *frame_buf)
{
    if (g_message_delivery_dispatcher != NULL) {
        return g_message_delivery_dispatcher(g_message_delivery_user_data,
                                             recipient_user_id,
                                             message_id,
                                             scope,
                                             frame_buf);
    }
    if (g_notification_dispatcher != NULL) {
        return g_notification_dispatcher(g_notification_user_data,
                                         recipient_user_id,
                                         frame_buf);
    }
    return false;
}

void router_broadcast_presence(Database *db, const SessionManager *session_mgr,
                               int64_t user_id, bool online, const char *reason, int64_t now_ms)
{
    if (g_notification_dispatcher == NULL || db == NULL || session_mgr == NULL ||
        user_id <= 0 || reason == NULL) {
        return;
    }

    if (now_ms == 0) {
        struct timespec now;
        if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
            now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
        }
    }

    ByteBuffer event_buf = {0};
    if (buffer_init(&event_buf, 512) != BUFFER_OK) {
        return;
    }

    if (protocol_encode_presence_changed_event(user_id, online, reason, now_ms, &event_buf) != PROTOCOL_OK) {
        buffer_destroy(&event_buf);
        return;
    }

    int64_t after_id = 0;
    FriendRecord records[32];
    size_t count = 0;
    bool has_more = false;

    do {
        FriendRepoResult fres = friend_repo_list_friends(
            db, user_id, after_id, 32, records, &count, &has_more);
        if (fres != FRIEND_REPO_OK || count == 0) {
            break;
        }
        for (size_t i = 0; i < count; i++) {
            int64_t fid = records[i].friend_user_id;
            if (session_manager_is_user_online(session_mgr, fid)) {
                g_notification_dispatcher(g_notification_user_data, fid, &event_buf);
            }
            after_id = fid;
        }
    } while (has_more && count > 0);

    buffer_destroy(&event_buf);
}

static bool parse_positive_decimal_i64(const char *s, int64_t *out_val)
{
    if (s == NULL || out_val == NULL || s[0] < '1' || s[0] > '9') {
        return false;
    }
    uint64_t acc = 0;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        uint64_t digit = (uint64_t)(s[i] - '0');
        if (acc > ((uint64_t)INT64_MAX - digit) / 10u) {
            return false;
        }
        acc = acc * 10u + digit;
    }
    *out_val = (int64_t)acc;
    return true;
}

static bool parse_json_id_field(const cJSON *item, int64_t *out_id)
{
    if (item == NULL || out_id == NULL || !cJSON_IsString(item) || item->valuestring == NULL) {
        return false;
    }
    return parse_positive_decimal_i64(item->valuestring, out_id);
}

static bool parse_json_after_id_field(const cJSON *item, int64_t *out_after_id)
{
    if (out_after_id == NULL) {
        return false;
    }
    if (item == NULL) {
        *out_after_id = 0;
        return true;
    }
    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        return false;
    }
    if (strcmp(item->valuestring, "0") == 0) {
        *out_after_id = 0;
        return true;
    }
    return parse_positive_decimal_i64(item->valuestring, out_after_id);
}

static bool parse_json_limit_field(const cJSON *item, int *out_limit, int default_limit)
{
    if (out_limit == NULL) {
        return false;
    }
    if (item == NULL) {
        *out_limit = default_limit;
        return true;
    }
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    double d = item->valuedouble;
    if (!(d >= 1.0 && d <= 32.0)) {
        return false;
    }
    int iv = (int)d;
    if ((double)iv != d) {
        return false;
    }
    *out_limit = iv;
    return true;
}

static ProtocolErrorCode storage_error_code(const Database *db, bool *out_is_retryable)
{
    if (db != NULL && db_was_busy(db)) {
        if (out_is_retryable != NULL) {
            *out_is_retryable = true;
        }
        return PROTOCOL_ERROR_TEMPORARY_UNAVAILABLE;
    }
    return PROTOCOL_ERROR_STORAGE;
}

static ProtocolErrorCode map_group_service_error_code(GroupServiceResult res,
                                                      const Database *db,
                                                      bool *out_is_retryable)
{
    switch (res) {
    case GROUP_SERVICE_VALIDATION_ERROR:
    case GROUP_SERVICE_INVALID_ARGUMENT:
        return PROTOCOL_ERROR_VALIDATION;
    case GROUP_SERVICE_IDEMPOTENCY_CONFLICT:
        return PROTOCOL_ERROR_IDEMPOTENCY_CONFLICT;
    case GROUP_SERVICE_NOT_FOUND:
        return PROTOCOL_ERROR_NOT_FOUND;
    case GROUP_SERVICE_FORBIDDEN:
        return PROTOCOL_ERROR_FORBIDDEN;
    case GROUP_SERVICE_CONFLICT:
        return PROTOCOL_ERROR_CONFLICT;
    case GROUP_SERVICE_GROUP_CLOSED:
        return PROTOCOL_ERROR_GROUP_CLOSED;
    case GROUP_SERVICE_LIMIT_EXCEEDED:
        return PROTOCOL_ERROR_LIMIT_EXCEEDED;
    case GROUP_SERVICE_STORAGE_ERROR:
        return storage_error_code(db, out_is_retryable);
    case GROUP_SERVICE_INTERNAL_ERROR:
    default:
        return PROTOCOL_ERROR_INTERNAL;
    }
}

static bool is_auth_required_type(const char *type)
{
    if (type == NULL) {
        return false;
    }
    if (strcmp(type, "auth.logout") == 0 ||
        strcmp(type, "delivery.ack") == 0 ||
        strncmp(type, "friend.", 7) == 0 ||
        strncmp(type, "direct.", 7) == 0 ||
        strncmp(type, "group.", 6) == 0) {
        return true;
    }
    return false;
}

static bool is_unauthenticated_only_type(const char *type)
{
    if (type == NULL) {
        return false;
    }
    return (strcmp(type, "auth.register") == 0 || strcmp(type, "auth.login") == 0);
}

static void wipe_request_secrets(ProtocolRequest *request)
{
    if (request == NULL || request->data == NULL || !cJSON_IsObject(request->data)) {
        return;
    }
    if (is_unauthenticated_only_type(request->type)) {
        cJSON *pw = cJSON_GetObjectItemCaseSensitive((cJSON *)request->data, "password");
        if (cJSON_IsString(pw) && pw->valuestring != NULL) {
            size_t len = strlen(pw->valuestring);
            if (len > 0) {
                password_wipe(pw->valuestring, len);
            }
        }
    }
}

static void destroy_request_safely(ProtocolRequest *request)
{
    wipe_request_secrets(request);
    protocol_request_destroy(request);
}

static int compare_cjson_keys(const void *a, const void *b)
{
    const cJSON *ca = *(const cJSON *const *)a;
    const cJSON *cb = *(const cJSON *const *)b;
    const char *ka = (ca != NULL && ca->string != NULL) ? ca->string : "";
    const char *kb = (cb != NULL && cb->string != NULL) ? cb->string : "";
    return strcmp(ka, kb);
}

static cJSON *clone_canonical_json(const cJSON *item)
{
    if (item == NULL) {
        return NULL;
    }
    if (cJSON_IsObject(item)) {
        cJSON *obj = cJSON_CreateObject();
        if (obj == NULL) {
            return NULL;
        }
        size_t count = 0;
        for (const cJSON *c = item->child; c != NULL; c = c->next) {
            count++;
        }
        if (count == 0) {
            return obj;
        }
        const cJSON **children = (const cJSON **)malloc(count * sizeof(*children));
        if (children == NULL) {
            cJSON_Delete(obj);
            return NULL;
        }
        size_t idx = 0;
        for (const cJSON *c = item->child; c != NULL; c = c->next) {
            children[idx++] = c;
        }
        qsort(children, count, sizeof(*children), compare_cjson_keys);
        for (size_t i = 0; i < count; ++i) {
            cJSON *cloned_child = clone_canonical_json(children[i]);
            if (cloned_child == NULL ||
                !cJSON_AddItemToObject(obj, children[i]->string, cloned_child)) {
                cJSON_Delete(cloned_child);
                free(children);
                cJSON_Delete(obj);
                return NULL;
            }
        }
        free(children);
        return obj;
    }
    if (cJSON_IsArray(item)) {
        cJSON *arr = cJSON_CreateArray();
        if (arr == NULL) {
            return NULL;
        }
        for (const cJSON *c = item->child; c != NULL; c = c->next) {
            cJSON *cloned_elem = clone_canonical_json(c);
            if (cloned_elem == NULL || !cJSON_AddItemToArray(arr, cloned_elem)) {
                cJSON_Delete(cloned_elem);
                cJSON_Delete(arr);
                return NULL;
            }
        }
        return arr;
    }
    return cJSON_Duplicate(item, false);
}

static char *serialize_canonical_json(const cJSON *item)
{
    cJSON *canon = clone_canonical_json(item);
    if (canon == NULL) {
        return NULL;
    }
    char *printed = cJSON_PrintUnformatted(canon);
    cJSON_Delete(canon);
    return printed;
}

static RouterResult encoded_result(ProtocolResult result, bool close_after_flush)
{
    switch (result) {
    case PROTOCOL_OK:
        return close_after_flush ? ROUTER_CLOSE_AFTER_FLUSH : ROUTER_OK;
    case PROTOCOL_OUTPUT_FULL:
        return ROUTER_OUTPUT_FULL;
    case PROTOCOL_INVALID_JSON:
    case PROTOCOL_INVALID_REQUEST:
    case PROTOCOL_UNSUPPORTED_VERSION:
    case PROTOCOL_ALLOCATION_ERROR:
        return ROUTER_INTERNAL_ERROR;
    }
    return ROUTER_INTERNAL_ERROR;
}

RouterResult router_handle_frame(const unsigned char *body, size_t length,
                                  ByteBuffer *output,
                                  RequestCache *cache,
                                  uint64_t *high_water_request_id,
                                  Database *db,
                                  SessionManager *session_mgr,
                                  const char *connection_id,
                                  uint64_t connection_generation)
{
    return router_handle_frame_ex(body, length, output, cache, high_water_request_id,
                                  db, session_mgr, connection_id, connection_generation,
                                  NULL, NULL);
}

RouterResult router_handle_frame_ex(const unsigned char *body, size_t length,
                                    ByteBuffer *output,
                                    RequestCache *cache,
                                    uint64_t *high_water_request_id,
                                    Database *db,
                                    SessionManager *session_mgr,
                                    const char *connection_id,
                                    uint64_t connection_generation,
                                    DeliveryTracker *delivery_tracker,
                                    const char *peer_ip)
{
    ProtocolRequest request = {0};
    ProtocolResult parsed = protocol_parse_request(body, length, &request);
    if (parsed != PROTOCOL_OK) {
        if (parsed == PROTOCOL_UNSUPPORTED_VERSION) {
            log_warn("protocol.parse", "FAILURE", NULL, connection_id, "frame", "none", "UNSUPPORTED_VERSION");
            ProtocolResult encoded = protocol_encode_error_response(
                &request, PROTOCOL_ERROR_UNSUPPORTED_VERSION, output);
            destroy_request_safely(&request);
            return encoded_result(encoded, true);
        }
        if (parsed == PROTOCOL_ALLOCATION_ERROR) {
            return ROUTER_INTERNAL_ERROR;
        }
        ProtocolErrorCode code = parsed == PROTOCOL_INVALID_JSON ?
                                 PROTOCOL_ERROR_INVALID_JSON : PROTOCOL_ERROR_INVALID_REQUEST;
        log_warn("protocol.parse", "FAILURE", NULL, connection_id, "frame", "none",
                 parsed == PROTOCOL_INVALID_JSON ? "INVALID_JSON" : "INVALID_REQUEST");
        return encoded_result(protocol_encode_protocol_error(code, output), true);
    }

    uint64_t req_id = 0;
    if ((cache != NULL && high_water_request_id != NULL) || request.request_id != NULL) {
        if (!protocol_parse_request_id(request.request_id, &req_id)) {
            log_warn("protocol.parse", "FAILURE", NULL, connection_id, "frame", "none", "INVALID_REQUEST");
            destroy_request_safely(&request);
            return encoded_result(protocol_encode_protocol_error(
                PROTOCOL_ERROR_INVALID_REQUEST, output), true);
        }
    }

    /* Rate limit ở mức connection trước khi chạm replay cache hoặc nghiệp vụ */
    if (g_rate_limiter != NULL) {
        int64_t retry_after_ms = 0;
        bool close_conn = false;
        if (!rate_limiter_allow_request(g_rate_limiter, connection_id, connection_generation,
                                        request.type, 0, &retry_after_ms, &close_conn)) {
            log_warn(request.type, "FAILURE", NULL, connection_id, "rate_limit", "request", "RATE_LIMITED");
            ProtocolResult encoded = protocol_encode_rate_limited_response(
                &request, retry_after_ms, output);
            destroy_request_safely(&request);
            return encoded_result(encoded, close_conn);
        }
    }

    bool is_sensitive_auth = is_unauthenticated_only_type(request.type);
    char *data_json = NULL;
    if (cache != NULL && high_water_request_id != NULL) {
        if (!is_sensitive_auth) {
            data_json = serialize_canonical_json(request.data);
            if (data_json == NULL) {
                destroy_request_safely(&request);
                return ROUTER_INTERNAL_ERROR;
            }
        }
        const char *lookup_data = is_sensitive_auth ? "" : data_json;
        const RequestCacheEntry *cached_entry = NULL;
        CacheLookupResult lookup = request_cache_check(cache, *high_water_request_id,
                                                       req_id, request.type, lookup_data,
                                                       &cached_entry);
        if (lookup == CACHE_LOOKUP_MATCH) {
            if (data_json != NULL) {
                cJSON_free(data_json);
            }
            BufferResult app_res = buffer_append(output, cached_entry->response_frame,
                                                 cached_entry->response_frame_length);
            destroy_request_safely(&request);
            return (app_res == BUFFER_OK) ? ROUTER_OK : ROUTER_OUTPUT_FULL;
        }
        if (lookup == CACHE_LOOKUP_REUSED) {
            if (data_json != NULL) {
                cJSON_free(data_json);
            }
            ProtocolResult encoded = protocol_encode_error_response(
                &request, PROTOCOL_ERROR_REQUEST_ID_REUSED, output);
            destroy_request_safely(&request);
            return encoded_result(encoded, false);
        }
        if (lookup == CACHE_LOOKUP_EXPIRED) {
            if (data_json != NULL) {
                cJSON_free(data_json);
            }
            ProtocolResult encoded = protocol_encode_error_response(
                &request, PROTOCOL_ERROR_REQUEST_ID_EXPIRED, output);
            destroy_request_safely(&request);
            return encoded_result(encoded, false);
        }
    }

    /* Authentication Gate: Kiểm tra phân quyền wire protocol (A, U, B) */
    int64_t authenticated_user_id = 0;
    bool is_authenticated = false;
    if (session_mgr != NULL && connection_id != NULL) {
        is_authenticated = session_manager_is_connection_authenticated(
            session_mgr, connection_id, &authenticated_user_id);
    }

    /* Nhóm U (Unauthenticated only): từ chối nếu kết nối đã đăng nhập */
    if (is_authenticated && is_sensitive_auth) {
        if (cache != NULL && high_water_request_id != NULL && req_id > *high_water_request_id) {
            *high_water_request_id = req_id;
        }
        ProtocolResult encoded = protocol_encode_error_response(
            &request, PROTOCOL_ERROR_ALREADY_AUTHENTICATED, output);
        if (data_json != NULL) {
            cJSON_free(data_json);
            data_json = NULL;
        }
        destroy_request_safely(&request);
        return encoded_result(encoded, false);
    }

    /* Nhóm A (Authenticated only): từ chối nếu kết nối chưa đăng nhập (không chạm nghiệp vụ) */
    if (!is_authenticated && is_auth_required_type(request.type)) {
        if (cache != NULL && high_water_request_id != NULL && req_id > *high_water_request_id) {
            *high_water_request_id = req_id;
        }
        ProtocolResult encoded = protocol_encode_error_response(
            &request, PROTOCOL_ERROR_AUTH_REQUIRED, output);
        if (data_json != NULL) {
            cJSON_free(data_json);
            data_json = NULL;
        }
        destroy_request_safely(&request);
        return encoded_result(encoded, false);
    }

    /* Router nghiệp vụ đứng giữa parser JSON và queue socket. */
    size_t before_length = output != NULL ? output->length : 0;
    bool should_cache = !is_sensitive_auth;
    bool is_retryable_error = false;
    RouterResult result;

    if (strcmp(request.type, "system.ping") == 0) {
        if (request.data->child != NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else {
            struct timespec now;
            if (clock_gettime(CLOCK_REALTIME, &now) == -1) {
                result = ROUTER_INTERNAL_ERROR;
            } else {
                int64_t server_time_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
                result = encoded_result(protocol_encode_ping_response(
                    &request, server_time_ms, output), false);
            }
        }
    } else if (strcmp(request.type, "connection.close") == 0) {
        if (request.data->child != NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else {
            if (session_mgr != NULL && connection_id != NULL) {
                int64_t unbind_uid = 0;
                SessionResult unbind_res = session_manager_unbind_by_connection(
                    session_mgr, connection_id, connection_generation, &unbind_uid);
                if (unbind_res == SESSION_OK && db != NULL) {
                    struct timespec now;
                    int64_t now_ms = 0;
                    if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                        now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
                    }
                    (void)user_repo_update_last_seen(db, unbind_uid, now_ms);
                    char uid_str[32];
                    snprintf(uid_str, sizeof(uid_str), "%lld", (long long)unbind_uid);
                    activity_repo_log(db, now_ms, ACTIVITY_LEVEL_INFO, &unbind_uid,
                                      connection_id, "connection.close", ACTIVITY_OUTCOME_SUCCESS,
                                      ACTIVITY_TARGET_CONNECTION, uid_str, NULL, NULL);
                    log_info("connection.close", "SUCCESS", &unbind_uid, connection_id, "connection", uid_str);
                    router_broadcast_presence(db, session_mgr, unbind_uid, false, "quit", now_ms);
                }
            }
            result = encoded_result(protocol_encode_close_response(&request, output), true);
        }
    } else if (strcmp(request.type, "auth.register") == 0) {
        /* Không lưu thông tin đăng ký chứa mật khẩu trong replay cache (W02) */
        should_cache = false;
        if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            cJSON *username_item = cJSON_GetObjectItemCaseSensitive(request.data, "username");
            cJSON *password_item = cJSON_GetObjectItemCaseSensitive(request.data, "password");
            if (!cJSON_IsString(username_item) || username_item->valuestring == NULL ||
                !cJSON_IsString(password_item) || password_item->valuestring == NULL ||
                cJSON_GetArraySize(request.data) != 2) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                int64_t retry_after_ms = 0;
                bool close_conn = false;
                if (g_rate_limiter != NULL &&
                    !rate_limiter_allow_auth(g_rate_limiter, connection_id, connection_generation,
                                             peer_ip, 0, &retry_after_ms, &close_conn)) {
                    is_retryable_error = true;
                    log_warn("auth.register", "FAILURE", NULL, connection_id, "rate_limit", "auth", "RATE_LIMITED");
                    result = encoded_result(protocol_encode_rate_limited_response(
                        &request, retry_after_ms, output), close_conn);
                } else {
                    struct timespec now;
                    int64_t now_ms = 0;
                    if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                        now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
                    }
                    UserRecord new_user = {0};
                    size_t pw_len = strlen(password_item->valuestring);
                    AuthServiceResult auth_res = auth_service_register(
                        db,
                        username_item->valuestring,
                        password_item->valuestring,
                        pw_len,
                        connection_id,
                        now_ms,
                        &new_user);

                    /* Xóa an toàn mật khẩu plaintext trong valuestring */
                    password_wipe(password_item->valuestring, pw_len);
                    password_wipe(new_user.password_hash, sizeof(new_user.password_hash));

                    if (auth_res == AUTH_SERVICE_OK) {
                        char uid_str[32];
                        snprintf(uid_str, sizeof(uid_str), "%lld", (long long)new_user.user_id);
                        log_info("auth.register", "SUCCESS", &new_user.user_id, connection_id, "user", uid_str);
                        result = encoded_result(protocol_encode_register_response(
                            &request, new_user.user_id, new_user.username, output), false);
                    } else if (auth_res == AUTH_SERVICE_USERNAME_TAKEN) {
                        log_warn("auth.register", "FAILURE", NULL, connection_id, "user", "none", "USERNAME_TAKEN");
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_USERNAME_TAKEN, output), false);
                    } else if (auth_res == AUTH_SERVICE_VALIDATION_ERROR) {
                        log_warn("auth.register", "FAILURE", NULL, connection_id, "user", "none", "VALIDATION_ERROR");
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_VALIDATION, output), false);
                    } else if (auth_res == AUTH_SERVICE_STORAGE_ERROR) {
                        ProtocolErrorCode scode = storage_error_code(db, &is_retryable_error);
                        log_error("auth.register", "FAILURE", NULL, connection_id, "database", "users", "STORAGE_ERROR");
                        result = encoded_result(protocol_encode_error_response(
                            &request, scode, output), false);
                    } else {
                        log_error("auth.register", "FAILURE", NULL, connection_id, "user", "none", "INTERNAL_ERROR");
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_INTERNAL, output), false);
                    }
                }
            }
        }
    } else if (strcmp(request.type, "auth.login") == 0) {
        /* Không lưu thông tin đăng nhập chứa mật khẩu trong replay cache (W02, W03) */
        should_cache = false;
        if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else if (session_mgr == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_INTERNAL, output), false);
        } else {
            cJSON *username_item = cJSON_GetObjectItemCaseSensitive(request.data, "username");
            cJSON *password_item = cJSON_GetObjectItemCaseSensitive(request.data, "password");
            if (!cJSON_IsString(username_item) || username_item->valuestring == NULL ||
                !cJSON_IsString(password_item) || password_item->valuestring == NULL ||
                cJSON_GetArraySize(request.data) != 2) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                int64_t retry_after_ms = 0;
                bool close_conn = false;
                if (g_rate_limiter != NULL &&
                    !rate_limiter_allow_auth(g_rate_limiter, connection_id, connection_generation,
                                             peer_ip, 0, &retry_after_ms, &close_conn)) {
                    is_retryable_error = true;
                    log_warn("auth.login", "FAILURE", NULL, connection_id, "rate_limit", "auth", "RATE_LIMITED");
                    result = encoded_result(protocol_encode_rate_limited_response(
                        &request, retry_after_ms, output), close_conn);
                } else {
                    struct timespec now;
                    int64_t now_ms = 0;
                    if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                        now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
                    }
                    UserRecord logged_in_user = {0};
                    size_t pw_len = strlen(password_item->valuestring);
                    AuthServiceResult auth_res = auth_service_login(
                        db,
                        session_mgr,
                        username_item->valuestring,
                        password_item->valuestring,
                        pw_len,
                        connection_id,
                        connection_generation,
                        now_ms,
                        &logged_in_user);

                    /* Xóa an toàn mật khẩu plaintext trong valuestring */
                    password_wipe(password_item->valuestring, pw_len);
                    password_wipe(logged_in_user.password_hash, sizeof(logged_in_user.password_hash));

                    if (auth_res == AUTH_SERVICE_OK) {
                        char uid_str[32];
                        snprintf(uid_str, sizeof(uid_str), "%lld", (long long)logged_in_user.user_id);
                        log_info("auth.login", "SUCCESS", &logged_in_user.user_id, connection_id, "user", uid_str);
                        result = encoded_result(protocol_encode_login_response(
                            &request, logged_in_user.user_id, logged_in_user.username,
                            CHAT_HEARTBEAT_IDLE_TIMEOUT_MS, CHAT_HEARTBEAT_PONG_TIMEOUT_MS,
                            output), false);
                        router_broadcast_presence(db, session_mgr, logged_in_user.user_id, true, "login", now_ms);
                    } else if (auth_res == AUTH_SERVICE_AUTH_FAILED) {
                        log_warn("auth.login", "FAILURE", NULL, connection_id, "user", "none", "AUTH_FAILED");
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_AUTH_FAILED, output), false);
                    } else if (auth_res == AUTH_SERVICE_ALREADY_ONLINE) {
                        log_warn("auth.login", "FAILURE", NULL, connection_id, "session", "none", "ALREADY_ONLINE");
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_ALREADY_ONLINE, output), false);
                    } else if (auth_res == AUTH_SERVICE_ALREADY_AUTHENTICATED) {
                        log_warn("auth.login", "FAILURE", NULL, connection_id, "session", "none", "ALREADY_AUTHENTICATED");
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_ALREADY_AUTHENTICATED, output), false);
                    } else if (auth_res == AUTH_SERVICE_VALIDATION_ERROR) {
                        log_warn("auth.login", "FAILURE", NULL, connection_id, "user", "none", "VALIDATION_ERROR");
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_VALIDATION, output), false);
                    } else if (auth_res == AUTH_SERVICE_STORAGE_ERROR) {
                        ProtocolErrorCode scode = storage_error_code(db, &is_retryable_error);
                        log_error("auth.login", "FAILURE", NULL, connection_id, "database", "users", "STORAGE_ERROR");
                        result = encoded_result(protocol_encode_error_response(
                            &request, scode, output), false);
                    } else {
                        log_error("auth.login", "FAILURE", NULL, connection_id, "user", "none", "INTERNAL_ERROR");
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_INTERNAL, output), false);
                    }
                }
            }
        }
    } else if (strcmp(request.type, "auth.logout") == 0) {
        /* Không lưu logout trong replay cache vì socket đóng ngay sau đó */
        should_cache = false;
        if (request.data->child != NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (session_mgr == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_INTERNAL, output), false);
        } else {
            struct timespec now;
            int64_t now_ms = 0;
            if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            }
            int64_t logged_out_uid = 0;
            AuthServiceResult auth_res = auth_service_logout(
                db, session_mgr, connection_id, connection_generation, now_ms, &logged_out_uid);

            if (auth_res == AUTH_SERVICE_OK) {
                char uid_str[32];
                snprintf(uid_str, sizeof(uid_str), "%lld", (long long)logged_out_uid);
                log_info("auth.logout", "SUCCESS", &logged_out_uid, connection_id, "session", uid_str);
                result = encoded_result(protocol_encode_logout_response(&request, output), true);
                if (logged_out_uid > 0) {
                    router_broadcast_presence(db, session_mgr, logged_out_uid, false, "logout", now_ms);
                }
            } else if (auth_res == AUTH_SERVICE_AUTH_FAILED) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_AUTH_REQUIRED, output), false);
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_INTERNAL, output), false);
            }
        }
    } else if (strcmp(request.type, "friend.request.send") == 0) {
        cJSON *username_item = cJSON_GetObjectItemCaseSensitive(request.data, "username");
        if (!cJSON_IsObject(request.data) || username_item == NULL ||
            !cJSON_IsString(username_item) || username_item->valuestring == NULL ||
            cJSON_GetArraySize(request.data) != 1) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            UserRecord actor_user = {0};
            UserRepoResult find_actor = user_repo_find_by_id(db, authenticated_user_id, &actor_user);
            password_wipe(actor_user.password_hash, sizeof(actor_user.password_hash));
            if (find_actor != USER_REPO_OK) {
                ProtocolErrorCode ecode = (find_actor == USER_REPO_DB_ERROR) ?
                                          storage_error_code(db, &is_retryable_error) :
                                          PROTOCOL_ERROR_INTERNAL;
                result = encoded_result(protocol_encode_error_response(
                    &request, ecode, output), false);
            } else {
                struct timespec now;
                int64_t now_ms = 0;
                if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                    now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
                }
                FriendRequestRecord created_req = {0};
                UserRecord recipient_user = {0};
                FriendServiceResult fres = friend_service_send_request(
                    db,
                    authenticated_user_id,
                    actor_user.username,
                    username_item->valuestring,
                    connection_id,
                    now_ms,
                    &created_req,
                    &recipient_user);
                password_wipe(recipient_user.password_hash, sizeof(recipient_user.password_hash));

                if (fres == FRIEND_SERVICE_OK) {
                    char req_id_str[32];
                    snprintf(req_id_str, sizeof(req_id_str), "%lld", (long long)created_req.friend_request_id);
                    log_info("friend.request.send", "SUCCESS", &authenticated_user_id, connection_id, "friend_request", req_id_str);
                    const char *status_str = friend_request_status_to_string(created_req.status);
                    result = encoded_result(
                        protocol_encode_friend_request_send_response(
                            &request,
                            created_req.friend_request_id,
                            created_req.sender_id,
                            actor_user.username,
                            created_req.recipient_id,
                            recipient_user.username,
                            status_str,
                            created_req.created_at,
                            output),
                        false);

                    /* Đẩy event friend.request.received cho người nhận nếu người nhận đang online */
                    if (g_notification_dispatcher != NULL) {
                        ByteBuffer event_buf = {0};
                        if (buffer_init(&event_buf, 512) == BUFFER_OK) {
                            if (protocol_encode_friend_request_received_event(
                                    created_req.friend_request_id,
                                    created_req.sender_id,
                                    actor_user.username,
                                    created_req.recipient_id,
                                    recipient_user.username,
                                    status_str,
                                    created_req.created_at,
                                    &event_buf) == PROTOCOL_OK) {
                                g_notification_dispatcher(g_notification_user_data,
                                                          recipient_user.user_id,
                                                          &event_buf);
                            }
                            buffer_destroy(&event_buf);
                        }
                    }
                } else if (fres == FRIEND_SERVICE_VALIDATION_ERROR ||
                           fres == FRIEND_SERVICE_SELF_RELATION) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_VALIDATION, output), false);
                } else if (fres == FRIEND_SERVICE_NOT_FOUND) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_NOT_FOUND, output), false);
                } else if (fres == FRIEND_SERVICE_ALREADY_FRIENDS ||
                           fres == FRIEND_SERVICE_PENDING_EXISTS) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_CONFLICT, output), false);
                } else if (fres == FRIEND_SERVICE_STORAGE_ERROR) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, storage_error_code(db, &is_retryable_error), output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_INTERNAL, output), false);
                }
            }
        }
    } else if (strcmp(request.type, "friend.request.list") == 0) {
        if (!cJSON_IsObject(request.data)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            cJSON *dir_item = cJSON_GetObjectItemCaseSensitive(request.data, "direction");
            cJSON *limit_item = cJSON_GetObjectItemCaseSensitive(request.data, "limit");
            cJSON *after_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "after_id");

            int expected_keys = 1 + (limit_item != NULL ? 1 : 0) + (after_id_item != NULL ? 1 : 0);
            if (cJSON_GetArraySize(request.data) != expected_keys ||
                dir_item == NULL || !cJSON_IsString(dir_item) || dir_item->valuestring == NULL) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                const char *dir_str = dir_item->valuestring;
                FriendRequestDirection dir = FRIEND_REQUEST_DIR_INCOMING;
                bool dir_ok = true;
                if (strcmp(dir_str, "incoming") == 0) {
                    dir = FRIEND_REQUEST_DIR_INCOMING;
                } else if (strcmp(dir_str, "outgoing") == 0) {
                    dir = FRIEND_REQUEST_DIR_OUTGOING;
                } else {
                    dir_ok = false;
                }

                int limit = 32;
                int64_t after_id = 0;
                if (!dir_ok ||
                    !parse_json_limit_field(limit_item, &limit, 32) ||
                    !parse_json_after_id_field(after_id_item, &after_id)) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_VALIDATION, output), false);
                } else {
                    FriendRequestRecord records[32];
                    size_t count = 0;
                    bool has_more = false;

                    FriendServiceResult sres = friend_service_list_requests(
                        db, authenticated_user_id, dir, after_id, (size_t)limit, records, &count, &has_more);

                    if (sres == FRIEND_SERVICE_OK) {
                        ProtocolFriendRequest proto_items[32];
                        for (size_t i = 0; i < count; i++) {
                            proto_items[i].friend_request_id = records[i].friend_request_id;
                            proto_items[i].sender_id = records[i].sender_id;
                            proto_items[i].sender_username = records[i].sender_username;
                            proto_items[i].recipient_id = records[i].recipient_id;
                            proto_items[i].recipient_username = records[i].recipient_username;
                            proto_items[i].status = friend_request_status_to_string(records[i].status);
                            proto_items[i].created_at = records[i].created_at;
                        }

                        int64_t next_after_id = 0;
                        if (has_more && count > 0) {
                            next_after_id = records[count - 1].friend_request_id;
                        }

                        result = encoded_result(
                            protocol_encode_friend_request_list_response(
                                &request, proto_items, count, has_more, next_after_id, output),
                            false);
                    } else if (sres == FRIEND_SERVICE_STORAGE_ERROR) {
                        result = encoded_result(protocol_encode_error_response(
                            &request, storage_error_code(db, &is_retryable_error), output), false);
                    } else {
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_INTERNAL, output), false);
                    }
                }
            }
        }
    } else if (strcmp(request.type, "friend.request.accept") == 0) {
        cJSON *req_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "friend_request_id");
        if (!cJSON_IsObject(request.data) || req_id_item == NULL ||
            cJSON_GetArraySize(request.data) != 1) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            int64_t target_request_id = 0;
            if (!parse_json_id_field(req_id_item, &target_request_id)) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                struct timespec now;
                int64_t now_ms = 0;
                if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                    now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
                }

                UserRecord sender_user = {0};
                UserRecord recipient_user = {0};

                FriendServiceResult fres = friend_service_accept_request(
                    db,
                    authenticated_user_id,
                    target_request_id,
                    connection_id,
                    now_ms,
                    &sender_user,
                    &recipient_user);
                password_wipe(sender_user.password_hash, sizeof(sender_user.password_hash));
                password_wipe(recipient_user.password_hash, sizeof(recipient_user.password_hash));

                if (fres == FRIEND_SERVICE_OK) {
                    char req_id_str[32];
                    snprintf(req_id_str, sizeof(req_id_str), "%lld", (long long)target_request_id);
                    log_info("friend.request.accept", "SUCCESS", &authenticated_user_id, connection_id, "friend_request", req_id_str);
                    bool sender_online = (session_mgr != NULL &&
                                          session_manager_is_user_online(session_mgr, sender_user.user_id));
                    bool recipient_online = true;

                    /* Caller (Bob) nhận response chứa thông tin người bạn mới (Alice) */
                    result = encoded_result(
                        protocol_encode_friend_request_accept_response(
                            &request,
                            sender_user.user_id,
                            sender_user.username,
                            sender_online,
                            output),
                        false);

                    /* Phát server push events nếu dispatcher được cấu hình */
                    if (g_notification_dispatcher != NULL) {
                        /* 1. Event friend.request.resolved ("accepted") gửi tới cả hai bên */
                        ByteBuffer res_buf = {0};
                        if (buffer_init(&res_buf, 512) == BUFFER_OK) {
                            if (protocol_encode_friend_request_resolved_event(
                                    target_request_id,
                                    "accepted",
                                    authenticated_user_id,
                                    &res_buf) == PROTOCOL_OK) {
                                g_notification_dispatcher(g_notification_user_data,
                                                          sender_user.user_id,
                                                          &res_buf);
                                g_notification_dispatcher(g_notification_user_data,
                                                          recipient_user.user_id,
                                                          &res_buf);
                            }
                            buffer_destroy(&res_buf);
                        }

                        /* 2. Event friend.changed ("added") gửi tới sender (thông tin recipient) */
                        ByteBuffer chg_sender_buf = {0};
                        if (buffer_init(&chg_sender_buf, 512) == BUFFER_OK) {
                            if (protocol_encode_friend_changed_event(
                                    "added",
                                    recipient_user.user_id,
                                    recipient_user.username,
                                    recipient_online,
                                    &chg_sender_buf) == PROTOCOL_OK) {
                                g_notification_dispatcher(g_notification_user_data,
                                                          sender_user.user_id,
                                                          &chg_sender_buf);
                            }
                            buffer_destroy(&chg_sender_buf);
                        }

                        /* 3. Event friend.changed ("added") gửi tới recipient (thông tin sender) */
                        ByteBuffer chg_recip_buf = {0};
                        if (buffer_init(&chg_recip_buf, 512) == BUFFER_OK) {
                            if (protocol_encode_friend_changed_event(
                                    "added",
                                    sender_user.user_id,
                                    sender_user.username,
                                    sender_online,
                                    &chg_recip_buf) == PROTOCOL_OK) {
                                g_notification_dispatcher(g_notification_user_data,
                                                          recipient_user.user_id,
                                                          &chg_recip_buf);
                            }
                            buffer_destroy(&chg_recip_buf);
                        }
                    }
                } else if (fres == FRIEND_SERVICE_NOT_FOUND) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_NOT_FOUND, output), false);
                } else if (fres == FRIEND_SERVICE_FORBIDDEN) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_FORBIDDEN, output), false);
                } else if (fres == FRIEND_SERVICE_CONFLICT) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_CONFLICT, output), false);
                } else if (fres == FRIEND_SERVICE_STORAGE_ERROR) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, storage_error_code(db, &is_retryable_error), output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_INTERNAL, output), false);
                }
            }
        }
    } else if (strcmp(request.type, "friend.request.reject") == 0) {
        cJSON *req_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "friend_request_id");
        if (!cJSON_IsObject(request.data) || req_id_item == NULL ||
            cJSON_GetArraySize(request.data) != 1) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            int64_t target_request_id = 0;
            if (!parse_json_id_field(req_id_item, &target_request_id)) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                struct timespec now;
                int64_t now_ms = 0;
                if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                    now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
                }

                int64_t sender_user_id = 0;
                FriendServiceResult fres = friend_service_reject_request(
                    db,
                    authenticated_user_id,
                    target_request_id,
                    connection_id,
                    now_ms,
                    &sender_user_id);

                if (fres == FRIEND_SERVICE_OK) {
                    char req_id_str[32];
                    snprintf(req_id_str, sizeof(req_id_str), "%lld", (long long)target_request_id);
                    log_info("friend.request.reject", "SUCCESS", &authenticated_user_id, connection_id, "friend_request", req_id_str);
                    /* Caller (Bob) nhận response status: "rejected" */
                    result = encoded_result(
                        protocol_encode_friend_request_reject_response(
                            &request,
                            target_request_id,
                            output),
                        false);

                    /* Phát server push event friend.request.resolved ("rejected") tới hai bên online */
                    if (g_notification_dispatcher != NULL) {
                        ByteBuffer res_buf = {0};
                        if (buffer_init(&res_buf, 512) == BUFFER_OK) {
                            if (protocol_encode_friend_request_resolved_event(
                                    target_request_id,
                                    "rejected",
                                    authenticated_user_id,
                                    &res_buf) == PROTOCOL_OK) {
                                g_notification_dispatcher(g_notification_user_data,
                                                          sender_user_id,
                                                          &res_buf);
                                g_notification_dispatcher(g_notification_user_data,
                                                          authenticated_user_id,
                                                          &res_buf);
                            }
                            buffer_destroy(&res_buf);
                        }
                    }
                } else if (fres == FRIEND_SERVICE_NOT_FOUND) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_NOT_FOUND, output), false);
                } else if (fres == FRIEND_SERVICE_FORBIDDEN) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_FORBIDDEN, output), false);
                } else if (fres == FRIEND_SERVICE_CONFLICT) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_CONFLICT, output), false);
                } else if (fres == FRIEND_SERVICE_STORAGE_ERROR) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, storage_error_code(db, &is_retryable_error), output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_INTERNAL, output), false);
                }
            }
        }
    } else if (strcmp(request.type, "friend.remove") == 0) {
        cJSON *friend_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "friend_user_id");
        if (!cJSON_IsObject(request.data) || friend_id_item == NULL ||
            cJSON_GetArraySize(request.data) != 1) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            int64_t target_friend_id = 0;
            if (!parse_json_id_field(friend_id_item, &target_friend_id) ||
                target_friend_id == authenticated_user_id) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                struct timespec now;
                int64_t now_ms = 0;
                if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                    now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
                }

                UserRecord actor_user = {0};
                UserRecord friend_user = {0};
                FriendServiceResult fres = friend_service_remove_friend(
                    db,
                    authenticated_user_id,
                    target_friend_id,
                    connection_id,
                    now_ms,
                    &actor_user,
                    &friend_user);
                password_wipe(actor_user.password_hash, sizeof(actor_user.password_hash));
                password_wipe(friend_user.password_hash, sizeof(friend_user.password_hash));

                if (fres == FRIEND_SERVICE_OK) {
                    char fid_str[32];
                    snprintf(fid_str, sizeof(fid_str), "%lld", (long long)target_friend_id);
                    log_info("friend.remove", "SUCCESS", &authenticated_user_id, connection_id, "user", fid_str);
                    /* Caller nhận response removed: true */
                    result = encoded_result(
                        protocol_encode_friend_remove_response(
                            &request,
                            target_friend_id,
                            output),
                        false);

                    /* Phát server push event friend.changed (action: "removed") tới 2 bên online */
                    if (g_notification_dispatcher != NULL) {
                        bool actor_online = true;
                        bool friend_online = (session_mgr != NULL &&
                                              session_manager_is_user_online(session_mgr, target_friend_id));

                        /* 1. Event friend.changed gửi tới actor (thông tin friend_user) */
                        ByteBuffer act_buf = {0};
                        if (buffer_init(&act_buf, 512) == BUFFER_OK) {
                            if (protocol_encode_friend_changed_event(
                                    "removed",
                                    friend_user.user_id,
                                    friend_user.username,
                                    friend_online,
                                    &act_buf) == PROTOCOL_OK) {
                                g_notification_dispatcher(g_notification_user_data,
                                                          authenticated_user_id,
                                                          &act_buf);
                            }
                            buffer_destroy(&act_buf);
                        }

                        /* 2. Event friend.changed gửi tới friend (thông tin actor_user) */
                        ByteBuffer fr_buf = {0};
                        if (buffer_init(&fr_buf, 512) == BUFFER_OK) {
                            if (protocol_encode_friend_changed_event(
                                    "removed",
                                    actor_user.user_id,
                                    actor_user.username,
                                    actor_online,
                                    &fr_buf) == PROTOCOL_OK) {
                                g_notification_dispatcher(g_notification_user_data,
                                                          target_friend_id,
                                                          &fr_buf);
                            }
                            buffer_destroy(&fr_buf);
                        }
                    }
                } else if (fres == FRIEND_SERVICE_NOT_FOUND) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_NOT_FOUND, output), false);
                } else if (fres == FRIEND_SERVICE_SELF_RELATION ||
                           fres == FRIEND_SERVICE_VALIDATION_ERROR) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_VALIDATION, output), false);
                } else if (fres == FRIEND_SERVICE_STORAGE_ERROR) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, storage_error_code(db, &is_retryable_error), output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_INTERNAL, output), false);
                }
            }
        }
    } else if (strcmp(request.type, "friend.list") == 0) {
        if (!cJSON_IsObject(request.data)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            cJSON *limit_item = cJSON_GetObjectItemCaseSensitive(request.data, "limit");
            cJSON *after_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "after_id");

            int expected_keys = (limit_item != NULL ? 1 : 0) + (after_id_item != NULL ? 1 : 0);
            int limit = 32;
            int64_t after_id = 0;
            if (cJSON_GetArraySize(request.data) != expected_keys ||
                !parse_json_limit_field(limit_item, &limit, 32) ||
                !parse_json_after_id_field(after_id_item, &after_id)) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                FriendItem friend_items[32];
                size_t count = 0;
                bool has_more = false;

                FriendServiceResult sres = friend_service_list_friends(
                    db, session_mgr, authenticated_user_id, after_id, (size_t)limit,
                    friend_items, &count, &has_more);

                if (sres == FRIEND_SERVICE_OK) {
                    ProtocolFriend proto_items[32];
                    for (size_t i = 0; i < count; i++) {
                        proto_items[i].user_id = friend_items[i].user_id;
                        proto_items[i].username = friend_items[i].username;
                        proto_items[i].online = friend_items[i].online;
                    }

                    int64_t next_after_id = 0;
                    if (has_more && count > 0) {
                        next_after_id = friend_items[count - 1].user_id;
                    }

                    result = encoded_result(
                        protocol_encode_friend_list_response(
                            &request, proto_items, count, has_more, next_after_id, output),
                        false);
                } else if (sres == FRIEND_SERVICE_STORAGE_ERROR) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, storage_error_code(db, &is_retryable_error), output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_INTERNAL, output), false);
                }
            }
        }
    } else if (strcmp(request.type, "direct.send") == 0) {
        cJSON *recip_item = cJSON_GetObjectItemCaseSensitive(request.data, "recipient_user_id");
        cJSON *cid_item = cJSON_GetObjectItemCaseSensitive(request.data, "client_msg_id");
        cJSON *text_item = cJSON_GetObjectItemCaseSensitive(request.data, "text");

        if (!cJSON_IsObject(request.data) || cJSON_GetArraySize(request.data) != 3 ||
            recip_item == NULL || cid_item == NULL || text_item == NULL ||
            !cJSON_IsString(cid_item) || !cJSON_IsString(text_item)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            int64_t recipient_id = 0;
            bool id_ok = parse_json_id_field(recip_item, &recipient_id);
            const char *client_msg_id = cid_item->valuestring;
            const char *text = text_item->valuestring;

            if (!id_ok || recipient_id == authenticated_user_id ||
                !message_repo_validate_client_msg_id(client_msg_id) ||
                !message_repo_validate_body(text, NULL)) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                /* Lấy username của authenticated_user_id */
                UserRecord sender_user = {0};
                UserRepoResult ures = user_repo_find_by_id(db, authenticated_user_id, &sender_user);
                password_wipe(sender_user.password_hash, sizeof(sender_user.password_hash));
                const char *sender_name = (ures == USER_REPO_OK) ? sender_user.username : "";

                DirectMessageRecord msg = {0};
                MessageServiceResult mres = message_service_send_direct(
                    db, authenticated_user_id, sender_name, recipient_id,
                    client_msg_id, text, connection_id, 0, &msg);

                if (mres == MESSAGE_SERVICE_OK || mres == MESSAGE_SERVICE_IDEMPOTENT_HIT) {
                    char mid_str[32];
                    snprintf(mid_str, sizeof(mid_str), "%lld", (long long)msg.message_id);
                    log_info("direct.send", "SUCCESS", &authenticated_user_id, connection_id, "message", mid_str);
                    result = encoded_result(
                        protocol_encode_direct_send_response(
                            &request, "direct", msg.message_id, msg.client_msg_id,
                            msg.created_at, "stored", output),
                        false);

                    /* Chỉ push event direct.message khi là tin nhắn mới (MESSAGE_SERVICE_OK),
                     * không push lại khi idempotent hit (đã push lần đầu rồi) */
                    if (mres == MESSAGE_SERVICE_OK &&
                        (g_message_delivery_dispatcher != NULL || g_notification_dispatcher != NULL)) {
                        ByteBuffer event_buf = {0};
                        if (buffer_init(&event_buf, CHAT_FRAME_HEADER_BYTES + CHAT_MAX_FRAME_BODY_BYTES) == BUFFER_OK) {
                            if (protocol_encode_direct_message_event(
                                    msg.message_id, msg.client_msg_id,
                                    authenticated_user_id, sender_name,
                                    recipient_id, text, msg.created_at,
                                    &event_buf) == PROTOCOL_OK) {
                                if (session_mgr == NULL ||
                                    session_manager_is_user_online(session_mgr, recipient_id)) {
                                    dispatch_live_message_event(recipient_id, msg.message_id, "direct", &event_buf);
                                }
                            }
                            buffer_destroy(&event_buf);
                        }
                    }
                } else if (mres == MESSAGE_SERVICE_IDEMPOTENCY_CONFLICT) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_IDEMPOTENCY_CONFLICT, output), false);
                } else if (mres == MESSAGE_SERVICE_FORBIDDEN) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_FORBIDDEN, output), false);
                } else if (mres == MESSAGE_SERVICE_NOT_FOUND) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_NOT_FOUND, output), false);
                } else if (mres == MESSAGE_SERVICE_VALIDATION_ERROR ||
                           mres == MESSAGE_SERVICE_SELF_SEND ||
                           mres == MESSAGE_SERVICE_INVALID_ARGUMENT) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_VALIDATION, output), false);
                } else if (mres == MESSAGE_SERVICE_STORAGE_ERROR) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, storage_error_code(db, &is_retryable_error), output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_INTERNAL, output), false);
                }
            }
        }
    } else if (strcmp(request.type, "delivery.ack") == 0) {
        cJSON *msgs_item = cJSON_GetObjectItemCaseSensitive(request.data, "messages");

        if (!cJSON_IsObject(request.data) || cJSON_GetArraySize(request.data) != 1 ||
            msgs_item == NULL || !cJSON_IsArray(msgs_item)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            int count = cJSON_GetArraySize(msgs_item);
            if (count <= 0 || count > (int)CHAT_DELIVERY_ACK_MAX_ITEMS) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                MessageAckItem items[CHAT_DELIVERY_ACK_MAX_ITEMS];
                bool parse_ok = true;

                for (int i = 0; i < count; ++i) {
                    cJSON *elem = cJSON_GetArrayItem(msgs_item, i);
                    if (!cJSON_IsObject(elem) || cJSON_GetArraySize(elem) != 2) {
                        parse_ok = false;
                        break;
                    }
                    cJSON *scope_item = cJSON_GetObjectItemCaseSensitive(elem, "scope");
                    cJSON *mid_item = cJSON_GetObjectItemCaseSensitive(elem, "message_id");

                    int64_t mid_val = 0;
                    if (scope_item == NULL || !cJSON_IsString(scope_item) || scope_item->valuestring == NULL ||
                        !parse_json_id_field(mid_item, &mid_val)) {
                        parse_ok = false;
                        break;
                    }

                    snprintf(items[i].scope, sizeof(items[i].scope), "%s", scope_item->valuestring);
                    items[i].message_id = mid_val;
                }

                if (!parse_ok) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_VALIDATION, output), false);
                } else {
                    MessageAckItem out_acked[CHAT_DELIVERY_ACK_MAX_ITEMS];
                    size_t out_count = 0;

                    MessageServiceResult mres = message_service_ack_delivery(
                        db, authenticated_user_id, items, (size_t)count,
                        connection_id, 0, out_acked, &out_count);

                    if (mres == MESSAGE_SERVICE_OK) {
                        if (delivery_tracker != NULL) {
                            for (size_t i = 0; i < out_count; ++i) {
                                delivery_tracker_on_ack(delivery_tracker,
                                                        out_acked[i].message_id,
                                                        out_acked[i].scope);
                            }
                        }
                        result = encoded_result(
                            protocol_encode_delivery_ack_response(
                                &request, out_acked, out_count, output),
                            false);

                        /* Thông báo realtime delivery.receipt về người gửi nếu đang online */
                        if (g_notification_dispatcher != NULL) {
                            struct timespec rcpt_ts;
                            int64_t rcpt_now_ms = 0;
                            if (clock_gettime(CLOCK_REALTIME, &rcpt_ts) == 0) {
                                rcpt_now_ms = (int64_t)rcpt_ts.tv_sec * 1000 + rcpt_ts.tv_nsec / 1000000;
                            }
                            for (size_t i = 0; i < out_count; ++i) {
                                int64_t sender_id = 0;
                                int64_t delivered_at = rcpt_now_ms;
                                if (strcmp(out_acked[i].scope, "direct") == 0) {
                                    DirectMessageRecord rec = {0};
                                    if (message_repo_find_by_id(db, out_acked[i].message_id, &rec) == MESSAGE_REPO_OK) {
                                        sender_id = rec.sender_id;
                                        if (rec.delivered_at > 0) {
                                            delivered_at = rec.delivered_at;
                                        }
                                    }
                                } else if (strcmp(out_acked[i].scope, "group") == 0) {
                                    GroupMessageRecord grec = {0};
                                    if (message_repo_find_group_by_id(db, out_acked[i].message_id, &grec) == MESSAGE_REPO_OK) {
                                        sender_id = grec.sender_id;
                                    }
                                }
                                if (sender_id > 0 && sender_id != authenticated_user_id &&
                                    (session_mgr == NULL || session_manager_is_user_online(session_mgr, sender_id))) {
                                    ByteBuffer rcpt_buf = {0};
                                    if (buffer_init(&rcpt_buf, 256) == BUFFER_OK) {
                                        if (protocol_encode_delivery_receipt_event(
                                                out_acked[i].scope,
                                                out_acked[i].message_id,
                                                authenticated_user_id,
                                                delivered_at,
                                                &rcpt_buf) == PROTOCOL_OK) {
                                            g_notification_dispatcher(g_notification_user_data, sender_id, &rcpt_buf);
                                        }
                                        buffer_destroy(&rcpt_buf);
                                    }
                                }
                            }
                        }
                    } else if (mres == MESSAGE_SERVICE_NOT_FOUND) {
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_NOT_FOUND, output), false);
                    } else if (mres == MESSAGE_SERVICE_FORBIDDEN) {
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_FORBIDDEN, output), false);
                    } else if (mres == MESSAGE_SERVICE_VALIDATION_ERROR ||
                               mres == MESSAGE_SERVICE_INVALID_ARGUMENT) {
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_VALIDATION, output), false);
                    } else if (mres == MESSAGE_SERVICE_STORAGE_ERROR) {
                        result = encoded_result(protocol_encode_error_response(
                            &request, storage_error_code(db, &is_retryable_error), output), false);
                    } else {
                        result = encoded_result(protocol_encode_error_response(
                            &request, PROTOCOL_ERROR_INTERNAL, output), false);
                    }
                }
            }
        }
    } else if (strcmp(request.type, "direct.history") == 0) {
        cJSON *peer_item = cJSON_GetObjectItemCaseSensitive(request.data, "peer_user_id");
        cJSON *after_item = cJSON_GetObjectItemCaseSensitive(request.data, "after_id");
        cJSON *limit_item = cJSON_GetObjectItemCaseSensitive(request.data, "limit");

        int num_keys = cJSON_GetArraySize(request.data);
        int expected_keys = (peer_item != NULL ? 1 : 0) +
                            (after_item != NULL ? 1 : 0) +
                            (limit_item != NULL ? 1 : 0);

        if (!cJSON_IsObject(request.data) || num_keys != expected_keys || peer_item == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            int64_t peer_user_id = 0;
            int64_t after_id = 0;
            int limit = 32;
            bool valid_peer = parse_json_id_field(peer_item, &peer_user_id);
            bool valid_after = parse_json_after_id_field(after_item, &after_id);
            bool valid_limit = parse_json_limit_field(limit_item, &limit, 32);

            if (!valid_peer || !valid_after || !valid_limit || peer_user_id == authenticated_user_id) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                DirectMessageRecord records[32];
                size_t out_count = 0;
                bool has_more = false;

                MessageServiceResult mres = message_service_list_history(
                    db, authenticated_user_id, peer_user_id, after_id, (size_t)limit,
                    records, &out_count, &has_more);

                if (mres == MESSAGE_SERVICE_OK) {
                    ProtocolDirectMessageItem proto_items[32];
                    int64_t next_after_id = 0;
                    for (size_t i = 0; i < out_count; ++i) {
                        proto_items[i].message_id = records[i].message_id;
                        proto_items[i].sender_id = records[i].sender_id;
                        snprintf(proto_items[i].sender_username, sizeof(proto_items[i].sender_username),
                                 "%s", records[i].sender_username);
                        proto_items[i].recipient_id = records[i].recipient_id;
                        snprintf(proto_items[i].recipient_username, sizeof(proto_items[i].recipient_username),
                                 "%s", records[i].recipient_username);
                        snprintf(proto_items[i].client_msg_id, sizeof(proto_items[i].client_msg_id),
                                 "%s", records[i].client_msg_id);
                        snprintf(proto_items[i].text, sizeof(proto_items[i].text),
                                 "%s", records[i].body);
                        proto_items[i].created_at = records[i].created_at;
                        proto_items[i].delivered_at = records[i].delivered_at;
                    }
                    if (out_count > 0) {
                        next_after_id = records[out_count - 1].message_id;
                    }

                    result = encoded_result(protocol_encode_direct_history_response(
                        &request, proto_items, out_count, has_more, next_after_id, output), false);
                } else if (mres == MESSAGE_SERVICE_NOT_FOUND) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_NOT_FOUND, output), false);
                } else if (mres == MESSAGE_SERVICE_FORBIDDEN) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_FORBIDDEN, output), false);
                } else if (mres == MESSAGE_SERVICE_SELF_SEND ||
                           mres == MESSAGE_SERVICE_VALIDATION_ERROR ||
                           mres == MESSAGE_SERVICE_INVALID_ARGUMENT) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_VALIDATION, output), false);
                } else if (mres == MESSAGE_SERVICE_STORAGE_ERROR) {
                    result = encoded_result(protocol_encode_error_response(
                        &request, storage_error_code(db, &is_retryable_error), output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, PROTOCOL_ERROR_INTERNAL, output), false);
                }
            }
        }
    } else if (strcmp(request.type, "group.create") == 0) {
        cJSON *name_item = cJSON_GetObjectItemCaseSensitive(request.data, "name");
        cJSON *vis_item = cJSON_GetObjectItemCaseSensitive(request.data, "visibility");
        if (!cJSON_IsObject(request.data) || name_item == NULL || vis_item == NULL ||
            !cJSON_IsString(name_item) || name_item->valuestring == NULL ||
            !cJSON_IsString(vis_item) || vis_item->valuestring == NULL ||
            cJSON_GetArraySize(request.data) != 2) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            struct timespec now;
            int64_t now_ms = 0;
            if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            }
            ChatGroupRecord created_grp = {0};
            GroupServiceResult gres = group_service_create_group(
                db, authenticated_user_id, name_item->valuestring, vis_item->valuestring,
                connection_id, now_ms, &created_grp);
            if (gres == GROUP_SERVICE_OK) {
                char gid_str[32];
                snprintf(gid_str, sizeof(gid_str), "%lld", (long long)created_grp.group_id);
                log_info("group.create", "SUCCESS", &authenticated_user_id, connection_id, "group", gid_str);
                ProtocolGroup pg = {0};
                pg.group_id = created_grp.group_id;
                snprintf(pg.name, sizeof(pg.name), "%s", created_grp.name);
                snprintf(pg.visibility, sizeof(pg.visibility), "%s", created_grp.visibility);
                pg.owner_user_id = created_grp.owner_id;
                pg.member_count = 1;
                pg.created_at = created_grp.created_at;
                result = encoded_result(
                    protocol_encode_group_response(&request, &pg, output), false);
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
            }
        }
    } else if (strcmp(request.type, "group.list") == 0) {
        if (!cJSON_IsObject(request.data)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            cJSON *limit_item = cJSON_GetObjectItemCaseSensitive(request.data, "limit");
            cJSON *after_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "after_id");
            int expected_keys = (limit_item != NULL ? 1 : 0) + (after_id_item != NULL ? 1 : 0);
            int limit = 32;
            int64_t after_id = 0;
            if (cJSON_GetArraySize(request.data) != expected_keys ||
                !parse_json_limit_field(limit_item, &limit, 32) ||
                !parse_json_after_id_field(after_id_item, &after_id)) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                ChatGroupRecord grps[32];
                size_t out_count = 0;
                bool has_more = false;
                GroupServiceResult gres = group_service_list_groups(
                    db, authenticated_user_id, after_id, (size_t)limit, grps, &out_count, &has_more);
                if (gres == GROUP_SERVICE_OK) {
                    ProtocolGroup proto_grps[32];
                    for (size_t i = 0; i < out_count; i++) {
                        proto_grps[i].group_id = grps[i].group_id;
                        snprintf(proto_grps[i].name, sizeof(proto_grps[i].name), "%s", grps[i].name);
                        snprintf(proto_grps[i].visibility, sizeof(proto_grps[i].visibility), "%s", grps[i].visibility);
                        proto_grps[i].owner_user_id = grps[i].owner_id;
                        proto_grps[i].member_count = (int32_t)grps[i].member_count;
                        proto_grps[i].created_at = grps[i].created_at;
                    }
                    int64_t next_after_id = (out_count > 0) ? grps[out_count - 1].group_id : 0;
                    result = encoded_result(
                        protocol_encode_group_list_response(&request, proto_grps, out_count, has_more, next_after_id, output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
                }
            }
        }
    } else if (strcmp(request.type, "group.closed.list") == 0) {
        if (!cJSON_IsObject(request.data)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            cJSON *limit_item = cJSON_GetObjectItemCaseSensitive(request.data, "limit");
            cJSON *after_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "after_id");
            int expected_keys = (limit_item != NULL ? 1 : 0) + (after_id_item != NULL ? 1 : 0);
            int limit = 32;
            int64_t after_id = 0;
            if (cJSON_GetArraySize(request.data) != expected_keys ||
                !parse_json_limit_field(limit_item, &limit, 32) ||
                !parse_json_after_id_field(after_id_item, &after_id)) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                ChatGroupRecord grps[32];
                size_t out_count = 0;
                bool has_more = false;
                GroupServiceResult gres = group_service_list_closed_groups(
                    db, authenticated_user_id, after_id, (size_t)limit, grps, &out_count, &has_more);
                if (gres == GROUP_SERVICE_OK) {
                    ProtocolClosedGroup proto_closed[32];
                    for (size_t i = 0; i < out_count; i++) {
                        proto_closed[i].group_id = grps[i].group_id;
                        snprintf(proto_closed[i].group_name, sizeof(proto_closed[i].group_name), "%s", grps[i].name);
                        proto_closed[i].by_user_id = grps[i].owner_id;
                        proto_closed[i].closed_at = grps[i].closed_at;
                        snprintf(proto_closed[i].reason, sizeof(proto_closed[i].reason), "owner_left");
                    }
                    int64_t next_after_id = (out_count > 0) ? grps[out_count - 1].group_id : 0;
                    result = encoded_result(
                        protocol_encode_group_closed_list_response(&request, proto_closed, out_count, has_more, next_after_id, output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
                }
            }
        }
    } else if (strcmp(request.type, "group.members") == 0) {
        cJSON *gid_item = cJSON_GetObjectItemCaseSensitive(request.data, "group_id");
        cJSON *limit_item = cJSON_GetObjectItemCaseSensitive(request.data, "limit");
        cJSON *after_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "after_id");
        int expected_keys = 1 + (limit_item != NULL ? 1 : 0) + (after_id_item != NULL ? 1 : 0);
        int64_t target_gid = 0;
        int limit = 32;
        int64_t after_id = 0;
        if (!cJSON_IsObject(request.data) || gid_item == NULL ||
            cJSON_GetArraySize(request.data) != expected_keys ||
            !parse_json_id_field(gid_item, &target_gid) ||
            !parse_json_limit_field(limit_item, &limit, 32) ||
            !parse_json_after_id_field(after_id_item, &after_id)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            GroupMemberRecord members[32];
            size_t out_count = 0;
            bool has_more = false;
            GroupServiceResult gres = group_service_list_members(
                db, authenticated_user_id, target_gid, after_id, (size_t)limit, members, &out_count, &has_more);
            if (gres == GROUP_SERVICE_OK) {
                ProtocolGroupMember proto_mems[32];
                for (size_t i = 0; i < out_count; i++) {
                    proto_mems[i].user_id = members[i].user_id;
                    snprintf(proto_mems[i].username, sizeof(proto_mems[i].username), "%s", members[i].username);
                    snprintf(proto_mems[i].role, sizeof(proto_mems[i].role), "%s", members[i].is_owner ? "owner" : "member");
                    proto_mems[i].joined_at = members[i].joined_at;
                }
                int64_t next_after_id = (out_count > 0) ? members[out_count - 1].user_id : 0;
                result = encoded_result(
                    protocol_encode_group_members_response(&request, proto_mems, out_count, has_more, next_after_id, output), false);
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
            }
        }
    } else if (strcmp(request.type, "group.invite.send") == 0) {
        cJSON *gid_item = cJSON_GetObjectItemCaseSensitive(request.data, "group_id");
        cJSON *username_item = cJSON_GetObjectItemCaseSensitive(request.data, "username");
        int64_t target_gid = 0;
        if (!cJSON_IsObject(request.data) || gid_item == NULL || username_item == NULL ||
            !cJSON_IsString(username_item) || username_item->valuestring == NULL ||
            cJSON_GetArraySize(request.data) != 2 ||
            !parse_json_id_field(gid_item, &target_gid)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            struct timespec now;
            int64_t now_ms = 0;
            if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            }
            GroupInvitationRecord inv = {0};
            UserRecord rec_user = {0};
            GroupServiceResult gres = group_service_send_invitation(
                db, authenticated_user_id, target_gid, username_item->valuestring,
                connection_id, now_ms, &inv, &rec_user);
            password_wipe(rec_user.password_hash, sizeof(rec_user.password_hash));
            if (gres == GROUP_SERVICE_OK) {
                char inv_str[32];
                snprintf(inv_str, sizeof(inv_str), "%lld", (long long)inv.invitation_id);
                log_info("group.invite.send", "SUCCESS", &authenticated_user_id, connection_id, "group_invitation", inv_str);
                ProtocolGroupInvitation proto_inv = {0};
                proto_inv.invitation_id = inv.invitation_id;
                proto_inv.group_id = inv.group_id;
                snprintf(proto_inv.group_name, sizeof(proto_inv.group_name), "%s", inv.group_name);
                proto_inv.inviter_user_id = inv.inviter_id;
                snprintf(proto_inv.inviter_username, sizeof(proto_inv.inviter_username), "%s", inv.inviter_username);
                proto_inv.invitee_user_id = inv.invitee_id;
                snprintf(proto_inv.invitee_username, sizeof(proto_inv.invitee_username), "%s", inv.invitee_username);
                snprintf(proto_inv.status, sizeof(proto_inv.status), "%s", inv.status);
                proto_inv.created_at = inv.created_at;

                result = encoded_result(
                    protocol_encode_group_invite_send_response(&request, &proto_inv, output), false);

                /* Server push event group.invite.received tới invitee nếu online */
                if (g_notification_dispatcher != NULL) {
                    ByteBuffer ev_buf = {0};
                    if (buffer_init(&ev_buf, 512) == BUFFER_OK) {
                        if (protocol_encode_group_invite_received_event(&proto_inv, &ev_buf) == PROTOCOL_OK) {
                            g_notification_dispatcher(g_notification_user_data, rec_user.user_id, &ev_buf);
                        }
                        buffer_destroy(&ev_buf);
                    }
                }
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
            }
        }
    } else if (strcmp(request.type, "group.invite.list") == 0) {
        if (!cJSON_IsObject(request.data)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            cJSON *limit_item = cJSON_GetObjectItemCaseSensitive(request.data, "limit");
            cJSON *after_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "after_id");
            int expected_keys = (limit_item != NULL ? 1 : 0) + (after_id_item != NULL ? 1 : 0);
            int limit = 32;
            int64_t after_id = 0;
            if (cJSON_GetArraySize(request.data) != expected_keys ||
                !parse_json_limit_field(limit_item, &limit, 32) ||
                !parse_json_after_id_field(after_id_item, &after_id)) {
                result = encoded_result(protocol_encode_error_response(
                    &request, PROTOCOL_ERROR_VALIDATION, output), false);
            } else {
                GroupInvitationRecord invs[32];
                size_t out_count = 0;
                bool has_more = false;
                GroupServiceResult gres = group_service_list_pending_invitations(
                    db, authenticated_user_id, after_id, (size_t)limit, invs, &out_count, &has_more);
                if (gres == GROUP_SERVICE_OK) {
                    ProtocolGroupInvitation proto_invs[32];
                    for (size_t i = 0; i < out_count; i++) {
                        proto_invs[i].invitation_id = invs[i].invitation_id;
                        proto_invs[i].group_id = invs[i].group_id;
                        snprintf(proto_invs[i].group_name, sizeof(proto_invs[i].group_name), "%s", invs[i].group_name);
                        proto_invs[i].inviter_user_id = invs[i].inviter_id;
                        snprintf(proto_invs[i].inviter_username, sizeof(proto_invs[i].inviter_username), "%s", invs[i].inviter_username);
                        proto_invs[i].invitee_user_id = invs[i].invitee_id;
                        snprintf(proto_invs[i].invitee_username, sizeof(proto_invs[i].invitee_username), "%s", invs[i].invitee_username);
                        snprintf(proto_invs[i].status, sizeof(proto_invs[i].status), "%s", invs[i].status);
                        proto_invs[i].created_at = invs[i].created_at;
                    }
                    int64_t next_after_id = (out_count > 0) ? invs[out_count - 1].invitation_id : 0;
                    result = encoded_result(
                        protocol_encode_group_invite_list_response(&request, proto_invs, out_count, has_more, next_after_id, output), false);
                } else {
                    result = encoded_result(protocol_encode_error_response(
                        &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
                }
            }
        }
    } else if (strcmp(request.type, "group.invite.accept") == 0) {
        cJSON *inv_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "invitation_id");
        int64_t target_inv_id = 0;
        if (!cJSON_IsObject(request.data) || inv_id_item == NULL ||
            cJSON_GetArraySize(request.data) != 1 ||
            !parse_json_id_field(inv_id_item, &target_inv_id)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            struct timespec now;
            int64_t now_ms = 0;
            if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            }
            ChatGroupRecord joined_grp = {0};
            GroupInvitationRecord inv_rec = {0};
            size_t member_count = 0;
            GroupServiceResult gres = group_service_accept_invitation(
                db, authenticated_user_id, target_inv_id, connection_id, now_ms,
                &joined_grp, &inv_rec, &member_count);
            if (gres == GROUP_SERVICE_OK) {
                char inv_str[32];
                snprintf(inv_str, sizeof(inv_str), "%lld", (long long)target_inv_id);
                log_info("group.invite.accept", "SUCCESS", &authenticated_user_id, connection_id, "group_invitation", inv_str);
                ProtocolGroup pg = {0};
                pg.group_id = joined_grp.group_id;
                snprintf(pg.name, sizeof(pg.name), "%s", joined_grp.name);
                snprintf(pg.visibility, sizeof(pg.visibility), "%s", joined_grp.visibility);
                pg.owner_user_id = joined_grp.owner_id;
                pg.member_count = (int32_t)member_count;
                pg.created_at = joined_grp.created_at;

                result = encoded_result(
                    protocol_encode_group_response(&request, &pg, output), false);

                if (g_notification_dispatcher != NULL) {
                    /* 1. group.invite.resolved gửi tới inviter và invitee online */
                    ByteBuffer res_buf = {0};
                    if (buffer_init(&res_buf, 512) == BUFFER_OK) {
                        if (protocol_encode_group_invite_resolved_event(
                                target_inv_id, joined_grp.group_id, "accepted",
                                authenticated_user_id, &res_buf) == PROTOCOL_OK) {
                            g_notification_dispatcher(g_notification_user_data, inv_rec.inviter_id, &res_buf);
                            g_notification_dispatcher(g_notification_user_data, inv_rec.invitee_id, &res_buf);
                        }
                        buffer_destroy(&res_buf);
                    }

                    /* 2. group.member.changed ("joined") gửi tới toàn bộ member của nhóm */
                    ByteBuffer mem_buf = {0};
                    if (buffer_init(&mem_buf, 512) == BUFFER_OK) {
                        if (protocol_encode_group_member_changed_event(
                                joined_grp.group_id, authenticated_user_id, inv_rec.invitee_username,
                                "joined", authenticated_user_id, (int32_t)member_count, &mem_buf) == PROTOCOL_OK) {
                            GroupMemberRecord all_mems[CHAT_GROUP_MAX_MEMBERS];
                            size_t all_count = 0;
                            bool dummy_more = false;
                            if (group_repo_list_members(db, joined_grp.group_id, 0, CHAT_GROUP_MAX_MEMBERS,
                                                        all_mems, &all_count, &dummy_more) == GROUP_REPO_OK) {
                                for (size_t mi = 0; mi < all_count; mi++) {
                                    g_notification_dispatcher(g_notification_user_data, all_mems[mi].user_id, &mem_buf);
                                }
                            }
                        }
                        buffer_destroy(&mem_buf);
                    }
                }
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
            }
        }
    } else if (strcmp(request.type, "group.invite.reject") == 0) {
        cJSON *inv_id_item = cJSON_GetObjectItemCaseSensitive(request.data, "invitation_id");
        int64_t target_inv_id = 0;
        if (!cJSON_IsObject(request.data) || inv_id_item == NULL ||
            cJSON_GetArraySize(request.data) != 1 ||
            !parse_json_id_field(inv_id_item, &target_inv_id)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            struct timespec now;
            int64_t now_ms = 0;
            if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            }
            GroupInvitationRecord inv_rec = {0};
            GroupServiceResult gres = group_service_reject_invitation(
                db, authenticated_user_id, target_inv_id, connection_id, now_ms, &inv_rec);
            if (gres == GROUP_SERVICE_OK) {
                char inv_str[32];
                snprintf(inv_str, sizeof(inv_str), "%lld", (long long)target_inv_id);
                log_info("group.invite.reject", "SUCCESS", &authenticated_user_id, connection_id, "group_invitation", inv_str);
                result = encoded_result(
                    protocol_encode_group_invite_reject_response(&request, target_inv_id, output), false);

                if (g_notification_dispatcher != NULL) {
                    ByteBuffer res_buf = {0};
                    if (buffer_init(&res_buf, 512) == BUFFER_OK) {
                        if (protocol_encode_group_invite_resolved_event(
                                target_inv_id, inv_rec.group_id, "rejected",
                                authenticated_user_id, &res_buf) == PROTOCOL_OK) {
                            g_notification_dispatcher(g_notification_user_data, inv_rec.inviter_id, &res_buf);
                            g_notification_dispatcher(g_notification_user_data, inv_rec.invitee_id, &res_buf);
                        }
                        buffer_destroy(&res_buf);
                    }
                }
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
            }
        }
    } else if (strcmp(request.type, "group.member.remove") == 0) {
        cJSON *gid_item = cJSON_GetObjectItemCaseSensitive(request.data, "group_id");
        cJSON *uid_item = cJSON_GetObjectItemCaseSensitive(request.data, "member_user_id");
        int64_t target_gid = 0;
        int64_t target_uid = 0;
        if (!cJSON_IsObject(request.data) || gid_item == NULL || uid_item == NULL ||
            cJSON_GetArraySize(request.data) != 2 ||
            !parse_json_id_field(gid_item, &target_gid) ||
            !parse_json_id_field(uid_item, &target_uid)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            struct timespec now;
            int64_t now_ms = 0;
            if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            }
            UserRecord removed_user = {0};
            size_t new_member_count = 0;
            GroupServiceResult gres = group_service_remove_member(
                db, authenticated_user_id, target_gid, target_uid, connection_id, now_ms,
                &removed_user, &new_member_count);
            password_wipe(removed_user.password_hash, sizeof(removed_user.password_hash));
            if (gres == GROUP_SERVICE_OK) {
                char uid_str[32];
                snprintf(uid_str, sizeof(uid_str), "%lld", (long long)target_uid);
                log_info("group.member.remove", "SUCCESS", &authenticated_user_id, connection_id, "user", uid_str);
                result = encoded_result(
                    protocol_encode_group_member_remove_response(&request, target_gid, target_uid, output), false);

                if (g_notification_dispatcher != NULL) {
                    ByteBuffer mem_buf = {0};
                    if (buffer_init(&mem_buf, 512) == BUFFER_OK) {
                        if (protocol_encode_group_member_changed_event(
                                target_gid, target_uid, removed_user.username, "removed",
                                authenticated_user_id, (int32_t)new_member_count, &mem_buf) == PROTOCOL_OK) {
                            GroupMemberRecord all_mems[CHAT_GROUP_MAX_MEMBERS];
                            size_t all_count = 0;
                            bool dummy_more = false;
                            if (group_repo_list_members(db, target_gid, 0, CHAT_GROUP_MAX_MEMBERS,
                                                        all_mems, &all_count, &dummy_more) == GROUP_REPO_OK) {
                                for (size_t mi = 0; mi < all_count; mi++) {
                                    g_notification_dispatcher(g_notification_user_data, all_mems[mi].user_id, &mem_buf);
                                }
                            }
                            g_notification_dispatcher(g_notification_user_data, target_uid, &mem_buf);
                        }
                        buffer_destroy(&mem_buf);
                    }
                }
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
            }
        }
    } else if (strcmp(request.type, "group.owner.transfer") == 0) {
        cJSON *gid_item = cJSON_GetObjectItemCaseSensitive(request.data, "group_id");
        cJSON *uid_item = cJSON_GetObjectItemCaseSensitive(request.data, "new_owner_user_id");
        int64_t target_gid = 0;
        int64_t new_owner_id = 0;
        if (!cJSON_IsObject(request.data) || gid_item == NULL || uid_item == NULL ||
            cJSON_GetArraySize(request.data) != 2 ||
            !parse_json_id_field(gid_item, &target_gid) ||
            !parse_json_id_field(uid_item, &new_owner_id)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            struct timespec now;
            int64_t now_ms = 0;
            if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            }
            ChatGroupRecord updated_grp = {0};
            GroupServiceResult gres = group_service_transfer_ownership(
                db, authenticated_user_id, target_gid, new_owner_id, connection_id, now_ms, &updated_grp);
            if (gres == GROUP_SERVICE_OK) {
                char gid_str[32];
                snprintf(gid_str, sizeof(gid_str), "%lld", (long long)target_gid);
                log_info("group.owner.transfer", "SUCCESS", &authenticated_user_id, connection_id, "group", gid_str);
                ProtocolGroup pg = {0};
                pg.group_id = updated_grp.group_id;
                snprintf(pg.name, sizeof(pg.name), "%s", updated_grp.name);
                snprintf(pg.visibility, sizeof(pg.visibility), "%s", updated_grp.visibility);
                pg.owner_user_id = updated_grp.owner_id;
                pg.member_count = (int32_t)updated_grp.member_count;
                pg.created_at = updated_grp.created_at;

                result = encoded_result(
                    protocol_encode_group_response(&request, &pg, output), false);

                if (g_notification_dispatcher != NULL) {
                    ByteBuffer own_buf = {0};
                    if (buffer_init(&own_buf, 512) == BUFFER_OK) {
                        if (protocol_encode_group_owner_changed_event(
                                target_gid, authenticated_user_id, new_owner_id, now_ms, &own_buf) == PROTOCOL_OK) {
                            GroupMemberRecord all_mems[CHAT_GROUP_MAX_MEMBERS];
                            size_t all_count = 0;
                            bool dummy_more = false;
                            if (group_repo_list_members(db, target_gid, 0, CHAT_GROUP_MAX_MEMBERS,
                                                        all_mems, &all_count, &dummy_more) == GROUP_REPO_OK) {
                                for (size_t mi = 0; mi < all_count; mi++) {
                                    g_notification_dispatcher(g_notification_user_data, all_mems[mi].user_id, &own_buf);
                                }
                            }
                        }
                        buffer_destroy(&own_buf);
                    }
                }
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
            }
        }
    } else if (strcmp(request.type, "group.leave") == 0) {
        cJSON *gid_item = cJSON_GetObjectItemCaseSensitive(request.data, "group_id");
        int64_t target_gid = 0;
        if (!cJSON_IsObject(request.data) || gid_item == NULL ||
            cJSON_GetArraySize(request.data) != 1 ||
            !parse_json_id_field(gid_item, &target_gid)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            struct timespec now;
            int64_t now_ms = 0;
            if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            }
            bool closed = false;
            ChatGroupRecord grp = {0};
            GroupMemberRecord snapshot_members[CHAT_GROUP_MAX_MEMBERS];
            size_t snapshot_count = 0;
            size_t new_member_count = 0;
            GroupInvitationRecord canceled_invs[64];
            size_t canceled_count = 0;
            GroupServiceResult gres = group_service_leave_ex(
                db, authenticated_user_id, target_gid, connection_id, now_ms,
                &closed, &grp, snapshot_members, &snapshot_count, &new_member_count,
                canceled_invs, 64, &canceled_count);
            if (gres == GROUP_SERVICE_OK) {
                char gid_str[32];
                snprintf(gid_str, sizeof(gid_str), "%lld", (long long)target_gid);
                log_info(closed ? "group.close" : "group.leave", "SUCCESS",
                         &authenticated_user_id, connection_id, "group", gid_str);
                result = encoded_result(
                    protocol_encode_group_leave_response(&request, target_gid, closed, output), false);

                if (g_notification_dispatcher != NULL) {
                    if (closed) {
                        /* 1. Thông báo group.invite.resolved ("cancelled") cho các lời mời đang chờ bị hủy */
                        for (size_t ci = 0; ci < canceled_count; ci++) {
                            ByteBuffer inv_buf = {0};
                            if (buffer_init(&inv_buf, 512) == BUFFER_OK) {
                                if (protocol_encode_group_invite_resolved_event(
                                        canceled_invs[ci].invitation_id, target_gid,
                                        "cancelled", authenticated_user_id, &inv_buf) == PROTOCOL_OK) {
                                    if (session_mgr == NULL ||
                                        session_manager_is_user_online(session_mgr, canceled_invs[ci].inviter_id)) {
                                        g_notification_dispatcher(g_notification_user_data,
                                                                  canceled_invs[ci].inviter_id, &inv_buf);
                                    }
                                    if (canceled_invs[ci].invitee_id != canceled_invs[ci].inviter_id &&
                                        (session_mgr == NULL ||
                                         session_manager_is_user_online(session_mgr, canceled_invs[ci].invitee_id))) {
                                        g_notification_dispatcher(g_notification_user_data,
                                                                  canceled_invs[ci].invitee_id, &inv_buf);
                                    }
                                }
                                buffer_destroy(&inv_buf);
                            }
                        }

                        /* 2. Phát group.closed (sự kiện kết thúc nhóm) tới mọi member trong snapshot */
                        ByteBuffer close_buf = {0};
                        if (buffer_init(&close_buf, 512) == BUFFER_OK) {
                            if (protocol_encode_group_closed_event(
                                    target_gid, grp.name, authenticated_user_id, now_ms, &close_buf) == PROTOCOL_OK) {
                                for (size_t si = 0; si < snapshot_count; si++) {
                                    g_notification_dispatcher(g_notification_user_data, snapshot_members[si].user_id, &close_buf);
                                }
                            }
                            buffer_destroy(&close_buf);
                        }
                    } else {
                        /* Phát group.member.changed (action: "left") tới thành viên còn lại và người rời */
                        UserRecord actor_user = {0};
                        user_repo_find_by_id(db, authenticated_user_id, &actor_user);
                        password_wipe(actor_user.password_hash, sizeof(actor_user.password_hash));
                        ByteBuffer mem_buf = {0};
                        if (buffer_init(&mem_buf, 512) == BUFFER_OK) {
                            if (protocol_encode_group_member_changed_event(
                                    target_gid, authenticated_user_id, actor_user.username,
                                    "left", authenticated_user_id, (int32_t)new_member_count, &mem_buf) == PROTOCOL_OK) {
                                GroupMemberRecord rem_mems[CHAT_GROUP_MAX_MEMBERS];
                                size_t rem_count = 0;
                                bool dummy_more = false;
                                if (group_repo_list_members(db, target_gid, 0, CHAT_GROUP_MAX_MEMBERS,
                                                            rem_mems, &rem_count, &dummy_more) == GROUP_REPO_OK) {
                                    for (size_t ri = 0; ri < rem_count; ri++) {
                                        g_notification_dispatcher(g_notification_user_data, rem_mems[ri].user_id, &mem_buf);
                                    }
                                }
                                g_notification_dispatcher(g_notification_user_data, authenticated_user_id, &mem_buf);
                            }
                            buffer_destroy(&mem_buf);
                        }
                    }
                }
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
            }
        }
    } else if (strcmp(request.type, "group.send") == 0) {
        cJSON *gid_item = cJSON_GetObjectItemCaseSensitive(request.data, "group_id");
        cJSON *cid_item = cJSON_GetObjectItemCaseSensitive(request.data, "client_msg_id");
        cJSON *text_item = cJSON_GetObjectItemCaseSensitive(request.data, "text");

        int64_t target_gid = 0;
        if (!cJSON_IsObject(request.data) || gid_item == NULL || cid_item == NULL || text_item == NULL ||
            cJSON_GetArraySize(request.data) != 3 ||
            !parse_json_id_field(gid_item, &target_gid) ||
            !cJSON_IsString(cid_item) || !cJSON_IsString(text_item) ||
            !message_repo_validate_client_msg_id(cid_item->valuestring) ||
            !message_repo_validate_body(text_item->valuestring, NULL)) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_VALIDATION, output), false);
        } else if (db == NULL) {
            result = encoded_result(protocol_encode_error_response(
                &request, PROTOCOL_ERROR_STORAGE, output), false);
        } else {
            struct timespec now;
            int64_t now_ms = 0;
            if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
                now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            }
            GroupMessageRecord msg = {0};
            int64_t recipient_ids[CHAT_GROUP_MAX_MEMBERS];
            size_t recipient_count = 0;
            GroupServiceResult gres = group_service_send_message(
                db, authenticated_user_id, target_gid,
                cid_item->valuestring, text_item->valuestring,
                connection_id, now_ms,
                &msg, recipient_ids, CHAT_GROUP_MAX_MEMBERS, &recipient_count);

            if (gres == GROUP_SERVICE_OK || gres == GROUP_SERVICE_IDEMPOTENT_HIT) {
                char mid_str[32];
                snprintf(mid_str, sizeof(mid_str), "%lld", (long long)msg.message_id);
                log_info("group.send", "SUCCESS", &authenticated_user_id, connection_id, "group_message", mid_str);
                result = encoded_result(
                    protocol_encode_group_send_response(
                        &request, "group", msg.message_id, msg.client_msg_id,
                        msg.created_at, "stored", output),
                    false);

                if (gres == GROUP_SERVICE_OK &&
                    (g_message_delivery_dispatcher != NULL || g_notification_dispatcher != NULL)) {
                    ByteBuffer event_buf = {0};
                    if (buffer_init(&event_buf, CHAT_FRAME_HEADER_BYTES + CHAT_MAX_FRAME_BODY_BYTES) == BUFFER_OK) {
                        if (protocol_encode_group_message_event(
                                msg.message_id, msg.client_msg_id,
                                msg.group_id, msg.group_name,
                                msg.sender_id, msg.sender_username,
                                msg.body, msg.created_at, &event_buf) == PROTOCOL_OK) {
                            for (size_t ri = 0; ri < recipient_count; ri++) {
                                if (session_mgr != NULL &&
                                    !session_manager_is_user_online(session_mgr, recipient_ids[ri])) {
                                    continue;
                                }
                                dispatch_live_message_event(
                                    recipient_ids[ri], msg.message_id, "group", &event_buf);
                            }
                        }
                        buffer_destroy(&event_buf);
                    }
                }
            } else {
                result = encoded_result(protocol_encode_error_response(
                    &request, map_group_service_error_code(gres, db, &is_retryable_error), output), false);
            }
        }
    } else {
        result = encoded_result(protocol_encode_error_response(
            &request, PROTOCOL_ERROR_UNKNOWN_TYPE, output), false);
    }

    if (!is_retryable_error && cache != NULL && high_water_request_id != NULL &&
        req_id > *high_water_request_id) {
        *high_water_request_id = req_id;
    }

    if (should_cache && !is_retryable_error && cache != NULL && data_json != NULL &&
        output != NULL && output->length >= before_length + CHAT_FRAME_HEADER_BYTES &&
        (result == ROUTER_OK || result == ROUTER_CLOSE_AFTER_FLUSH)) {
        const unsigned char *hdr = output->data + before_length;
        uint32_t resp_body_len = ((uint32_t)hdr[0] << 24) |
                                 ((uint32_t)hdr[1] << 16) |
                                 ((uint32_t)hdr[2] << 8) |
                                 (uint32_t)hdr[3];
        size_t resp_frame_len = CHAT_FRAME_HEADER_BYTES + (size_t)resp_body_len;
        if (before_length + resp_frame_len <= output->length) {
            request_cache_put(cache, req_id, request.type, data_json,
                              output->data + before_length, resp_frame_len);
        }
    }
    if (data_json != NULL) {
        cJSON_free(data_json);
        data_json = NULL;
    }
    destroy_request_safely(&request);
    return result;
}
