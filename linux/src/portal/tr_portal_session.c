#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_portal_internal.h"
#include "tr_omarchy.h"
#include "tr_settings.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_PORTAL

tr_portal_mgr_t g_portal = {
    .mu             = PTHREAD_MUTEX_INITIALIZER,
    .loop_ready_mu  = PTHREAD_MUTEX_INITIALIZER,
    .loop_ready_cv  = PTHREAD_COND_INITIALIZER,
    .pw_remote_fd   = -1,
    .clip_mu        = PTHREAD_MUTEX_INITIALIZER,
    .input_mu       = PTHREAD_MUTEX_INITIALIZER,
};

static atomic_uint g_req_seq = 1;

static void *portal_glib_loop_main(void *arg) {
    (void)arg;
    GMainContext *ctx = g_main_context_default();
    GMainLoop *loop = g_main_loop_new(ctx, FALSE);
    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);

    pthread_mutex_lock(&g_portal.loop_ready_mu);
    if (conn && loop) {
        g_portal.gctx = ctx;
        g_portal.gloop = loop;
        g_portal.conn = conn;
        g_portal.loop_ready = true;
        g_portal.loop_failed = false;
    } else {
        if (err) {
            fprintf(stderr, "[portal] D-Bus session connect failed: %s\n", err->message);
            g_error_free(err);
        }
        if (loop) g_main_loop_unref(loop);
        if (conn) g_object_unref(conn);
        g_portal.loop_failed = true;
    }
    pthread_cond_broadcast(&g_portal.loop_ready_cv);
    pthread_mutex_unlock(&g_portal.loop_ready_mu);

    if (conn && loop) {
        g_main_loop_run(loop);
    }
    return NULL;
}

bool tr_portal_ensure_bus_loop_locked(void) {
    if (g_portal.loop_started) {
        return g_portal.loop_ready && g_portal.conn != NULL;
    }

    pthread_mutex_lock(&g_portal.loop_ready_mu);
    g_portal.loop_ready = false;
    g_portal.loop_failed = false;
    pthread_mutex_unlock(&g_portal.loop_ready_mu);

    if (pthread_create(&g_portal.loop_thread, NULL, portal_glib_loop_main, NULL) != 0) {
        return false;
    }
    g_portal.loop_started = true;

    pthread_mutex_lock(&g_portal.loop_ready_mu);
    while (!g_portal.loop_ready && !g_portal.loop_failed) {
        pthread_cond_wait(&g_portal.loop_ready_cv, &g_portal.loop_ready_mu);
    }
    bool ok = g_portal.loop_ready && (g_portal.conn != NULL);
    pthread_mutex_unlock(&g_portal.loop_ready_mu);
    return ok;
}

