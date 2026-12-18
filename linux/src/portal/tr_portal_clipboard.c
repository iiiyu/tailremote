#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_portal_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_PORTAL

static int64_t clip_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static bool write_all_with_timeout(int fd, const uint8_t *data, size_t len, int timeout_ms) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int64_t deadline = clip_mono_ms() + timeout_ms;
    size_t off = 0;
    while (off < len) {
        int64_t rem = deadline - clip_mono_ms();
        if (rem <= 0) return false;
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) return false;
        if (pfd.revents & POLLOUT) {
            ssize_t w = write(fd, data + off, len - off);
            if (w > 0) {
                off += (size_t)w;
            } else if (w < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                return false;
            }
        } else if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return false;
        }
    }
    return true;
}

static int read_all_with_timeout(int fd, size_t max_bytes, int timeout_ms,
                                 uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    size_t cap = 4096;
    size_t len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return -1;

    int64_t deadline = clip_mono_ms() + timeout_ms;
    for (;;) {
        int64_t rem = deadline - clip_mono_ms();
        if (rem <= 0) {
            free(buf);
            return -1;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return -1;
        }
        if (pr == 0) {
            free(buf);
            return -1;
        }
        if (pfd.revents & (POLLIN | POLLHUP)) {
            if (len + 4096U > cap) {
                if (cap >= max_bytes) {
                    free(buf);
                    return -1;
                }
                size_t ncap = cap * 2U;
                if (ncap > max_bytes) ncap = max_bytes;
                uint8_t *nb = (uint8_t *)realloc(buf, ncap);
                if (!nb) {
                    free(buf);
                    return -1;
                }
                buf = nb;
                cap = ncap;
            }
            ssize_t r = read(fd, buf + len, cap - len);
            if (r > 0) {
                len += (size_t)r;
            } else if (r == 0) {
                break;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                free(buf);
                return -1;
            } else if (pfd.revents & POLLHUP) {
                break;
            }
        } else if (pfd.revents & (POLLERR | POLLNVAL)) {
            free(buf);
            return -1;
        }
    }

    *out_buf = buf;
    *out_len = len;
    return 0;
}

static void on_clip_owner_changed(GDBusConnection *connection,
                                  const gchar *sender_name,
                                  const gchar *object_path,
                                  const gchar *interface_name,
                                  const gchar *signal_name,
                                  GVariant *parameters,
                                  gpointer user_data) {
    (void)connection; (void)sender_name; (void)object_path;
    (void)interface_name; (void)signal_name; (void)user_data;
    if (!parameters) return;

    const char *sess_path = NULL;
    GVariant *opts = NULL;
    g_variant_get(parameters, "(&o@a{sv})", &sess_path, &opts);
    if (!opts) return;

    pthread_mutex_lock(&g_portal.clip_mu);
    gboolean is_self = FALSE;
    if (g_variant_lookup(opts, "session_is_owner", "b", &is_self)) {
        g_portal.clip_self_owner = (is_self != FALSE);
    } else {
        g_portal.clip_self_owner = false;
    }

    g_portal.clip_peer_mime_count = 0;
    GVariant *mimes_v = g_variant_lookup_value(opts, "mime_types", NULL);
    if (mimes_v) {
        GVariant *arr = mimes_v;
        GVariant *unwrapped = NULL;
        if (g_variant_is_of_type(mimes_v, G_VARIANT_TYPE("(as)"))) {
            unwrapped = g_variant_get_child_value(mimes_v, 0);
            arr = unwrapped;
        }
        if (g_variant_is_of_type(arr, G_VARIANT_TYPE("as"))) {
            GVariantIter iter;
            g_variant_iter_init(&iter, arr);
            const char *m = NULL;
            while (g_portal.clip_peer_mime_count < TR_PORTAL_MAX_CLIP_MIMES &&
                   g_variant_iter_next(&iter, "&s", &m)) {
                if (m && m[0]) {
                    snprintf(g_portal.clip_peer_mimes[g_portal.clip_peer_mime_count++],
                             sizeof(g_portal.clip_peer_mimes[0]), "%s", m);
                }
            }
        }
        if (unwrapped) g_variant_unref(unwrapped);
        g_variant_unref(mimes_v);
    }
    pthread_mutex_unlock(&g_portal.clip_mu);
    g_variant_unref(opts);
}

