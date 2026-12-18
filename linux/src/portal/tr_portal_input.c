#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_portal_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_PORTAL

enum {
    TR_EVDEV_LEFTSHIFT  = 42,
    TR_EVDEV_RIGHTSHIFT = 54,
    TR_EVDEV_LEFTCTRL   = 29,
    TR_EVDEV_RIGHTCTRL  = 97,
    TR_EVDEV_LEFTALT    = 56,
    TR_EVDEV_RIGHTALT   = 100,
    TR_EVDEV_LEFTMETA   = 125,
    TR_EVDEV_RIGHTMETA  = 126,

    TR_EVDEV_BTN_LEFT   = 0x110,
    TR_EVDEV_BTN_RIGHT  = 0x111,
    TR_EVDEV_BTN_MIDDLE = 0x112,
    TR_EVDEV_BTN_SIDE   = 0x113,
    TR_EVDEV_BTN_EXTRA  = 0x114,
};

static uint32_t dom_button_to_evdev(uint32_t button_index) {
    switch (button_index) {
    case 0: return TR_EVDEV_BTN_LEFT;
    case 1: return TR_EVDEV_BTN_MIDDLE;
    case 2: return TR_EVDEV_BTN_RIGHT;
    case 3: return TR_EVDEV_BTN_SIDE;
    case 4: return TR_EVDEV_BTN_EXTRA;
    default: return 0;
    }
}

static bool key_bit_get(const uint64_t bits[4], uint32_t kc) {
    if (kc >= 256U) return false;
    return (bits[kc >> 6] & (1ULL << (kc & 63U))) != 0;
}

static void key_bit_set(uint64_t bits[4], uint32_t kc, bool down) {
    if (kc >= 256U) return;
    uint64_t m = 1ULL << (kc & 63U);
    if (down) bits[kc >> 6] |= m;
    else bits[kc >> 6] &= ~m;
}

static bool is_mod_key(uint32_t kc) {
    return kc == TR_EVDEV_LEFTSHIFT || kc == TR_EVDEV_RIGHTSHIFT ||
           kc == TR_EVDEV_LEFTCTRL  || kc == TR_EVDEV_RIGHTCTRL  ||
           kc == TR_EVDEV_LEFTALT   || kc == TR_EVDEV_RIGHTALT   ||
           kc == TR_EVDEV_LEFTMETA  || kc == TR_EVDEV_RIGHTMETA;
}

#ifdef TAILREMOTE_HAS_LIBEI