static void build_expected_request_path(GDBusConnection *conn, const char *token,
                                        char *out, size_t cap) {
    out[0] = '\0';
    const char *uniq = g_dbus_connection_get_unique_name(conn);
    if (!uniq || !uniq[0]) return;
    if (uniq[0] == ':') uniq++;

    char sender[128];
    size_t j = 0;
    for (size_t i = 0; uniq[i] && j + 1 < sizeof(sender); ++i) {
        sender[j++] = (uniq[i] == '.') ? '_' : uniq[i];
    }
    sender[j] = '\0';
    snprintf(out, cap, "/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    char            expected_path[256];
    char            actual_path[256];
    bool            done;
    uint32_t        response_code;
    GVariant       *results;
} portal_req_wait_t;

static void on_portal_request_response(GDBusConnection *connection,
                                       const gchar *sender_name,
                                       const gchar *object_path,
                                       const gchar *interface_name,
                                       const gchar *signal_name,
                                       GVariant *parameters,
                                       gpointer user_data) {
    (void)connection; (void)sender_name; (void)interface_name; (void)signal_name;
    portal_req_wait_t *w = (portal_req_wait_t *)user_data;
    if (!w || !object_path || !parameters) return;

    pthread_mutex_lock(&w->mu);
    bool match = (w->expected_path[0] && strcmp(object_path, w->expected_path) == 0) ||
                 (w->actual_path[0] && strcmp(object_path, w->actual_path) == 0);
    if (match && !w->done) {
        guint32 code = 2;
        GVariant *res = NULL;
        g_variant_get(parameters, "(u@a{sv})", &code, &res);
        w->response_code = code;
        w->results = res; /* already holds ref from @a{sv} */
        w->done = true;
        pthread_cond_broadcast(&w->cv);
    }
    pthread_mutex_unlock(&w->mu);
}

static bool portal_call_request(GDBusConnection *conn,
                                const char *iface,
                                const char *method,
                                GVariant *params, /* floating ref consumed */
                                const char *handle_token,
                                int timeout_sec,
                                uint32_t *out_code,
                                GVariant **out_results) {
    if (out_code) *out_code = 2;
    if (out_results) *out_results = NULL;

    portal_req_wait_t wait;
    memset(&wait, 0, sizeof(wait));
    pthread_mutex_init(&wait.mu, NULL);
    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&wait.cv, &cattr);
    pthread_condattr_destroy(&cattr);

    build_expected_request_path(conn, handle_token,
                                wait.expected_path, sizeof(wait.expected_path));

    guint sub_id = g_dbus_connection_signal_subscribe(
        conn,
        TR_PORTAL_BUS_NAME,
        TR_PORTAL_IFACE_REQ,
        "Response",
        NULL, /* match path inside callback to handle both expected & actual */
        NULL,
        G_DBUS_SIGNAL_FLAGS_NONE,
        on_portal_request_response,
        &wait,
        NULL);

    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_sync(
        conn,
        TR_PORTAL_BUS_NAME,
        TR_PORTAL_OBJ_PATH,
        iface,
        method,
        params,
        G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE,
        10000,
        NULL,
        &err);

    if (!ret) {
        if (err) {
            fprintf(stderr, "[portal] %s.%s failed: %s\n", iface, method, err->message);
            g_error_free(err);
        }
        g_dbus_connection_signal_unsubscribe(conn, sub_id);
        pthread_mutex_lock(&wait.mu);
        if (wait.results) g_variant_unref(wait.results);
        pthread_mutex_unlock(&wait.mu);
        pthread_cond_destroy(&wait.cv);
        pthread_mutex_destroy(&wait.mu);
        return false;
    }

    const char *req_handle = NULL;
    g_variant_get(ret, "(&o)", &req_handle);
    pthread_mutex_lock(&wait.mu);
    if (req_handle && req_handle[0]) {
        snprintf(wait.actual_path, sizeof(wait.actual_path), "%s", req_handle);
    }
    pthread_mutex_unlock(&wait.mu);
    g_variant_unref(ret);

    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += (timeout_sec > 0 ? timeout_sec : 15);

    pthread_mutex_lock(&wait.mu);
    while (!wait.done) {
        if (pthread_cond_timedwait(&wait.cv, &wait.mu, &deadline) == ETIMEDOUT) {
            break;
        }
    }
    bool got = wait.done;
    uint32_t code = wait.response_code;
    GVariant *res = wait.results;
    wait.results = NULL;
    pthread_mutex_unlock(&wait.mu);

    g_dbus_connection_signal_unsubscribe(conn, sub_id);
    pthread_cond_destroy(&wait.cv);
    pthread_mutex_destroy(&wait.mu);

    if (!got) {
        if (res) g_variant_unref(res);
        fprintf(stderr, "[portal] %s.%s timed out waiting for Response\n", iface, method);
        return false;
    }
    if (out_code) *out_code = code;
    if (out_results) {
        *out_results = res;
    } else if (res) {
        g_variant_unref(res);
    }
    return code == 0;
}

static void next_token(const char *prefix, char *out, size_t cap) {
    unsigned seq = atomic_fetch_add(&g_req_seq, 1U);
    snprintf(out, cap, "%s_%u_%u", prefix, (unsigned)getpid(), seq);
}

static void on_portal_session_closed(GDBusConnection *connection,
                                     const gchar *sender_name,
                                     const gchar *object_path,
                                     const gchar *interface_name,
                                     const gchar *signal_name,
                                     GVariant *parameters,
                                     gpointer user_data) {
    (void)connection; (void)sender_name; (void)interface_name;
    (void)signal_name; (void)parameters; (void)user_data;

    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.session_open && object_path &&
        strcmp(object_path, g_portal.session_handle) == 0) {
        fprintf(stderr, "[portal] session closed by compositor (%s)\n", object_path);
        g_portal.session_open = false;
        tr_portal_close_session_locked();
    }
    pthread_mutex_unlock(&g_portal.mu);
}

