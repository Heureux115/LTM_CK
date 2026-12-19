#define _XOPEN_SOURCE 700

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cjson/cJSON.h>
#include <gtk/gtk.h>
#include <libnotify/notify.h>
#include <webkit2/webkit2.h>

#include "client_gui/gui_bridge.h"
#include "shared/limits.h"

typedef struct {
    GtkWidget *window;
    WebKitWebView *webview;
    GuiBridge *bridge;
    bool alive;
    bool notify_ready;
    char default_host[256];
    uint16_t default_port;
    char store_dir[PATH_MAX];
    const char *screenshot_path;
    int screenshot_delay_ms;
    const char *eval_after_load;
} GuiAppContext;

typedef struct {
    GuiAppContext *app;
    char *json;
} IdleBridgePacket;

static void wipe_bytes(void *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }
    volatile unsigned char *p = (volatile unsigned char *)buf;
    while (len-- > 0) {
        *p++ = 0;
    }
}

static void ensure_dir_0700(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0700);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0700);
}

static bool sanitize_store_key(const char *key, char *out, size_t out_size)
{
    if (key == NULL || key[0] == '\0' || out == NULL || out_size < 4) {
        return false;
    }
    size_t i = 0;
    for (; key[i] != '\0' && i + 1 < out_size; ++i) {
        char c = key[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
        out[i] = c;
    }
    out[i] = '\0';
    return i > 0 && key[i] == '\0';
}

static cJSON *load_store_json(const GuiAppContext *app, const char *key)
{
    char safe_key[128];
    if (!sanitize_store_key(key, safe_key, sizeof(safe_key))) {
        return NULL;
    }
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s.json", app->store_dir, safe_key);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return NULL;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 2 * 1024 * 1024L || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (buf == NULL) {
        fclose(fp);
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[rd] = '\0';
    cJSON *parsed = cJSON_ParseWithLength(buf, rd);
    free(buf);
    return parsed;
}

static bool save_store_json(const GuiAppContext *app, const char *key, const cJSON *data)
{
    char safe_key[128];
    if (data == NULL || !sanitize_store_key(key, safe_key, sizeof(safe_key))) {
        return false;
    }
    ensure_dir_0700(app->store_dir);
    char path[PATH_MAX];
    char tmp_path[PATH_MAX];
    int n1 = snprintf(path, sizeof(path), "%s/%s.json", app->store_dir, safe_key);
    int n2 = snprintf(tmp_path, sizeof(tmp_path), "%s/%s.json.tmp", app->store_dir, safe_key);
    if (n1 <= 0 || (size_t)n1 >= sizeof(path) || n2 <= 0 || (size_t)n2 >= sizeof(tmp_path)) {
        return false;
    }

    char *printed = cJSON_PrintUnformatted(data);
    if (printed == NULL) {
        return false;
    }
    size_t len = strlen(printed);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        cJSON_free(printed);
        return false;
    }
    (void)fchmod(fd, 0600);
    ssize_t wr = write(fd, printed, len);
    int fs = fsync(fd);
    close(fd);
    cJSON_free(printed);

    if (wr != (ssize_t)len || fs != 0) {
        unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return false;
    }
    return true;
}

/* Gửi một chuỗi JSON sang hàm JS window.__onNativeBridgeEvent trên GTK Main Thread */
static void eval_event_on_webview(GuiAppContext *app, const char *event_json)
{
    if (app == NULL || !app->alive || app->webview == NULL || event_json == NULL) {
        return;
    }
    size_t len = strlen(event_json);
    /* Bọc thành lời gọi hàm JS an toàn, tránh lỗi ký tự U+2028 / U+2029 trong JS parser */
    GString *script = g_string_sized_new(len + 64);
    g_string_append(script, "if(window.__onNativeBridgeEvent){window.__onNativeBridgeEvent(");
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)event_json[i];
        if (c == 0xE2u && i + 2 < len &&
            (unsigned char)event_json[i + 1] == 0x80u &&
            ((unsigned char)event_json[i + 2] == 0xA8u ||
             (unsigned char)event_json[i + 2] == 0xA9u)) {
            g_string_append(script, (unsigned char)event_json[i + 2] == 0xA8u ? "\\u2028" : "\\u2029");
            i += 2;
        } else {
            g_string_append_c(script, (gchar)c);
        }
    }
    g_string_append(script, ");}");

    webkit_web_view_evaluate_javascript(app->webview,
                                        script->str,
                                        (gssize)script->len,
                                        NULL,
                                        NULL,
                                        NULL,
                                        NULL,
                                        NULL);
    g_string_free(script, TRUE);
}