static void ei_drain_events_locked(void) {
    if (!g_portal.ei) return;

    int fd = ei_get_fd(g_portal.ei);
    if (fd >= 0) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        while (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
            ei_dispatch(g_portal.ei);
            if (!(pfd.revents & POLLIN)) break;
            pfd.revents = 0;
        }
    }

    struct ei_event *ev = NULL;
    while ((ev = ei_get_event(g_portal.ei)) != NULL) {
        enum ei_event_type t = ei_event_get_type(ev);
        switch (t) {
        case EI_EVENT_SEAT_ADDED: {
            struct ei_seat *seat = ei_event_get_seat(ev);
            if (seat && !g_portal.ei_seat) {
                g_portal.ei_seat = ei_seat_ref(seat);
                ei_seat_bind_capabilities(seat,
                                          EI_DEVICE_CAP_POINTER,
                                          EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                          EI_DEVICE_CAP_KEYBOARD,
                                          EI_DEVICE_CAP_BUTTON,
                                          EI_DEVICE_CAP_SCROLL,
                                          NULL);
            }
            break;
        }
        case EI_EVENT_SEAT_REMOVED: {
            struct ei_seat *seat = ei_event_get_seat(ev);
            if (seat && seat == g_portal.ei_seat) {
                ei_seat_unref(g_portal.ei_seat);
                g_portal.ei_seat = NULL;
            }
            break;
        }
        case EI_EVENT_DEVICE_ADDED: {
            struct ei_device *dev = ei_event_get_device(ev);
            if (!dev) break;
            for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
                if (!g_portal.ei_devs[i].dev) {
                    tr_ei_dev_entry_t *e = &g_portal.ei_devs[i];
                    memset(e, 0, sizeof(*e));
                    e->dev        = ei_device_ref(dev);
                    e->has_abs    = ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER_ABSOLUTE);
                    e->has_rel    = ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER);
                    e->has_btn    = ei_device_has_capability(dev, EI_DEVICE_CAP_BUTTON);
                    e->has_scroll = ei_device_has_capability(dev, EI_DEVICE_CAP_SCROLL);
                    e->has_kbd    = ei_device_has_capability(dev, EI_DEVICE_CAP_KEYBOARD);
                    break;
                }
            }
            break;
        }
        case EI_EVENT_DEVICE_RESUMED: {
            struct ei_device *dev = ei_event_get_device(ev);
            for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
                tr_ei_dev_entry_t *e = &g_portal.ei_devs[i];
                if (e->dev == dev) {
                    e->resumed = true;
                    if (!e->emulating) {
                        ei_device_start_emulating(dev, ++g_portal.ei_seq);
                        e->emulating = true;
                    }
                    break;
                }
            }
            break;
        }
        case EI_EVENT_DEVICE_PAUSED: {
            struct ei_device *dev = ei_event_get_device(ev);
            for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
                if (g_portal.ei_devs[i].dev == dev) {
                    g_portal.ei_devs[i].resumed = false;
                    g_portal.ei_devs[i].emulating = false;
                    break;
                }
            }
            break;
        }
        case EI_EVENT_DEVICE_REMOVED: {
            struct ei_device *dev = ei_event_get_device(ev);
            for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
                if (g_portal.ei_devs[i].dev == dev) {
                    ei_device_unref(g_portal.ei_devs[i].dev);
                    memset(&g_portal.ei_devs[i], 0, sizeof(g_portal.ei_devs[i]));
                    break;
                }
            }
            break;
        }
        case EI_EVENT_DISCONNECT:
            for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
                if (g_portal.ei_devs[i].dev) {
                    ei_device_unref(g_portal.ei_devs[i].dev);
                    memset(&g_portal.ei_devs[i], 0, sizeof(g_portal.ei_devs[i]));
                }
            }
            if (g_portal.ei_seat) {
                ei_seat_unref(g_portal.ei_seat);
                g_portal.ei_seat = NULL;
            }
            ei_unref(g_portal.ei);
            g_portal.ei = NULL;
            ei_event_unref(ev);
            return;
        default:
            break;
        }
        ei_event_unref(ev);
    }

    if (g_portal.ei) {
        ei_dispatch(g_portal.ei);
    }
}

static bool ei_has_any_resumed_device_locked(void) {
    for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
        if (g_portal.ei_devs[i].dev && g_portal.ei_devs[i].resumed) {
            return true;
        }
    }
    return false;
}

#endif /* TAILREMOTE_HAS_LIBEI */

