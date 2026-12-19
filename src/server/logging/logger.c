#define _POSIX_C_SOURCE 200809L

#include "server/logging/logger.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static Logger g_default_logger = {0};
static bool g_default_logger_initialized = false;

static void ensure_parent_dir_exists(const char *filepath)
{
    char tmp[512];
    strncpy(tmp, filepath, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    char *last_slash = strrchr(tmp, '/');
    if (last_slash == NULL || last_slash == tmp) {
        return;
    }
    *last_slash = '\0';
    for (char *p = tmp + 1; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0700);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0700);
}

static FILE *open_log_stream(const char *filepath, bool truncate_existing)
{
    int flags = O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC;
    if (truncate_existing) {
        flags |= O_TRUNC;
    }
    int fd = open(filepath, flags, 0600);
    if (fd < 0) {
        return NULL;
    }
    (void)fchmod(fd, 0600);
    FILE *fp = fdopen(fd, "a");
    if (fp == NULL) {
        close(fd);
        return NULL;
    }
    return fp;
}

static void sanitize_log_field(const char *src, const char *fallback, char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) {
        return;
    }
    const char *input = (src != NULL && src[0] != '\0') ? src : fallback;
    if (input == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; input[i] != '\0' && i + 1 < dst_size; ++i) {
        unsigned char c = (unsigned char)input[i];
        if (c < 0x20u || c == 0x7fu || c == ' ' || c == '=') {
            dst[i] = '_';
        } else {
            dst[i] = (char)c;
        }
    }
    dst[i] = '\0';
}

static size_t get_file_size(const char *filepath)
{
    struct stat st;
    if (stat(filepath, &st) == 0) {
        return (size_t)st.st_size;
    }
    return 0;
}

bool logger_init(Logger *logger, const char *filepath, size_t max_bytes, size_t max_backup_files)
{
    if (logger == NULL) {
        return false;
    }
    memset(logger, 0, sizeof(*logger));

    if (filepath == NULL || filepath[0] == '\0') {
        logger->use_stderr_fallback = true;
        return true;
    }

    strncpy(logger->filepath, filepath, sizeof(logger->filepath) - 1);
    logger->max_bytes = max_bytes > 0 ? max_bytes : CHAT_LOG_MAX_BYTES;
    logger->max_backup_files = max_backup_files > 0 ? max_backup_files : CHAT_LOG_MAX_BACKUP_FILES;

    ensure_parent_dir_exists(logger->filepath);

    logger->fp = open_log_stream(logger->filepath, false);
    if (logger->fp == NULL) {
        logger->use_stderr_fallback = true;
        return false;
    }

    logger->current_size = get_file_size(logger->filepath);
    return true;
}

void logger_close(Logger *logger)
{
    if (logger == NULL) {
        return;
    }
    if (logger->fp != NULL) {
        fflush(logger->fp);
        fclose(logger->fp);
        logger->fp = NULL;
    }
    logger->current_size = 0;
    logger->use_stderr_fallback = false;
}

bool logger_rotate(Logger *logger)
{
    if (logger == NULL || logger->filepath[0] == '\0') {
        return false;
    }

    if (logger->max_backup_files == 0) {
        logger->max_backup_files = CHAT_LOG_MAX_BACKUP_FILES;
    }
    if (logger->max_bytes == 0) {
        logger->max_bytes = CHAT_LOG_MAX_BYTES;
    }

    if (logger->fp != NULL) {
        fflush(logger->fp);
        fclose(logger->fp);
        logger->fp = NULL;
    }

    /* Xoay từ file có index cao nhất xuống */
    for (size_t i = logger->max_backup_files; i >= 1; --i) {
        char old_path[560];
        char new_path[560];

        if (i == 1) {
            snprintf(old_path, sizeof(old_path), "%s", logger->filepath);
            snprintf(new_path, sizeof(new_path), "%s.1", logger->filepath);
        } else {
            snprintf(old_path, sizeof(old_path), "%s.%zu", logger->filepath, i - 1);
            snprintf(new_path, sizeof(new_path), "%s.%zu", logger->filepath, i);
        }

        /* Nếu đích là max_backup_files, xóa file cũ trước khi rename */
        if (i == logger->max_backup_files) {
            unlink(new_path);
        }

        if (access(old_path, F_OK) == 0) {
            rename(old_path, new_path);
        }
    }

    /* Mở lại file log chính ở trạng thái mới (O_APPEND | O_TRUNC | O_CLOEXEC, 0600) */
    logger->fp = open_log_stream(logger->filepath, true);
    if (logger->fp == NULL) {
        logger->use_stderr_fallback = true;
        logger->current_size = 0;
        return false;
    }

    logger->current_size = 0;
    logger->use_stderr_fallback = false;
    return true;
}

static const char *level_to_string(LogLevel level)
{
    switch (level) {
    case LOG_LEVEL_INFO:
        return "INFO";
    case LOG_LEVEL_WARN:
        return "WARN";
    case LOG_LEVEL_ERROR:
        return "ERROR";
    }
    return "INFO";
}