static void free_idle_packet(gpointer data)
{
    IdleBridgePacket *pkt = (IdleBridgePacket *)data;
    if (pkt != NULL) {
        free(pkt->json);
        free(pkt);
    }
}

static gboolean dispatch_bridge_event_idle(gpointer data)
{
    IdleBridgePacket *pkt = (IdleBridgePacket *)data;
    if (pkt != NULL && pkt->app != NULL && pkt->app->alive) {
        eval_event_on_webview(pkt->app, pkt->json);
    }
    return G_SOURCE_REMOVE;
}

/* Được gọi từ luồng mạng C11 -> đẩy sang GTK Main Thread qua g_idle_add_full */
static void on_worker_bridge_event(void *user_data, const char *event_json)
{
    GuiAppContext *app = (GuiAppContext *)user_data;
    if (app == NULL || event_json == NULL) {
        return;
    }
    IdleBridgePacket *pkt = (IdleBridgePacket *)malloc(sizeof(*pkt));
    if (pkt == NULL) {
        return;
    }
    size_t len = strlen(event_json);
    pkt->json = (char *)malloc(len + 1);
    if (pkt->json == NULL) {
        free(pkt);
        return;
    }
    memcpy(pkt->json, event_json, len + 1);
    pkt->app = app;
    g_idle_add_full(G_PRIORITY_DEFAULT, dispatch_bridge_event_idle, pkt, free_idle_packet);
}

static void send_boot_payload(GuiAppContext *app)
{
    cJSON *boot = cJSON_CreateObject();
    if (boot == NULL) {
        return;
    }
    cJSON_AddStringToObject(boot, "bridge_event", "boot");
    cJSON_AddStringToObject(boot, "default_host", app->default_host);
    cJSON_AddNumberToObject(boot, "default_port", (double)app->default_port);

    cJSON *settings = load_store_json(app, "settings");
    if (settings != NULL) {
        cJSON_AddItemToObject(boot, "settings", settings);
    }
    char *printed = cJSON_PrintUnformatted(boot);
    cJSON_Delete(boot);
    if (printed != NULL) {
        eval_event_on_webview(app, printed);
        cJSON_free(printed);
    }
}