static int open_pipewire_remote_fd(GDBusConnection *conn, const char *session_handle) {
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));

    GUnixFDList *fd_list = NULL;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_with_unix_fd_list_sync(
        conn,
        TR_PORTAL_BUS_NAME,
        TR_PORTAL_OBJ_PATH,
        TR_PORTAL_IFACE_SC,
        "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", session_handle, &opts),
        G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE,
        5000,
        NULL,
        &fd_list,
        NULL,
        &err);

    if (!ret) {
        if (err) {
            fprintf(stderr, "[portal] OpenPipeWireRemote failed: %s\n", err->message);
            g_error_free(err);
        }
        if (fd_list) g_object_unref(fd_list);
        return -1;
    }

    gint32 handle_idx = -1;
    g_variant_get(ret, "(h)", &handle_idx);
    g_variant_unref(ret);

    int pw_fd = -1;
    if (fd_list && handle_idx >= 0) {
        pw_fd = g_unix_fd_list_get(fd_list, handle_idx, &err);
        if (pw_fd < 0 && err) {
            fprintf(stderr, "[portal] fd_list_get failed: %s\n", err->message);
            g_error_free(err);
        }
    }
    if (fd_list) g_object_unref(fd_list);
    if (pw_fd >= 0) {
        int flags = fcntl(pw_fd, F_GETFD, 0);
        if (flags >= 0) (void)fcntl(pw_fd, F_SETFD, flags | FD_CLOEXEC);
    }
    return pw_fd;
}