void tr_portal_input_setup_locked(void) {
    pthread_mutex_lock(&g_portal.input_mu);
    g_portal.held_buttons = 0;
    memset(g_portal.pressed_keys, 0, sizeof(g_portal.pressed_keys));

#ifdef TAILREMOTE_HAS_LIBEI
    if (g_portal.conn && g_portal.session_handle[0] && g_portal.granted_devices != 0) {
        GVariantBuilder opts;
        g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
        GUnixFDList *fd_list = NULL;
        GError *err = NULL;
        GVariant *ret = g_dbus_connection_call_with_unix_fd_list_sync(
            g_portal.conn,
            TR_PORTAL_BUS_NAME,
            TR_PORTAL_OBJ_PATH,
            TR_PORTAL_IFACE_RD,
            "ConnectToEIS",
            g_variant_new("(oa{sv})", g_portal.session_handle, &opts),
            G_VARIANT_TYPE("(h)"),
            G_DBUS_CALL_FLAGS_NONE,
            3000,
            NULL,
            &fd_list,
            NULL,
            &err);

        int eis_fd = -1;
        if (ret) {
            gint32 idx = -1;
            g_variant_get(ret, "(h)", &idx);
            g_variant_unref(ret);
            if (fd_list && idx >= 0) {
                eis_fd = g_unix_fd_list_get(fd_list, idx, NULL);
            }
        } else if (err) {
            g_error_free(err);
        }
        if (fd_list) g_object_unref(fd_list);

        if (eis_fd >= 0) {
            int flags = fcntl(eis_fd, F_GETFD, 0);
            if (flags >= 0) (void)fcntl(eis_fd, F_SETFD, flags | FD_CLOEXEC);

            struct ei *ei = ei_new_sender(NULL);
            if (ei) {
                ei_configure_name(ei, "TailRemote");
                if (ei_setup_backend_fd(ei, eis_fd) == 0) {
                    g_portal.ei = ei;
                    int efd = ei_get_fd(ei);
                    for (int step = 0; step < 15 && efd >= 0; ++step) {
                        ei_drain_events_locked();
                        if (ei_has_any_resumed_device_locked()) break;
                        struct pollfd pfd = { .fd = efd, .events = POLLIN, .revents = 0 };
                        if (poll(&pfd, 1, 15) <= 0) continue;
                    }
                    ei_drain_events_locked();
                } else {
                    ei_unref(ei);
                }
            } else {
                close(eis_fd);
            }
        }
    }
#endif
    pthread_mutex_unlock(&g_portal.input_mu);
}

void tr_portal_input_teardown_locked(void) {
    pthread_mutex_lock(&g_portal.input_mu);
#ifdef TAILREMOTE_HAS_LIBEI
    for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
        if (g_portal.ei_devs[i].dev) {
            if (g_portal.ei_devs[i].emulating) {
                ei_device_stop_emulating(g_portal.ei_devs[i].dev);
            }
            ei_device_unref(g_portal.ei_devs[i].dev);
            memset(&g_portal.ei_devs[i], 0, sizeof(g_portal.ei_devs[i]));
        }
    }
    if (g_portal.ei_seat) {
        ei_seat_unref(g_portal.ei_seat);
        g_portal.ei_seat = NULL;
    }
    if (g_portal.ei) {
        ei_unref(g_portal.ei);
        g_portal.ei = NULL;
    }
#endif
    g_portal.held_buttons = 0;
    memset(g_portal.pressed_keys, 0, sizeof(g_portal.pressed_keys));
    pthread_mutex_unlock(&g_portal.input_mu);
}

static bool snapshot_target_stream(const char *display_id,
                                   char *sess_out, size_t sess_cap,
                                   GDBusConnection **conn_out,
                                   tr_portal_stream_t *st_out) {
    if (conn_out) *conn_out = NULL;
    if (sess_out && sess_cap > 0) sess_out[0] = '\0';

    pthread_mutex_lock(&g_portal.mu);
    if (!g_portal.session_open || !g_portal.conn || g_portal.stream_count == 0) {
        pthread_mutex_unlock(&g_portal.mu);
        return false;
    }

    if (sess_out && sess_cap > 0) {
        snprintf(sess_out, sess_cap, "%s", g_portal.session_handle);
    }
    if (conn_out) *conn_out = g_portal.conn;

    /* Fast path: single stream or match by id / virtual */
    bool want_virt = display_id &&
                     (strcmp(display_id, "TAILREMOTE") == 0 ||
                      strcmp(display_id, "virtual") == 0);
    const tr_portal_stream_t *picked = NULL;
    if (want_virt) {
        for (size_t i = 0; i < g_portal.stream_count; ++i) {
            if (g_portal.streams[i].source_type == 4U) {
                picked = &g_portal.streams[i];
                break;
            }
        }
    } else if (display_id && display_id[0]) {
        for (size_t i = 0; i < g_portal.stream_count; ++i) {
            if (g_portal.streams[i].id[0] &&
                strcmp(g_portal.streams[i].id, display_id) == 0) {
                picked = &g_portal.streams[i];
                break;
            }
        }
    }
    if (!picked) {
        picked = &g_portal.streams[0];
    }
    if (st_out) {
        *st_out = *picked;
        if (want_virt && g_portal.vdisp_active) {
            float sc = g_portal.vdisp.scale > 0.1f ? g_portal.vdisp.scale : 1.0f;
            st_out->logical_w = (int32_t)lroundf((float)g_portal.vdisp.width / sc);
            st_out->logical_h = (int32_t)lroundf((float)g_portal.vdisp.height / sc);
            st_out->has_size = true;
        }
    }
    pthread_mutex_unlock(&g_portal.mu);
    return true;
}