static void on_js_message_received(WebKitUserContentManager *manager,
                                   WebKitJavascriptResult *js_result,
                                   gpointer user_data)
{
    (void)manager;
    GuiAppContext *app = (GuiAppContext *)user_data;
    if (app == NULL || !app->alive || js_result == NULL) {
        return;
    }

    JSCValue *val = webkit_javascript_result_get_js_value(js_result);
    if (val == NULL || !jsc_value_is_string(val)) {
        return;
    }

    char *raw = jsc_value_to_string(val);
    if (raw == NULL) {
        return;
    }

    cJSON *doc = cJSON_Parse(raw);
    if (doc == NULL || !cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        g_free(raw);
        return;
    }

    const cJSON *cmd_item = cJSON_GetObjectItemCaseSensitive(doc, "cmd");
    const char *cmd = (cJSON_IsString(cmd_item) && cmd_item->valuestring != NULL) ?
                      cmd_item->valuestring : "";

    if (strcmp(cmd, "ui_ready") == 0) {
        send_boot_payload(app);
    } else if (strcmp(cmd, "connect") == 0) {
        const cJSON *h = cJSON_GetObjectItemCaseSensitive(doc, "host");
        const cJSON *p = cJSON_GetObjectItemCaseSensitive(doc, "port");
        const char *host = (cJSON_IsString(h) && h->valuestring != NULL) ? h->valuestring : CHAT_DEFAULT_HOST;
        int port = cJSON_IsNumber(p) ? (int)p->valuedouble : CHAT_DEFAULT_PORT;
        if (port > 0 && port <= 65535) {
            gui_bridge_connect(app->bridge, host, (uint16_t)port);
        }
    } else if (strcmp(cmd, "disconnect") == 0) {
        gui_bridge_disconnect(app->bridge);
    } else if (strcmp(cmd, "send") == 0) {
        cJSON *j = cJSON_GetObjectItemCaseSensitive(doc, "json");
        const cJSON *sec = cJSON_GetObjectItemCaseSensitive(doc, "secret");
        bool is_secret = cJSON_IsTrue(sec);
        if (cJSON_IsString(j) && j->valuestring != NULL) {
            gui_bridge_send_json(app->bridge, j->valuestring, is_secret);
            if (is_secret) {
                wipe_bytes(j->valuestring, strlen(j->valuestring));
            }
        }
        if (is_secret) {
            wipe_bytes(raw, strlen(raw));
        }
    } else if (strcmp(cmd, "set_title") == 0) {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(doc, "title");
        if (cJSON_IsString(t) && t->valuestring != NULL && app->window != NULL) {
            gtk_window_set_title(GTK_WINDOW(app->window), t->valuestring);
        }
    } else if (strcmp(cmd, "notify") == 0) {
        const cJSON *title_item = cJSON_GetObjectItemCaseSensitive(doc, "title");
        const cJSON *body_item = cJSON_GetObjectItemCaseSensitive(doc, "body");
        const cJSON *force_item = cJSON_GetObjectItemCaseSensitive(doc, "force");
        bool win_focused = (app->window != NULL) && gtk_window_is_active(GTK_WINDOW(app->window));
        if (app->notify_ready && (!win_focused || cJSON_IsTrue(force_item)) &&
            cJSON_IsString(title_item) && title_item->valuestring != NULL) {
            const char *body_str = (cJSON_IsString(body_item) && body_item->valuestring != NULL) ?
                                   body_item->valuestring : "";
            NotifyNotification *n = notify_notification_new(title_item->valuestring,
                                                            body_str,
                                                            "mail-message-new");
            if (n != NULL) {
                notify_notification_set_timeout(n, 4000);
                (void)notify_notification_show(n, NULL);
                g_object_unref(G_OBJECT(n));
            }
        }
    } else if (strcmp(cmd, "save_store") == 0) {
        const cJSON *k = cJSON_GetObjectItemCaseSensitive(doc, "key");
        const cJSON *d = cJSON_GetObjectItemCaseSensitive(doc, "data");
        if (cJSON_IsString(k) && k->valuestring != NULL && d != NULL) {
            (void)save_store_json(app, k->valuestring, d);
        }
    } else if (strcmp(cmd, "load_store") == 0) {
        const cJSON *k = cJSON_GetObjectItemCaseSensitive(doc, "key");
        if (cJSON_IsString(k) && k->valuestring != NULL) {
            cJSON *loaded = load_store_json(app, k->valuestring);
            cJSON *ev = cJSON_CreateObject();
            if (ev != NULL) {
                cJSON_AddStringToObject(ev, "bridge_event", "store_loaded");
                cJSON_AddStringToObject(ev, "key", k->valuestring);
                if (loaded != NULL) {
                    cJSON_AddItemToObject(ev, "data", loaded);
                } else {
                    cJSON_AddNullToObject(ev, "data");
                }
                char *printed = cJSON_PrintUnformatted(ev);
                cJSON_Delete(ev);
                if (printed != NULL) {
                    eval_event_on_webview(app, printed);
                    cJSON_free(printed);
                }
            } else {
                cJSON_Delete(loaded);
            }
        }
    }

    cJSON_Delete(doc);
    g_free(raw);
}

static void on_snapshot_finished(GObject *source_object, GAsyncResult *res, gpointer user_data)
{
    GuiAppContext *app = (GuiAppContext *)user_data;
    GError *err = NULL;
    cairo_surface_t *surface = webkit_web_view_get_snapshot_finish(
        WEBKIT_WEB_VIEW(source_object), res, &err);
    if (surface != NULL && app != NULL && app->screenshot_path != NULL) {
        cairo_surface_write_to_png(surface, app->screenshot_path);
        cairo_surface_destroy(surface);
    }
    if (err != NULL) {
        fprintf(stderr, "Snapshot error: %s\n", err->message);
        g_error_free(err);
    }
    gtk_main_quit();
}