static size_t parse_portal_streams(GVariant *results, tr_portal_stream_t *out, size_t max_out) {
    if (!results || !out || max_out == 0) return 0;
    GVariant *streams_v = g_variant_lookup_value(results, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    if (!streams_v) return 0;

    size_t count = 0;
    GVariantIter iter;
    g_variant_iter_init(&iter, streams_v);
    guint32 node_id = 0;
    GVariant *sprops = NULL;
    while (count < max_out && g_variant_iter_next(&iter, "(u@a{sv})", &node_id, &sprops)) {
        tr_portal_stream_t *st = &out[count];
        memset(st, 0, sizeof(*st));
        st->pw_node_id = node_id;
        st->source_type = 1; /* default MONITOR */

        guint32 stype = 0;
        if (g_variant_lookup(sprops, "source_type", "u", &stype) && stype > 0) {
            st->source_type = stype;
        }
        const char *sid = NULL;
        if (g_variant_lookup(sprops, "id", "&s", &sid) && sid) {
            snprintf(st->id, sizeof(st->id), "%s", sid);
        }
        const char *mid = NULL;
        if (g_variant_lookup(sprops, "mapping_id", "&s", &mid) && mid) {
            snprintf(st->mapping_id, sizeof(st->mapping_id), "%s", mid);
        }
        GVariant *pos_v = g_variant_lookup_value(sprops, "position", G_VARIANT_TYPE("(ii)"));
        if (pos_v) {
            gint32 px = 0, py = 0;
            g_variant_get(pos_v, "(ii)", &px, &py);
            st->x = px;
            st->y = py;
            st->has_pos = true;
            g_variant_unref(pos_v);
        }
        GVariant *sz_v = g_variant_lookup_value(sprops, "size", G_VARIANT_TYPE("(ii)"));
        if (sz_v) {
            gint32 sw = 0, sh = 0;
            g_variant_get(sz_v, "(ii)", &sw, &sh);
            if (sw > 0 && sh > 0) {
                st->logical_w = sw;
                st->logical_h = sh;
                st->has_size = true;
            }
            g_variant_unref(sz_v);
        }

        g_variant_unref(sprops);
        if (node_id > 0) {
            count++;
        }
    }
    g_variant_unref(streams_v);
    return count;
}

void tr_portal_close_session_locked(void) {
    tr_portal_input_teardown_locked();
    tr_portal_clipboard_unsubscribe_locked();

    if (g_portal.conn && g_portal.sub_closed_id != 0) {
        g_dbus_connection_signal_unsubscribe(g_portal.conn, g_portal.sub_closed_id);
        g_portal.sub_closed_id = 0;
    }

    if (g_portal.pw_remote_fd >= 0) {
        close(g_portal.pw_remote_fd);
        g_portal.pw_remote_fd = -1;
    }

    if (g_portal.conn && g_portal.session_handle[0]) {
        GError *err = NULL;
        GVariant *ret = g_dbus_connection_call_sync(
            g_portal.conn,
            TR_PORTAL_BUS_NAME,
            g_portal.session_handle,
            TR_PORTAL_IFACE_SESS,
            "Close",
            NULL,
            NULL,
            G_DBUS_CALL_FLAGS_NONE,
            1500,
            NULL,
            &err);
        if (ret) g_variant_unref(ret);
        if (err) g_error_free(err);
    }

    g_portal.session_open = false;
    g_portal.has_physical_source = false;
    g_portal.has_virtual_source = false;
    g_portal.session_handle[0] = '\0';
    g_portal.granted_devices = 0;
    g_portal.clipboard_enabled = false;
    g_portal.stream_count = 0;
    memset(g_portal.streams, 0, sizeof(g_portal.streams));
}

static bool portal_open_attempt_locked(bool want_virtual, const char *restore_token,
                                       bool *out_should_retry_without_token) {
    if (out_should_retry_without_token) *out_should_retry_without_token = false;
    GDBusConnection *conn = g_portal.conn;
    if (!conn) return false;

    /* 1. RemoteDesktop.CreateSession */
    char req_tok[64];
    char sess_tok[64];
    next_token("tr_cs", req_tok, sizeof(req_tok));
    next_token("tr_sess", sess_tok, sizeof(sess_tok));

    GVariantBuilder cs_opts;
    g_variant_builder_init(&cs_opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&cs_opts, "{sv}", "handle_token", g_variant_new_string(req_tok));
    g_variant_builder_add(&cs_opts, "{sv}", "session_handle_token", g_variant_new_string(sess_tok));

    GVariant *cs_res = NULL;
    uint32_t code = 2;
    if (!portal_call_request(conn, TR_PORTAL_IFACE_RD, "CreateSession",
                             g_variant_new("(a{sv})", &cs_opts),
                             req_tok, 10, &code, &cs_res) || !cs_res) {
        if (cs_res) g_variant_unref(cs_res);
        return false;
    }

    const char *sh = NULL;
    if (!g_variant_lookup(cs_res, "session_handle", "&s", &sh) || !sh || !sh[0]) {
        /* Some portal frontends encode session_handle as 'o' instead of 's' */
        if (!g_variant_lookup(cs_res, "session_handle", "&o", &sh) || !sh || !sh[0]) {
            g_variant_unref(cs_res);
            return false;
        }
    }
    snprintf(g_portal.session_handle, sizeof(g_portal.session_handle), "%s", sh);
    g_variant_unref(cs_res);

    g_portal.sub_closed_id = g_dbus_connection_signal_subscribe(
        conn,
        TR_PORTAL_BUS_NAME,
        TR_PORTAL_IFACE_SESS,
        "Closed",
        g_portal.session_handle,
        NULL,
        G_DBUS_SIGNAL_FLAGS_NONE,
        on_portal_session_closed,
        NULL,
        NULL);

    /* 2. RemoteDesktop.SelectDevices (with persist_mode=2 & separate physical/virtual restore_token) */
    next_token("tr_sd", req_tok, sizeof(req_tok));
    GVariantBuilder sd_opts;
    g_variant_builder_init(&sd_opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&sd_opts, "{sv}", "handle_token", g_variant_new_string(req_tok));
    g_variant_builder_add(&sd_opts, "{sv}", "types", g_variant_new_uint32(1U | 2U)); /* KEYBOARD | POINTER */
    g_variant_builder_add(&sd_opts, "{sv}", "persist_mode", g_variant_new_uint32(2U));
    if (restore_token && restore_token[0]) {
        g_variant_builder_add(&sd_opts, "{sv}", "restore_token",
                              g_variant_new_string(restore_token));
    }

    if (!portal_call_request(conn, TR_PORTAL_IFACE_RD, "SelectDevices",
                             g_variant_new("(oa{sv})", g_portal.session_handle, &sd_opts),
                             req_tok, 10, &code, NULL)) {
        tr_portal_close_session_locked();
        if (restore_token && restore_token[0] && out_should_retry_without_token) {
            *out_should_retry_without_token = true;
        }
        return false;
    }

    /* 3. ScreenCast.SelectSources: VIRTUAL (4) for headless display, MONITOR (1) for physical */
    uint32_t src_types = want_virtual ? 4U : 1U;

    next_token("tr_ss", req_tok, sizeof(req_tok));
    GVariantBuilder ss_opts;
    g_variant_builder_init(&ss_opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&ss_opts, "{sv}", "handle_token", g_variant_new_string(req_tok));
    g_variant_builder_add(&ss_opts, "{sv}", "types", g_variant_new_uint32(src_types));
    g_variant_builder_add(&ss_opts, "{sv}", "multiple", g_variant_new_boolean(want_virtual ? FALSE : TRUE));
    /* Cursor Mode 4 = METADATA (clean video + SPA_META_Cursor for instant showCursor toggle) */
    g_variant_builder_add(&ss_opts, "{sv}", "cursor_mode", g_variant_new_uint32(4U));

    if (!portal_call_request(conn, TR_PORTAL_IFACE_SC, "SelectSources",
                             g_variant_new("(oa{sv})", g_portal.session_handle, &ss_opts),
                             req_tok, 10, &code, NULL)) {
        tr_portal_close_session_locked();
        return false;
    }

    /* 4. Clipboard.RequestClipboard (optional void synchronous call, non-fatal if unsupported) */
    tr_portal_clipboard_subscribe_locked();
    {
        GVariantBuilder cb_opts;
        g_variant_builder_init(&cb_opts, G_VARIANT_TYPE("a{sv}"));
        GError *cb_err = NULL;
        GVariant *cb_ret = g_dbus_connection_call_sync(
            conn,
            TR_PORTAL_BUS_NAME,
            TR_PORTAL_OBJ_PATH,
            TR_PORTAL_IFACE_CLIP,
            "RequestClipboard",
            g_variant_new("(oa{sv})", g_portal.session_handle, &cb_opts),
            NULL,
            G_DBUS_CALL_FLAGS_NONE,
            2000,
            NULL,
            &cb_err);
        if (cb_ret) g_variant_unref(cb_ret);
        if (cb_err) g_error_free(cb_err);
    }

    /* 5. RemoteDesktop.Start */
    if (!restore_token || !restore_token[0]) {
        tr_omarchy_notify("TailRemote permission required",
                          want_virtual
                              ? "Approve Virtual Screen & Remote Control in the desktop prompt."
                              : "Approve Screen Share & Remote Control in the desktop prompt.");
    }

    next_token("tr_st", req_tok, sizeof(req_tok));
    GVariantBuilder st_opts;
    g_variant_builder_init(&st_opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&st_opts, "{sv}", "handle_token", g_variant_new_string(req_tok));

    GVariant *st_res = NULL;
    if (!portal_call_request(conn, TR_PORTAL_IFACE_RD, "Start",
                             g_variant_new("(osa{sv})", g_portal.session_handle, "", &st_opts),
                             req_tok, 90, &code, &st_res) || !st_res) {
        if (st_res) g_variant_unref(st_res);
        tr_portal_close_session_locked();
        if (restore_token && restore_token[0] && code != 1U && out_should_retry_without_token) {
            *out_should_retry_without_token = true;
        }
        return false;
    }

    guint32 devs = 0;
    g_variant_lookup(st_res, "devices", "u", &devs);
    g_portal.granted_devices = devs;

    gboolean clip_ok = FALSE;
    g_variant_lookup(st_res, "clipboard_enabled", "b", &clip_ok);
    g_portal.clipboard_enabled = (clip_ok != FALSE);

    const char *new_token = NULL;
    if (g_variant_lookup(st_res, "restore_token", "&s", &new_token) &&
        new_token && new_token[0]) {
        if (want_virtual) {
            (void)tr_settings_save_portal_virtual_token(new_token);
        } else {
            (void)tr_settings_save_portal_token(new_token);
        }
    }

    g_portal.stream_count = parse_portal_streams(st_res, g_portal.streams, TR_PORTAL_MAX_STREAMS);
    g_variant_unref(st_res);

    if (g_portal.stream_count == 0) {
        fprintf(stderr, "[portal] Start succeeded but returned 0 ScreenCast streams\n");
        tr_portal_close_session_locked();
        if (restore_token && restore_token[0] && out_should_retry_without_token) {
            *out_should_retry_without_token = true;
        }
        return false;
    }

    g_portal.pw_remote_fd = open_pipewire_remote_fd(conn, g_portal.session_handle);
    if (g_portal.pw_remote_fd < 0) {
        tr_portal_close_session_locked();
        return false;
    }

    g_portal.session_open = true;
    g_portal.has_physical_source = !want_virtual;
    g_portal.has_virtual_source = want_virtual;
    for (size_t i = 0; i < g_portal.stream_count; ++i) {
        if (g_portal.streams[i].source_type == 4U) {
            g_portal.has_virtual_source = true;
            if (g_portal.vdisp_active) {
                g_portal.streams[i].pixel_w = g_portal.vdisp.width;
                g_portal.streams[i].pixel_h = g_portal.vdisp.height;
                g_portal.streams[i].refresh_hz = g_portal.vdisp.refresh_hz;
                float sc = g_portal.vdisp.scale > 0.1f ? g_portal.vdisp.scale : 1.0f;
                g_portal.streams[i].logical_w = (int32_t)lroundf((float)g_portal.vdisp.width / sc);
                g_portal.streams[i].logical_h = (int32_t)lroundf((float)g_portal.vdisp.height / sc);
                g_portal.streams[i].has_size = true;
            }
        } else if (g_portal.streams[i].source_type == 1U ||
                   g_portal.streams[i].source_type == 0U) {
            g_portal.has_physical_source = true;
        }
    }

    /* 6. Set up libei (ConnectToEIS) input channel */
    tr_portal_input_setup_locked();

    return true;
}

bool tr_portal_open_session_locked(bool want_virtual) {
    if (g_portal.session_open) {
        if ((want_virtual && g_portal.has_virtual_source) ||
            (!want_virtual && g_portal.has_physical_source)) {
            return true;
        }
        /* Switch between physical and virtual ScreenCast session */
        tr_portal_close_session_locked();
    }

    if (!tr_portal_ensure_bus_loop_locked()) {
        return false;
    }

    char saved_tok[256] = {0};
    if (want_virtual) {
        (void)tr_settings_load_portal_virtual_token(saved_tok, sizeof(saved_tok));
    } else {
        (void)tr_settings_load_portal_token(saved_tok, sizeof(saved_tok));
    }

    bool retry_plain = false;
    if (portal_open_attempt_locked(want_virtual, saved_tok[0] ? saved_tok : NULL, &retry_plain)) {
        return true;
    }

    if (saved_tok[0] && retry_plain) {
        fprintf(stderr, "[portal] saved %s restore_token rejected; clearing and prompting once\n",
                want_virtual ? "virtual" : "physical");
        if (want_virtual) {
            (void)tr_settings_save_portal_virtual_token("");
        } else {
            (void)tr_settings_save_portal_token("");
        }
        return portal_open_attempt_locked(want_virtual, NULL, NULL);
    }
    return false;
}

bool tr_portal_match_stream_locked(const char *display_id,
                                   const tr_display_t *phys_list, int phys_count,
                                   tr_portal_stream_t *out) {
    if (!g_portal.session_open || g_portal.stream_count == 0 || !out) {
        return false;
    }

    bool want_virt = display_id &&
                     (strcmp(display_id, "TAILREMOTE") == 0 ||
                      strcmp(display_id, "virtual") == 0);

    if (want_virt && g_portal.vdisp_active) {
        for (size_t i = 0; i < g_portal.stream_count; ++i) {
            if (g_portal.streams[i].source_type == 4U) {
                *out = g_portal.streams[i];
                out->pixel_w = g_portal.vdisp.width;
                out->pixel_h = g_portal.vdisp.height;
                out->refresh_hz = g_portal.vdisp.refresh_hz;
                if (out->logical_w <= 0 || out->logical_h <= 0) {
                    float sc = g_portal.vdisp.scale > 0.1f ? g_portal.vdisp.scale : 1.0f;
                    out->logical_w = (int32_t)lroundf((float)g_portal.vdisp.width / sc);
                    out->logical_h = (int32_t)lroundf((float)g_portal.vdisp.height / sc);
                    out->has_size = true;
                }
                return true;
            }
        }
        /* Fallback to last stream when virtual session was opened */
        *out = g_portal.streams[g_portal.stream_count - 1];
        out->pixel_w = g_portal.vdisp.width;
        out->pixel_h = g_portal.vdisp.height;
        out->refresh_hz = g_portal.vdisp.refresh_hz;
        return true;
    }

    /* Match physical monitor */
    const tr_display_t *target_disp = NULL;
    int target_idx = 0;
    for (int i = 0; i < phys_count; ++i) {
        if (phys_list[i].headless) continue;
        if (display_id && display_id[0]) {
            if (strcmp(phys_list[i].id, display_id) == 0) {
                target_disp = &phys_list[i];
                target_idx = i;
                break;
            }
        } else if (phys_list[i].primary || !target_disp) {
            target_disp = &phys_list[i];
            target_idx = i;
            if (phys_list[i].primary) break;
        }
    }

    const tr_portal_stream_t *picked = NULL;
    if (target_disp) {
        float sc = target_disp->scale > 0.1f ? target_disp->scale : 1.0f;
        int32_t lw = (int32_t)lroundf((float)target_disp->width / sc);
        int32_t lh = (int32_t)lroundf((float)target_disp->height / sc);

        /* 1. Exact ID or exact logical position match */
        for (size_t i = 0; i < g_portal.stream_count; ++i) {
            const tr_portal_stream_t *st = &g_portal.streams[i];
            if (st->source_type == 4U) continue;
            if ((st->id[0] && strcmp(st->id, target_disp->id) == 0) ||
                (st->has_pos && st->x == target_disp->x && st->y == target_disp->y)) {
                picked = st;
                break;
            }
        }
        /* 2. Logical size match */
        if (!picked) {
            for (size_t i = 0; i < g_portal.stream_count; ++i) {
                const tr_portal_stream_t *st = &g_portal.streams[i];
                if (st->source_type == 4U) continue;
                if (st->has_size && st->logical_w == lw && st->logical_h == lh) {
                    picked = st;
                    break;
                }
            }
        }
    }

    if (!picked) {
        if ((size_t)target_idx < g_portal.stream_count) {
            picked = &g_portal.streams[target_idx];
        } else {
            picked = &g_portal.streams[0];
        }
    }

    *out = *picked;
    if (target_disp) {
        out->pixel_w = target_disp->width;
        out->pixel_h = target_disp->height;
        out->refresh_hz = target_disp->refresh_hz;
        if (!out->has_pos) {
            out->x = target_disp->x;
            out->y = target_disp->y;
            out->has_pos = true;
        }
        if (!out->has_size) {
            float sc = target_disp->scale > 0.1f ? target_disp->scale : 1.0f;
            out->logical_w = (int32_t)lroundf((float)target_disp->width / sc);
            out->logical_h = (int32_t)lroundf((float)target_disp->height / sc);
            out->has_size = true;
        }
    }
    return true;
}

int tr_portal_acquire_stream(const char *display_id, tr_portal_stream_t *stream_out) {
    if (!stream_out) return -1;
    memset(stream_out, 0, sizeof(*stream_out));

    tr_display_t phys[16];
    int phys_n = tr_portal_list_displays(phys, 16);
    if (phys_n < 0) phys_n = 0;

    bool want_virt = display_id &&
                     (strcmp(display_id, "TAILREMOTE") == 0 ||
                      strcmp(display_id, "virtual") == 0);
    if (!want_virt && (!display_id || !display_id[0])) {
        /* If no display_id was specified and no physical monitors exist, use active virtual display */
        int real_phys = 0;
        for (int i = 0; i < phys_n; ++i) {
            if (!phys[i].headless) real_phys++;
        }
        if (real_phys == 0 && tr_portal_has_headless(NULL)) {
            want_virt = true;
            display_id = "TAILREMOTE";
        }
    }

    pthread_mutex_lock(&g_portal.mu);
    if (!tr_portal_open_session_locked(want_virt)) {
        pthread_mutex_unlock(&g_portal.mu);
        return -1;
    }

    if (!tr_portal_match_stream_locked(display_id, phys, phys_n, stream_out) ||
        g_portal.pw_remote_fd < 0) {
        pthread_mutex_unlock(&g_portal.mu);
        return -1;
    }

    int dup_fd = fcntl(g_portal.pw_remote_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd >= 0) {
        g_portal.ref_count++;
    }
    pthread_mutex_unlock(&g_portal.mu);
    return dup_fd;
}

void tr_portal_release_session(void) {
    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.ref_count > 0) {
        g_portal.ref_count--;
    }
    if (g_portal.ref_count == 0 && !g_portal.vdisp_active && g_portal.session_open) {
        tr_portal_close_session_locked();
    }
    pthread_mutex_unlock(&g_portal.mu);
}