void tr_portal_input_mouse_move(const char *display_id, double norm_x, double norm_y) {
    if (!isfinite(norm_x)) norm_x = 0.0;
    if (!isfinite(norm_y)) norm_y = 0.0;
    if (norm_x < 0.0) norm_x = 0.0;
    if (norm_x > 1.0) norm_x = 1.0;
    if (norm_y < 0.0) norm_y = 0.0;
    if (norm_y > 1.0) norm_y = 1.0;

    char sess[256];
    GDBusConnection *conn = NULL;
    tr_portal_stream_t st;
    if (!snapshot_target_stream(display_id, sess, sizeof(sess), &conn, &st)) {
        return;
    }

    pthread_mutex_lock(&g_portal.input_mu);
    g_portal.last_norm_x = norm_x;
    g_portal.last_norm_y = norm_y;

#ifdef TAILREMOTE_HAS_LIBEI
    if (g_portal.ei) {
        ei_drain_events_locked();
    }
    if (g_portal.ei) {
        struct ei_device *best_dev = NULL;
        struct ei_region *best_reg = NULL;

        /* Pass 1: match ei_region by mapping_id from Portal ScreenCast stream */
        if (st.mapping_id[0]) {
            for (size_t i = 0; i < TR_EI_MAX_DEVICES && !best_reg; ++i) {
                tr_ei_dev_entry_t *e = &g_portal.ei_devs[i];
                if (!e->dev || !e->resumed || !e->has_abs) continue;
                for (size_t r = 0; ; ++r) {
                    struct ei_region *reg = ei_device_get_region(e->dev, r);
                    if (!reg) break;
                    const char *rmid = ei_region_get_mapping_id(reg);
                    if (rmid && strcmp(rmid, st.mapping_id) == 0) {
                        best_dev = e->dev;
                        best_reg = reg;
                        break;
                    }
                }
            }
        }

        /* Pass 2: match by stream logical position or fall back to region 0 */
        if (!best_reg) {
            for (size_t i = 0; i < TR_EI_MAX_DEVICES && !best_reg; ++i) {
                tr_ei_dev_entry_t *e = &g_portal.ei_devs[i];
                if (!e->dev || !e->resumed || !e->has_abs) continue;
                if (st.has_pos && st.has_size && st.logical_w > 0 && st.logical_h > 0) {
                    double probe_x = (double)st.x + 0.5 * (double)st.logical_w;
                    double probe_y = (double)st.y + 0.5 * (double)st.logical_h;
                    struct ei_region *reg = ei_device_get_region_at(e->dev, probe_x, probe_y);
                    if (reg) {
                        best_dev = e->dev;
                        best_reg = reg;
                        break;
                    }
                }
                struct ei_region *r0 = ei_device_get_region(e->dev, 0);
                if (r0) {
                    best_dev = e->dev;
                    best_reg = r0;
                    break;
                }
            }
        }

        if (best_dev && best_reg) {
            double rx = (double)ei_region_get_x(best_reg);
            double ry = (double)ei_region_get_y(best_reg);
            double rw = (double)ei_region_get_width(best_reg);
            double rh = (double)ei_region_get_height(best_reg);
            if (rw > 1.0 && rh > 1.0) {
                double px = rx + norm_x * (rw - 1.0);
                double py = ry + norm_y * (rh - 1.0);
                ei_device_pointer_motion_absolute(best_dev, px, py);
                ei_device_frame(best_dev, ei_now(g_portal.ei));
                ei_dispatch(g_portal.ei);
                pthread_mutex_unlock(&g_portal.input_mu);
                return;
            }
        }
    }
#endif
    pthread_mutex_unlock(&g_portal.input_mu);

    /* Fallback: Portal RemoteDesktop.NotifyPointerMotionAbsolute */
    if (conn && sess[0] && st.pw_node_id > 0) {
        double sw = (st.has_size && st.logical_w > 1) ? (double)st.logical_w : 1280.0;
        double sh = (st.has_size && st.logical_h > 1) ? (double)st.logical_h : 800.0;
        GVariantBuilder opts;
        g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
        g_dbus_connection_call(
            conn,
            TR_PORTAL_BUS_NAME,
            TR_PORTAL_OBJ_PATH,
            TR_PORTAL_IFACE_RD,
            "NotifyPointerMotionAbsolute",
            g_variant_new("(oa{sv}udd)", sess, &opts, st.pw_node_id,
                          norm_x * (sw - 1.0), norm_y * (sh - 1.0)),
            NULL,
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            NULL,
            NULL,
            NULL);
    }
}