static void on_clip_selection_transfer(GDBusConnection *connection,
                                       const gchar *sender_name,
                                       const gchar *object_path,
                                       const gchar *interface_name,
                                       const gchar *signal_name,
                                       GVariant *parameters,
                                       gpointer user_data) {
    (void)sender_name; (void)object_path; (void)interface_name;
    (void)signal_name; (void)user_data;
    if (!connection || !parameters) return;

    const char *sess_path = NULL;
    const char *mime_type = NULL;
    guint32 serial = 0;
    g_variant_get(parameters, "(&o&su)", &sess_path, &mime_type, &serial);
    if (!sess_path || !sess_path[0]) return;

    uint8_t *copy_data = NULL;
    size_t copy_len = 0;
    pthread_mutex_lock(&g_portal.clip_mu);
    if (g_portal.clip_out_data && g_portal.clip_out_len > 0) {
        if (mime_type && strcmp(mime_type, "x-special/gnome-copied-files") == 0 &&
            strcmp(g_portal.clip_out_mime, "text/uri-list") == 0) {
            /* Nautilus expects "copy\nfile:///a\nfile:///b" without CRs or trailing newline */
            copy_data = (uint8_t *)malloc(g_portal.clip_out_len + 8U);
            if (copy_data) {
                memcpy(copy_data, "copy\n", 5U);
                size_t w = 5U;
                for (size_t i = 0; i < g_portal.clip_out_len; ++i) {
                    uint8_t c = g_portal.clip_out_data[i];
                    if (c != '\r') copy_data[w++] = c;
                }
                while (w > 5U && copy_data[w - 1U] == '\n') w--;
                copy_len = w;
            }
        } else {
            copy_data = (uint8_t *)malloc(g_portal.clip_out_len);
            if (copy_data) {
                memcpy(copy_data, g_portal.clip_out_data, g_portal.clip_out_len);
                copy_len = g_portal.clip_out_len;
            }
        }
    }
    pthread_mutex_unlock(&g_portal.clip_mu);

    GUnixFDList *fd_list = NULL;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_with_unix_fd_list_sync(
        connection,
        TR_PORTAL_BUS_NAME,
        TR_PORTAL_OBJ_PATH,
        TR_PORTAL_IFACE_CLIP,
        "SelectionWrite",
        g_variant_new("(ou)", sess_path, serial),
        G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        NULL,
        &fd_list,
        NULL,
        &err);

    bool ok = false;
    if (ret) {
        gint32 idx = -1;
        g_variant_get(ret, "(h)", &idx);
        g_variant_unref(ret);
        if (fd_list && idx >= 0) {
            int wfd = g_unix_fd_list_get(fd_list, idx, NULL);
            if (wfd >= 0) {
                ok = (copy_len == 0) || write_all_with_timeout(wfd, copy_data, copy_len, 1500);
                close(wfd);
            }
        }
    } else if (err) {
        g_error_free(err);
    }
    if (fd_list) g_object_unref(fd_list);
    free(copy_data);

    GVariant *done_ret = g_dbus_connection_call_sync(
        connection,
        TR_PORTAL_BUS_NAME,
        TR_PORTAL_OBJ_PATH,
        TR_PORTAL_IFACE_CLIP,
        "SelectionWriteDone",
        g_variant_new("(oub)", sess_path, serial, ok ? TRUE : FALSE),
        NULL,
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        NULL,
        NULL);
    if (done_ret) g_variant_unref(done_ret);
}

void tr_portal_clipboard_subscribe_locked(void) {
    if (!g_portal.conn) return;
    if (g_portal.sub_clip_owner_id == 0) {
        g_portal.sub_clip_owner_id = g_dbus_connection_signal_subscribe(
            g_portal.conn,
            TR_PORTAL_BUS_NAME,
            TR_PORTAL_IFACE_CLIP,
            "SelectionOwnerChanged",
            TR_PORTAL_OBJ_PATH,
            NULL,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_clip_owner_changed,
            NULL,
            NULL);
    }
    if (g_portal.sub_clip_transfer_id == 0) {
        g_portal.sub_clip_transfer_id = g_dbus_connection_signal_subscribe(
            g_portal.conn,
            TR_PORTAL_BUS_NAME,
            TR_PORTAL_IFACE_CLIP,
            "SelectionTransfer",
            TR_PORTAL_OBJ_PATH,
            NULL,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_clip_selection_transfer,
            NULL,
            NULL);
    }
}