int tr_portal_ensure_headless(int width, int height, int fps, float scale,
                              char *out_name, size_t out_cap) {
    if (!tr_portal_is_available()) {
        return -1;
    }
    if (width <= 0) width = 1920;
    if (height <= 0) height = 1080;
    if (fps <= 0) fps = 60;
    if (scale <= 0.1f) scale = 1.0f;

    pthread_mutex_lock(&g_portal.mu);
    memset(&g_portal.vdisp, 0, sizeof(g_portal.vdisp));
    snprintf(g_portal.vdisp.id, sizeof(g_portal.vdisp.id), "%s", "TAILREMOTE");
    snprintf(g_portal.vdisp.name, sizeof(g_portal.vdisp.name), "%s", "TailRemote Virtual Display");
    g_portal.vdisp.width = width;
    g_portal.vdisp.height = height;
    g_portal.vdisp.refresh_hz = fps;
    g_portal.vdisp.scale = scale;
    g_portal.vdisp.headless = true;
    g_portal.vdisp_active = true;

    /* Update any active virtual ScreenCast stream geometry so libei input & PipeWire resize match */
    if (g_portal.session_open && g_portal.has_virtual_source) {
        int32_t lw = (int32_t)lroundf((float)width / scale);
        int32_t lh = (int32_t)lroundf((float)height / scale);
        for (size_t i = 0; i < g_portal.stream_count; ++i) {
            if (g_portal.streams[i].source_type == 4U || i == g_portal.stream_count - 1) {
                g_portal.streams[i].pixel_w = width;
                g_portal.streams[i].pixel_h = height;
                g_portal.streams[i].refresh_hz = fps;
                g_portal.streams[i].logical_w = lw;
                g_portal.streams[i].logical_h = lh;
                g_portal.streams[i].has_size = true;
            }
        }
    }
    pthread_mutex_unlock(&g_portal.mu);

    if (out_name && out_cap > 0) {
        snprintf(out_name, out_cap, "%s", "TAILREMOTE");
    }
    return 0;
}