void tr_portal_input_mouse_button(const char *display_id, uint32_t button_index, bool down) {
    if (button_index > 4U) return;
    uint32_t code = dom_button_to_evdev(button_index);
    if (code == 0) return;

    char sess[256];
    GDBusConnection *conn = NULL;
    if (!snapshot_target_stream(display_id, sess, sizeof(sess), &conn, NULL)) {
        return;
    }

    pthread_mutex_lock(&g_portal.input_mu);
    uint32_t bit = 1U << button_index;
    if (down) g_portal.held_buttons |= bit;
    else g_portal.held_buttons &= ~bit;

#ifdef TAILREMOTE_HAS_LIBEI
    if (g_portal.ei) {
        ei_drain_events_locked();
    }
    if (g_portal.ei) {
        for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
            tr_ei_dev_entry_t *e = &g_portal.ei_devs[i];
            if (e->dev && e->resumed && e->has_btn) {
                ei_device_button_button(e->dev, code, down);
                ei_device_frame(e->dev, ei_now(g_portal.ei));
                ei_dispatch(g_portal.ei);
                pthread_mutex_unlock(&g_portal.input_mu);
                return;
            }
        }
    }
#endif
    pthread_mutex_unlock(&g_portal.input_mu);

    if (conn && sess[0]) {
        GVariantBuilder opts;
        g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
        g_dbus_connection_call(
            conn,
            TR_PORTAL_BUS_NAME,
            TR_PORTAL_OBJ_PATH,
            TR_PORTAL_IFACE_RD,
            "NotifyPointerButton",
            g_variant_new("(oa{sv}iu)", sess, &opts, (gint32)code, down ? 1U : 0U),
            NULL,
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            NULL,
            NULL,
            NULL);
    }
}

void tr_portal_input_mouse_wheel(const char *display_id, double dx, double dy) {
    if (!isfinite(dx)) dx = 0.0;
    if (!isfinite(dy)) dy = 0.0;
    if (dx == 0.0 && dy == 0.0) return;
    if (dx < -10000.0) dx = -10000.0;
    if (dx >  10000.0) dx =  10000.0;
    if (dy < -10000.0) dy = -10000.0;
    if (dy >  10000.0) dy =  10000.0;

    char sess[256];
    GDBusConnection *conn = NULL;
    if (!snapshot_target_stream(display_id, sess, sizeof(sess), &conn, NULL)) {
        return;
    }

    pthread_mutex_lock(&g_portal.input_mu);
#ifdef TAILREMOTE_HAS_LIBEI
    if (g_portal.ei) {
        ei_drain_events_locked();
    }
    if (g_portal.ei) {
        for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
            tr_ei_dev_entry_t *e = &g_portal.ei_devs[i];
            if (e->dev && e->resumed && e->has_scroll) {
                ei_device_scroll_delta(e->dev, dx, dy);
                ei_device_frame(e->dev, ei_now(g_portal.ei));
                ei_dispatch(g_portal.ei);
                pthread_mutex_unlock(&g_portal.input_mu);
                return;
            }
        }
    }