void tr_portal_clipboard_unsubscribe_locked(void) {
    if (g_portal.conn) {
        if (g_portal.sub_clip_owner_id != 0) {
            g_dbus_connection_signal_unsubscribe(g_portal.conn, g_portal.sub_clip_owner_id);
            g_portal.sub_clip_owner_id = 0;
        }
        if (g_portal.sub_clip_transfer_id != 0) {
            g_dbus_connection_signal_unsubscribe(g_portal.conn, g_portal.sub_clip_transfer_id);
            g_portal.sub_clip_transfer_id = 0;
        }
    }
    tr_portal_clipboard_reset();
}

void tr_portal_clipboard_reset(void) {
    pthread_mutex_lock(&g_portal.clip_mu);
    g_portal.clip_self_owner = false;
    g_portal.clip_peer_mime_count = 0;
    g_portal.clip_out_mime[0] = '\0';
    free(g_portal.clip_out_data);
    g_portal.clip_out_data = NULL;
    g_portal.clip_out_len = 0;
    pthread_mutex_unlock(&g_portal.clip_mu);
}

static bool peer_has_mime_locked(const char *want) {
    if (!want || !want[0]) return false;
    for (size_t i = 0; i < g_portal.clip_peer_mime_count; ++i) {
        if (strcmp(g_portal.clip_peer_mimes[i], want) == 0) {
            return true;
        }
    }
    return false;
}

int tr_portal_clipboard_read(char *mime_out, size_t mime_cap,
                             uint8_t **data_out, size_t *len_out) {
    if (!data_out || !len_out) return -1;
    *data_out = NULL;
    *len_out = 0;

    char sess[256] = {0};
    GDBusConnection *conn = NULL;
    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.session_open && g_portal.clipboard_enabled && g_portal.conn) {
        snprintf(sess, sizeof(sess), "%s", g_portal.session_handle);
        conn = g_portal.conn;
    }
    pthread_mutex_unlock(&g_portal.mu);
    if (!conn || !sess[0]) {
        return -1;
    }

    char chosen_mime[128] = {0};
    pthread_mutex_lock(&g_portal.clip_mu);
    if (g_portal.clip_self_owner && g_portal.clip_out_data) {
        uint8_t *dup_buf = (uint8_t *)malloc(g_portal.clip_out_len ? g_portal.clip_out_len : 1U);
        if (!dup_buf) {
            pthread_mutex_unlock(&g_portal.clip_mu);
            return -1;
        }
        if (g_portal.clip_out_len > 0) {
            memcpy(dup_buf, g_portal.clip_out_data, g_portal.clip_out_len);
        }
        *data_out = dup_buf;
        *len_out = g_portal.clip_out_len;
        if (mime_out && mime_cap > 0) {
            snprintf(mime_out, mime_cap, "%s",
                     g_portal.clip_out_mime[0] ? g_portal.clip_out_mime : "text/plain;charset=utf-8");
        }
        pthread_mutex_unlock(&g_portal.clip_mu);
        return 0;
    }

    if (mime_out && mime_cap > 0 && mime_out[0] && peer_has_mime_locked(mime_out)) {
        snprintf(chosen_mime, sizeof(chosen_mime), "%s", mime_out);
    } else if (peer_has_mime_locked("text/plain;charset=utf-8")) {
        snprintf(chosen_mime, sizeof(chosen_mime), "%s", "text/plain;charset=utf-8");
    } else if (peer_has_mime_locked("text/plain")) {
        snprintf(chosen_mime, sizeof(chosen_mime), "%s", "text/plain");
    } else if (peer_has_mime_locked("UTF8_STRING")) {
        snprintf(chosen_mime, sizeof(chosen_mime), "%s", "UTF8_STRING");
    } else if (peer_has_mime_locked("image/png")) {
        snprintf(chosen_mime, sizeof(chosen_mime), "%s", "image/png");
    } else if (g_portal.clip_peer_mime_count == 0) {
        /* Try UTF-8 text probe if initial SelectionOwnerChanged hasn't arrived yet */
        snprintf(chosen_mime, sizeof(chosen_mime), "%s", "text/plain;charset=utf-8");
    }
    pthread_mutex_unlock(&g_portal.clip_mu);

    if (!chosen_mime[0]) {
        return -1;
    }

    GUnixFDList *fd_list = NULL;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_with_unix_fd_list_sync(
        conn,
        TR_PORTAL_BUS_NAME,
        TR_PORTAL_OBJ_PATH,
        TR_PORTAL_IFACE_CLIP,
        "SelectionRead",
        g_variant_new("(os)", sess, chosen_mime),
        G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        NULL,
        &fd_list,
        NULL,
        &err);

    if (!ret) {
        if (err) g_error_free(err);
        if (fd_list) g_object_unref(fd_list);
        return -1;
    }

    gint32 idx = -1;
    g_variant_get(ret, "(h)", &idx);
    g_variant_unref(ret);

    int rfd = -1;
    if (fd_list && idx >= 0) {
        rfd = g_unix_fd_list_get(fd_list, idx, NULL);
    }
    if (fd_list) g_object_unref(fd_list);
    if (rfd < 0) {
        return -1;
    }

    int rc = read_all_with_timeout(rfd, TR_PORTAL_CLIP_MAX_BYTES, 1500, data_out, len_out);
    close(rfd);

    if (rc == 0 && mime_out && mime_cap > 0) {
        if (strcmp(chosen_mime, "UTF8_STRING") == 0 || strcmp(chosen_mime, "text/plain") == 0) {
            snprintf(mime_out, mime_cap, "%s", "text/plain;charset=utf-8");
        } else {
            snprintf(mime_out, mime_cap, "%s", chosen_mime);
        }
    }
    return rc;
}