static gboolean trigger_screenshot_timeout(gpointer user_data)
{
    GuiAppContext *app = (GuiAppContext *)user_data;
    if (app == NULL || !app->alive || app->webview == NULL) {
        gtk_main_quit();
        return G_SOURCE_REMOVE;
    }
    webkit_web_view_get_snapshot(app->webview,
                                 WEBKIT_SNAPSHOT_REGION_VISIBLE,
                                 WEBKIT_SNAPSHOT_OPTIONS_NONE,
                                 NULL,
                                 on_snapshot_finished,
                                 app);
    return G_SOURCE_REMOVE;
}

static void on_load_changed(WebKitWebView *web_view, WebKitLoadEvent load_event, gpointer user_data)
{
    GuiAppContext *app = (GuiAppContext *)user_data;
    if (load_event != WEBKIT_LOAD_FINISHED || app == NULL || !app->alive) {
        return;
    }
    if (app->eval_after_load != NULL && app->eval_after_load[0] != '\0') {
        webkit_web_view_evaluate_javascript(web_view,
                                            app->eval_after_load,
                                            -1,
                                            NULL,
                                            NULL,
                                            NULL,
                                            NULL,
                                            NULL);
    }
    if (app->screenshot_path != NULL) {
        int delay = app->screenshot_delay_ms > 0 ? app->screenshot_delay_ms : 1200;
        g_timeout_add((guint)delay, trigger_screenshot_timeout, app);
    }
}

static void on_window_destroy(GtkWidget *widget, gpointer user_data)
{
    (void)widget;
    GuiAppContext *app = (GuiAppContext *)user_data;
    if (app != NULL) {
        app->alive = false;
    }
    gtk_main_quit();
}

static bool resolve_ui_index_uri(char *uri_out, size_t uri_size)
{
    char resolved[PATH_MAX];
    const char *candidates[3];
    char rel_from_exe[PATH_MAX] = {0};

    ssize_t exe_len = readlink("/proc/self/exe", rel_from_exe, sizeof(rel_from_exe) - 1);
    if (exe_len > 0) {
        rel_from_exe[exe_len] = '\0';
        char *slash = strrchr(rel_from_exe, '/');
        if (slash != NULL) {
            *slash = '\0';
            char candidate_buf[PATH_MAX];
            int n = snprintf(candidate_buf, sizeof(candidate_buf),
                             "%s/../src/client_gui/ui/index.html", rel_from_exe);
            if (n > 0 && (size_t)n < sizeof(candidate_buf) &&
                realpath(candidate_buf, resolved) != NULL) {
                gchar *uri = g_filename_to_uri(resolved, NULL, NULL);
                if (uri != NULL) {
                    snprintf(uri_out, uri_size, "%s", uri);
                    g_free(uri);
                    return true;
                }
            }
        }
    }

    candidates[0] = "src/client_gui/ui/index.html";
    candidates[1] = "../src/client_gui/ui/index.html";
    candidates[2] = NULL;

    for (size_t i = 0; candidates[i] != NULL; ++i) {
        if (realpath(candidates[i], resolved) != NULL) {
            gchar *uri = g_filename_to_uri(resolved, NULL, NULL);
            if (uri != NULL) {
                snprintf(uri_out, uri_size, "%s", uri);
                g_free(uri);
                return true;
            }
        }
    }
    return false;
}