void logger_log(Logger *logger,
                LogLevel level,
                int64_t occurred_at_ms,
                const int64_t *actor_user_id,
                const char *connection_id,
                const char *action,
                const char *outcome,
                const char *target_type,
                const char *target_id,
                const char *error_code)
{
    /* Tính toán thời gian ISO-8601 */
    time_t sec;
    int msec = 0;
    if (occurred_at_ms > 0) {
        sec = (time_t)(occurred_at_ms / 1000);
        msec = (int)(occurred_at_ms % 1000);
    } else {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            sec = ts.tv_sec;
            msec = (int)(ts.tv_nsec / 1000000);
        } else {
            sec = time(NULL);
            msec = 0;
        }
    }

    struct tm tm_buf;
    gmtime_r(&sec, &tm_buf);
    char time_str[64];
    snprintf(time_str, sizeof(time_str), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
             tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
             tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, msec);

    /* Chuẩn bị và lọc an toàn các trường metadata theo Allowlist (chống log forging) */
    char actor_buf[32] = "none";
    if (actor_user_id != NULL) {
        snprintf(actor_buf, sizeof(actor_buf), "%lld", (long long)*actor_user_id);
    }

    char conn_buf[64];
    char act_buf[96];
    char out_buf[64];
    char tgt_type_buf[64];
    char tgt_id_buf[128];
    char err_code_buf[96];

    sanitize_log_field(connection_id, "none", conn_buf, sizeof(conn_buf));
    sanitize_log_field(action, "unknown", act_buf, sizeof(act_buf));
    sanitize_log_field(outcome, "SUCCESS", out_buf, sizeof(out_buf));
    sanitize_log_field(target_type, "none", tgt_type_buf, sizeof(tgt_type_buf));
    sanitize_log_field(target_id, "none", tgt_id_buf, sizeof(tgt_id_buf));
    sanitize_log_field(error_code, "none", err_code_buf, sizeof(err_code_buf));

    char line_buf[1024];
    int formatted = snprintf(line_buf, sizeof(line_buf),
                             "[%s] level=%s action=%s outcome=%s actor_user_id=%s conn_id=%s target_type=%s target_id=%s error_code=%s\n",
                             time_str,
                             level_to_string(level),
                             act_buf,
                             out_buf,
                             actor_buf,
                             conn_buf,
                             tgt_type_buf,
                             tgt_id_buf,
                             err_code_buf);
    if (formatted <= 0) {
        return;
    }
    size_t line_len = (size_t)formatted;
    if (line_len >= sizeof(line_buf)) {
        line_len = sizeof(line_buf) - 1;
        line_buf[line_len - 1] = '\n';
        line_buf[line_len] = '\0';
    }

    /* Fallback an toàn nếu logger NULL */
    FILE *out = stderr;
    bool writing_to_file = false;

    if (logger != NULL && !logger->use_stderr_fallback && logger->fp != NULL) {
        /* Kiểm tra xoay file trước khi ghi nếu bản ghi mới làm vượt ngưỡng max_bytes */
        if (logger->current_size >= logger->max_bytes ||
            (logger->current_size > 0 && logger->current_size + line_len > logger->max_bytes)) {
            logger_rotate(logger);
        }
        if (logger->fp != NULL) {
            out = logger->fp;
            writing_to_file = true;
        }
    }

    size_t written = fwrite(line_buf, 1, line_len, out);
    if (written == line_len && fflush(out) == 0) {
        if (writing_to_file && logger != NULL) {
            logger->current_size += written;
        }
    } else if (writing_to_file && logger != NULL) {
        /* I/O error trên file: fallback an toàn ra stderr, không abort và không gọi lại DB */
        logger->use_stderr_fallback = true;
        fprintf(stderr, "%.*s", (int)line_len, line_buf);
    }
}

bool logger_global_init(const char *filepath)
{
    if (g_default_logger_initialized) {
        logger_global_close();
    }
    bool ok = logger_init(&g_default_logger, filepath, CHAT_LOG_MAX_BYTES, CHAT_LOG_MAX_BACKUP_FILES);
    g_default_logger_initialized = true;
    return ok;
}

void logger_global_close(void)
{
    if (g_default_logger_initialized) {
        logger_close(&g_default_logger);
        g_default_logger_initialized = false;
    }
}

Logger *logger_global_get(void)
{
    if (!g_default_logger_initialized) {
        return NULL;
    }
    return &g_default_logger;
}

void log_info(const char *action, const char *outcome, const int64_t *actor, const char *conn_id, const char *target_type, const char *target_id)
{
    Logger *lg = logger_global_get();
    if (lg != NULL) {
        logger_log(lg, LOG_LEVEL_INFO, 0, actor, conn_id, action, outcome, target_type, target_id, NULL);
    }
}

void log_warn(const char *action, const char *outcome, const int64_t *actor, const char *conn_id, const char *target_type, const char *target_id, const char *error_code)
{
    Logger *lg = logger_global_get();
    if (lg != NULL) {
        logger_log(lg, LOG_LEVEL_WARN, 0, actor, conn_id, action, outcome, target_type, target_id, error_code);
    }
}

void log_error(const char *action, const char *outcome, const int64_t *actor, const char *conn_id, const char *target_type, const char *target_id, const char *error_code)
{
    Logger *lg = logger_global_get();
    if (lg != NULL) {
        logger_log(lg, LOG_LEVEL_ERROR, 0, actor, conn_id, action, outcome, target_type, target_id, error_code);
    }
}