int tr_portal_clipboard_write(const char *mime, const uint8_t *data, size_t len) {
    if ((!data && len > 0) || len > TR_PORTAL_CLIP_MAX_BYTES) {
        return -1;
    }

    char sess[256] = {0};
    GDBusConnection *conn = NULL;
    pthread_mutex_lock(&g_portal.mu);
    if (g_portal.session_open && g_portal.clipboard_enabled && g_portal.conn) {
        snprintf(sess, sizeof(sess), "%s", g_portal.session_handle);
        conn = g_portal.conn;
    }
    pthread_mutex_unlock(&g_portal.mu);
    if (!conn || !sess[0]) {
        return -1;
    }

    const char *eff_mime = (mime && mime[0]) ? mime : "text/plain;charset=utf-8";
    uint8_t *copy = (uint8_t *)malloc(len ? len : 1U);
    if (!copy) return -1;
    if (len > 0) memcpy(copy, data, len);

    pthread_mutex_lock(&g_portal.clip_mu);
    free(g_portal.clip_out_data);
    g_portal.clip_out_data = copy;
    g_portal.clip_out_len = len;
    snprintf(g_portal.clip_out_mime, sizeof(g_portal.clip_out_mime), "%s", eff_mime);
    g_portal.clip_self_owner = true;
    pthread_mutex_unlock(&g_portal.clip_mu);

    const char *mimes_text[] = {
        "text/plain;charset=utf-8",
        "text/plain",
        "UTF8_STRING",
        "STRING",
        NULL
    };
    const char *mimes_uri[] = {
        "text/uri-list",
        "x-special/gnome-copied-files",
        NULL
    };
    const char *mimes_single[] = {
        eff_mime,
        NULL
    };

    const char *const *adv_mimes = mimes_single;
    if (strcmp(eff_mime, "text/plain;charset=utf-8") == 0 ||
        strcmp(eff_mime, "text/plain") == 0) {
        adv_mimes = mimes_text;
    } else if (strcmp(eff_mime, "text/uri-list") == 0) {
        /* Advertise both text/uri-list and x-special/gnome-copied-files for Nautilus Ctrl+V */
        adv_mimes = mimes_uri;
    }

    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "mime_types",
                          g_variant_new_strv((const gchar *const *)adv_mimes, -1));

    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_sync(
        conn,
        TR_PORTAL_BUS_NAME,
        TR_PORTAL_OBJ_PATH,
        TR_PORTAL_IFACE_CLIP,
        "SetSelection",
        g_variant_new("(oa{sv})", sess, &opts),
        NULL,
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        NULL,
        &err);
    if (!ret) {
        if (err) g_error_free(err);
        return -1;
    }
    g_variant_unref(ret);
    return 0;
}

#else /* !TAILREMOTE_HAS_PORTAL */

int tr_portal_clipboard_read(char *mime_out, size_t mime_cap,
                             uint8_t **data_out, size_t *len_out) {
    (void)mime_out; (void)mime_cap; (void)data_out; (void)len_out;
    return -1;
}

int tr_portal_clipboard_write(const char *mime, const uint8_t *data, size_t len) {
    (void)mime; (void)data; (void)len;
    return -1;
}

#endif /* TAILREMOTE_HAS_PORTAL */