int tr_portal_remove_headless(const char *name) {
    if (name && name[0] &&
        strcmp(name, "TAILREMOTE") != 0 &&
        strcmp(name, "virtual") != 0) {
        return -1;
    }
    pthread_mutex_lock(&g_portal.mu);
    if (!g_portal.vdisp_active) {
        pthread_mutex_unlock(&g_portal.mu);
        return -1;
    }
    g_portal.vdisp_active = false;
    memset(&g_portal.vdisp, 0, sizeof(g_portal.vdisp));
    if (g_portal.ref_count == 0 && g_portal.session_open) {
        tr_portal_close_session_locked();
    }
    pthread_mutex_unlock(&g_portal.mu);
    return 0;
}

bool tr_portal_has_headless(tr_display_t *out_disp) {
    bool active = false;
    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.vdisp_active) {
        active = true;
        if (out_disp) *out_disp = g_portal.vdisp;
    }
    pthread_mutex_unlock(&g_portal.mu);
    return active;
}

#else /* !TAILREMOTE_HAS_PORTAL */

int tr_portal_acquire_stream(const char *display_id, tr_portal_stream_t *stream_out) {
    (void)display_id; (void)stream_out;
    return -1;
}

void tr_portal_release_session(void) {}

int tr_portal_ensure_headless(int width, int height, int fps, float scale,
                              char *out_name, size_t out_cap) {
    (void)width; (void)height; (void)fps; (void)scale; (void)out_name; (void)out_cap;
    return -1;
}

int tr_portal_remove_headless(const char *name) {
    (void)name;
    return -1;
}

bool tr_portal_has_headless(tr_display_t *out_disp) {
    (void)out_disp;
    return false;
}

#endif /* TAILREMOTE_HAS_PORTAL */