#endif
    pthread_mutex_unlock(&g_portal.input_mu);

    if (conn && sess[0]) {
        GVariantBuilder opts;
        g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
        g_dbus_connection_call(
            conn,
            TR_PORTAL_BUS_NAME,
            TR_PORTAL_OBJ_PATH,
            TR_PORTAL_IFACE_RD,
            "NotifyPointerAxis",
            g_variant_new("(oa{sv}dd)", sess, &opts, dx, dy),
            NULL,
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            NULL,
            NULL,
            NULL);
    }
}

static void emit_raw_key_locked(GDBusConnection *conn, const char *sess,
                                uint32_t keycode, bool down) {
#ifdef TAILREMOTE_HAS_LIBEI
    if (g_portal.ei) {
        for (size_t i = 0; i < TR_EI_MAX_DEVICES; ++i) {
            tr_ei_dev_entry_t *e = &g_portal.ei_devs[i];
            if (e->dev && e->resumed && e->has_kbd) {
                ei_device_keyboard_key(e->dev, keycode, down);
                ei_device_frame(e->dev, ei_now(g_portal.ei));
                ei_dispatch(g_portal.ei);
                return;
            }
        }
    }
#endif
    if (conn && sess && sess[0]) {
        GVariantBuilder opts;
        g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
        g_dbus_connection_call(
            conn,
            TR_PORTAL_BUS_NAME,
            TR_PORTAL_OBJ_PATH,
            TR_PORTAL_IFACE_RD,
            "NotifyKeyboardKeycode",
            g_variant_new("(oa{sv}iu)", sess, &opts, (gint32)keycode, down ? 1U : 0U),
            NULL,
            G_DBUS_CALL_FLAGS_NONE,
            1000,
            NULL,
            NULL,
            NULL);
    }
}

void tr_portal_input_key(const char *display_id, uint32_t evdev_keycode, bool down, uint8_t mods) {
    if (evdev_keycode == 0 || evdev_keycode >= 256U) return;

    char sess[256];
    GDBusConnection *conn = NULL;
    if (!snapshot_target_stream(display_id, sess, sizeof(sess), &conn, NULL)) {
        return;
    }

    pthread_mutex_lock(&g_portal.input_mu);
#ifdef TAILREMOTE_HAS_LIBEI
    if (g_portal.ei) {
        ei_drain_events_locked();
    }
#endif

    /* Synthetic modifier wrapping for mobile/touch bar combos where browser
     * sends modifier bitmask without discrete modifier keydown events. */
    uint32_t synth_mods[4];
    int synth_n = 0;
    if (down && !is_mod_key(evdev_keycode)) {
        if ((mods & TR_MOD_SHIFT) &&
            !key_bit_get(g_portal.pressed_keys, TR_EVDEV_LEFTSHIFT) &&
            !key_bit_get(g_portal.pressed_keys, TR_EVDEV_RIGHTSHIFT)) {
            synth_mods[synth_n++] = TR_EVDEV_LEFTSHIFT;
        }
        if ((mods & TR_MOD_CTRL) &&
            !key_bit_get(g_portal.pressed_keys, TR_EVDEV_LEFTCTRL) &&
            !key_bit_get(g_portal.pressed_keys, TR_EVDEV_RIGHTCTRL)) {
            synth_mods[synth_n++] = TR_EVDEV_LEFTCTRL;
        }
        if ((mods & TR_MOD_ALT) &&
            !key_bit_get(g_portal.pressed_keys, TR_EVDEV_LEFTALT) &&
            !key_bit_get(g_portal.pressed_keys, TR_EVDEV_RIGHTALT)) {
            synth_mods[synth_n++] = TR_EVDEV_LEFTALT;
        }
        if ((mods & TR_MOD_META) &&
            !key_bit_get(g_portal.pressed_keys, TR_EVDEV_LEFTMETA) &&
            !key_bit_get(g_portal.pressed_keys, TR_EVDEV_RIGHTMETA)) {
            synth_mods[synth_n++] = TR_EVDEV_LEFTMETA;
        }
    }

    for (int i = 0; i < synth_n; ++i) {
        emit_raw_key_locked(conn, sess, synth_mods[i], true);
    }

    key_bit_set(g_portal.pressed_keys, evdev_keycode, down);
    emit_raw_key_locked(conn, sess, evdev_keycode, down);

    for (int i = synth_n - 1; i >= 0; --i) {
        emit_raw_key_locked(conn, sess, synth_mods[i], false);
    }

    pthread_mutex_unlock(&g_portal.input_mu);
}