int main(int argc, char **argv)
{
    GuiAppContext app = {0};
    snprintf(app.default_host, sizeof(app.default_host), "%s", CHAT_DEFAULT_HOST);
    app.default_port = CHAT_DEFAULT_PORT;
    app.screenshot_delay_ms = 1200;

    const char *xdg_data = getenv("XDG_CONFIG_HOME");
    if (xdg_data != NULL && xdg_data[0] != '\0') {
        snprintf(app.store_dir, sizeof(app.store_dir), "%s/tcp-chat-gui", xdg_data);
    } else {
        const char *home = getenv("HOME");
        if (home != NULL && home[0] != '\0') {
            snprintf(app.store_dir, sizeof(app.store_dir), "%s/.config/tcp-chat-gui", home);
        } else {
            snprintf(app.store_dir, sizeof(app.store_dir), "data/gui_store");
        }
    }

    int pos_arg = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
            app.screenshot_path = argv[++i];
        } else if (strcmp(argv[i], "--screenshot-delay-ms") == 0 && i + 1 < argc) {
            app.screenshot_delay_ms = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--eval") == 0 && i + 1 < argc) {
            app.eval_after_load = argv[++i];
        } else if (strcmp(argv[i], "--store-dir") == 0 && i + 1 < argc) {
            snprintf(app.store_dir, sizeof(app.store_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            /* Xử lý bên dưới khi tạo cửa sổ */
            ++i;
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            ++i;
        } else if (argv[i][0] != '-') {
            if (pos_arg == 0) {
                snprintf(app.default_host, sizeof(app.default_host), "%s", argv[i]);
                pos_arg++;
            } else if (pos_arg == 1) {
                long p = strtol(argv[i], NULL, 10);
                if (p > 0 && p <= 65535) {
                    app.default_port = (uint16_t)p;
                }
                pos_arg++;
            }
        }
    }

    int init_w = 1280;
    int init_h = 820;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            int w = atoi(argv[++i]);
            if (w >= 360 && w <= 3840) {
                init_w = w;
            }
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            int h = atoi(argv[++i]);
            if (h >= 480 && h <= 2160) {
                init_h = h;
            }
        }
    }

    gtk_init(&argc, &argv);
    app.notify_ready = notify_init("PulseChat TCP") == TRUE;

    char index_uri[PATH_MAX + 32];
    if (!resolve_ui_index_uri(index_uri, sizeof(index_uri))) {
        fprintf(stderr, "Cannot locate src/client_gui/ui/index.html\n");
        if (app.notify_ready) {
            notify_uninit();
        }
        return EXIT_FAILURE;
    }

    app.alive = true;
    app.bridge = gui_bridge_create(on_worker_bridge_event, &app);
    if (app.bridge == NULL) {
        fprintf(stderr, "Cannot start non-blocking network worker thread\n");
        if (app.notify_ready) {
            notify_uninit();
        }
        return EXIT_FAILURE;
    }

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "PulseChat — TCP Realtime Workspace");
    gtk_window_set_default_size(GTK_WINDOW(app.window), init_w, init_h);
    gtk_widget_set_size_request(app.window, 420, 520);
    g_signal_connect(app.window, "destroy", G_CALLBACK(on_window_destroy), &app);

    WebKitUserContentManager *ucm = webkit_user_content_manager_new();
    g_signal_connect(ucm, "script-message-received::chatBridge",
                     G_CALLBACK(on_js_message_received), &app);
    webkit_user_content_manager_register_script_message_handler(ucm, "chatBridge");

    WebKitSettings *wk_settings = webkit_settings_new();
    webkit_settings_set_enable_javascript(wk_settings, TRUE);
    webkit_settings_set_enable_webaudio(wk_settings, TRUE);
    webkit_settings_set_enable_smooth_scrolling(wk_settings, TRUE);
    webkit_settings_set_hardware_acceleration_policy(
        wk_settings, WEBKIT_HARDWARE_ACCELERATION_POLICY_ALWAYS);
    webkit_settings_set_allow_file_access_from_file_urls(wk_settings, TRUE);

    GtkWidget *wv_widget = webkit_web_view_new_with_user_content_manager(ucm);
    app.webview = WEBKIT_WEB_VIEW(wv_widget);
    webkit_web_view_set_settings(app.webview, wk_settings);

    /* Nền khởi tạo trùng màu dark canvas để không chớp trắng khi mở cửa sổ */
    GdkRGBA bg_dark = {0.043, 0.051, 0.071, 1.0};
    webkit_web_view_set_background_color(app.webview, &bg_dark);

    g_signal_connect(app.webview, "load-changed", G_CALLBACK(on_load_changed), &app);
    webkit_web_view_load_uri(app.webview, index_uri);

    gtk_container_add(GTK_CONTAINER(app.window), wv_widget);
    gtk_widget_show_all(app.window);

    gtk_main();

    app.alive = false;
    gui_bridge_destroy(app.bridge);
    app.bridge = NULL;
    g_object_unref(wk_settings);
    g_object_unref(ucm);
    if (app.notify_ready) {
        notify_uninit();
    }
    return EXIT_SUCCESS;
}