void tr_portal_input_release_all(void) {
    char sess[256];
    GDBusConnection *conn = NULL;
    bool has_sess = snapshot_target_stream(NULL, sess, sizeof(sess), &conn, NULL);

    pthread_mutex_lock(&g_portal.input_mu);
#ifdef TAILREMOTE_HAS_LIBEI
    if (g_portal.ei) {
        ei_drain_events_locked();
    }
#endif

    if (g_portal.held_buttons != 0) {
        for (uint32_t idx = 0; idx <= 4U; ++idx) {
            if (g_portal.held_buttons & (1U << idx)) {
                uint32_t code = dom_button_to_evdev(idx);
                if (code == 0) continue;
                bool sent_ei = false;
#ifdef TAILREMOTE_HAS_LIBEI
                if (g_portal.ei) {
                    for (size_t d = 0; d < TR_EI_MAX_DEVICES; ++d) {
                        tr_ei_dev_entry_t *e = &g_portal.ei_devs[d];
                        if (e->dev && e->resumed && e->has_btn) {
                            ei_device_button_button(e->dev, code, false);
                            ei_device_frame(e->dev, ei_now(g_portal.ei));
                            sent_ei = true;
                            break;
                        }
                    }
                }
#endif
                if (!sent_ei && has_sess && conn && sess[0]) {
                    GVariantBuilder opts;
                    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
                    g_dbus_connection_call(conn, TR_PORTAL_BUS_NAME, TR_PORTAL_OBJ_PATH,
                                           TR_PORTAL_IFACE_RD, "NotifyPointerButton",
                                           g_variant_new("(oa{sv}iu)", sess, &opts, (gint32)code, 0U),
                                           NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL, NULL);
                }
            }
        }
        g_portal.held_buttons = 0;
    }

    for (uint32_t kc = 1; kc < 256U; ++kc) {
        if (key_bit_get(g_portal.pressed_keys, kc)) {
            key_bit_set(g_portal.pressed_keys, kc, false);
            if (has_sess) {
                emit_raw_key_locked(conn, sess, kc, false);
            }
        }
    }

#ifdef TAILREMOTE_HAS_LIBEI
    if (g_portal.ei) {
        ei_dispatch(g_portal.ei);
    }
#endif
    pthread_mutex_unlock(&g_portal.input_mu);
}

#else /* !TAILREMOTE_HAS_PORTAL */

void tr_portal_input_mouse_move(const char *d, double nx, double ny) {
    (void)d; (void)nx; (void)ny;
}
void tr_portal_input_mouse_button(const char *d, uint32_t b, bool down) {
    (void)d; (void)b; (void)down;
}
void tr_portal_input_mouse_wheel(const char *d, double dx, double dy) {
    (void)d; (void)dx; (void)dy;
}
void tr_portal_input_key(const char *d, uint32_t kc, bool down, uint8_t m) {
    (void)d; (void)kc; (void)down; (void)m;
}
void tr_portal_input_release_all(void) {}

#endif /* TAILREMOTE_HAS_PORTAL */
