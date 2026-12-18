#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_portal_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

static bool contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool tr_portal_is_hyprland(void) {
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (sig && sig[0] != '\0') return true;

    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    if (desktop && contains_ci(desktop, "hyprland")) return true;

    char hypr_dir[PATH_MAX];
    const char *xdg_rt = getenv("XDG_RUNTIME_DIR");
    int n = (xdg_rt && xdg_rt[0] != '\0')
                ? snprintf(hypr_dir, sizeof(hypr_dir), "%s/hypr", xdg_rt)
                : snprintf(hypr_dir, sizeof(hypr_dir), "/run/user/%u/hypr", (unsigned)geteuid());
    if (n <= 0 || (size_t)n >= sizeof(hypr_dir)) return false;

    DIR *d = opendir(hypr_dir);
    if (!d) return false;
    bool found = false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char sock[PATH_MAX];
        int sn = snprintf(sock, sizeof(sock), "%s/%s/.socket.sock", hypr_dir, ent->d_name);
        if (sn > 0 && (size_t)sn < sizeof(sock) && access(sock, F_OK) == 0) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

/* ---------- Fallback: Wayland wl_output enumeration ---------- */

typedef struct {
    tr_display_t *out;
    int max_out;
    int count;
    struct wl_output *proxies[16];
    uint32_t proxy_vers[16];
    int proxy_count;
} wl_disp_enum_t;

typedef struct {
    wl_disp_enum_t *parent;
    int idx;
    int32_t transform;
} wl_disp_item_t;

static void wl_enum_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                             int32_t pw, int32_t ph, int32_t subpixel,
                             const char *make, const char *model, int32_t transform) {
    (void)o; (void)pw; (void)ph; (void)subpixel; (void)make;
    wl_disp_item_t *it = (wl_disp_item_t *)data;
    tr_display_t *d = &it->parent->out[it->idx];
    d->x = x;
    d->y = y;
    it->transform = transform;
    if (model && model[0] && !d->name[0]) {
        snprintf(d->name, sizeof(d->name), "%s", model);
    }
}

static void wl_enum_mode(void *data, struct wl_output *o, uint32_t flags,
                         int32_t w, int32_t h, int32_t refresh) {
    (void)o;
    wl_disp_item_t *it = (wl_disp_item_t *)data;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && w > 0 && h > 0) {
        tr_display_t *d = &it->parent->out[it->idx];
        bool rot = (it->transform & 1) != 0;
        d->width = rot ? h : w;
        d->height = rot ? w : h;
        if (refresh > 0) {
            d->refresh_hz = (refresh + 500) / 1000;
        }
    }
}

static void wl_enum_done(void *data, struct wl_output *o) {
    (void)data; (void)o;
}

static void wl_enum_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    wl_disp_item_t *it = (wl_disp_item_t *)data;
    if (factor >= 1) {
        it->parent->out[it->idx].scale = (float)factor;
    }
}

static void wl_enum_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    wl_disp_item_t *it = (wl_disp_item_t *)data;
    if (name && name[0]) {
        snprintf(it->parent->out[it->idx].id, sizeof(it->parent->out[it->idx].id), "%s", name);
    }
}

static void wl_enum_desc(void *data, struct wl_output *o, const char *desc) {
    (void)o;
    wl_disp_item_t *it = (wl_disp_item_t *)data;
    if (desc && desc[0]) {
        snprintf(it->parent->out[it->idx].name, sizeof(it->parent->out[it->idx].name), "%s", desc);
    }
}

static const struct wl_output_listener k_wl_enum_out_listener = {
    .geometry    = wl_enum_geometry,
    .mode        = wl_enum_mode,
    .done        = wl_enum_done,
    .scale       = wl_enum_scale,
    .name        = wl_enum_name,
    .description = wl_enum_desc,
};

typedef struct {
    wl_disp_enum_t *st;
    wl_disp_item_t items[16];
} wl_reg_ctx_t;

static void wl_enum_reg_global(void *data, struct wl_registry *reg,
                               uint32_t name, const char *iface, uint32_t version) {
    wl_reg_ctx_t *ctx = (wl_reg_ctx_t *)data;
    wl_disp_enum_t *st = ctx->st;
    if (strcmp(iface, wl_output_interface.name) == 0 &&
        st->count < st->max_out && st->proxy_count < 16) {
        uint32_t v = version < 4U ? version : 4U;
        struct wl_output *out = (struct wl_output *)wl_registry_bind(
            reg, name, &wl_output_interface, v);
        if (!out) return;
        int idx = st->count++;
        int pidx = st->proxy_count++;
        st->proxies[pidx] = out;
        st->proxy_vers[pidx] = v;
        memset(&st->out[idx], 0, sizeof(st->out[idx]));
        st->out[idx].scale = 1.0f;
        st->out[idx].refresh_hz = 60;
        snprintf(st->out[idx].id, sizeof(st->out[idx].id), "WL-%d", idx + 1);
        ctx->items[pidx].parent = st;
        ctx->items[pidx].idx = idx;
        ctx->items[pidx].transform = 0;
        wl_output_add_listener(out, &k_wl_enum_out_listener, &ctx->items[pidx]);
    }
}

static void wl_enum_reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener k_wl_enum_reg_listener = {
    .global        = wl_enum_reg_global,
    .global_remove = wl_enum_reg_remove,
};

static int list_displays_wayland_fallback(tr_display_t *out, int max_out) {
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) return -1;

    wl_disp_enum_t st;
    memset(&st, 0, sizeof(st));
    st.out = out;
    st.max_out = max_out;

    wl_reg_ctx_t rctx;
    memset(&rctx, 0, sizeof(rctx));
    rctx.st = &st;

    struct wl_registry *reg = wl_display_get_registry(dpy);
    if (reg) {
        wl_registry_add_listener(reg, &k_wl_enum_reg_listener, &rctx);
        wl_display_roundtrip(dpy);
        wl_display_roundtrip(dpy);
    }

    for (int i = 0; i < st.proxy_count; ++i) {
        if (st.proxies[i]) {
            if (st.proxy_vers[i] >= 3U) {
                wl_output_release(st.proxies[i]);
            } else {
                wl_output_destroy(st.proxies[i]);
            }
        }
    }
    if (reg) wl_registry_destroy(reg);
    wl_display_disconnect(dpy);

    int valid = 0;
    for (int i = 0; i < st.count; ++i) {
        if (out[i].width > 0 && out[i].height > 0) {
            if (!out[i].name[0]) {
                snprintf(out[i].name, sizeof(out[i].name), "%s", out[i].id);
            }
            if (valid != i) {
                out[valid] = out[i];
            }
            valid++;
        }
    }
    if (valid > 0) {
        out[0].primary = true;
    }
    return valid;
}

#ifdef TAILREMOTE_HAS_PORTAL

typedef struct {
    bool   active;
    char   connector[64];
    char   orig_mode_id[96];
    double orig_scale;
    char   applied_mode_id[96];
    double applied_scale;
} mutter_saved_mode_t;

static pthread_mutex_t g_mutter_mode_mu = PTHREAD_MUTEX_INITIALIZER;
static mutter_saved_mode_t g_mutter_saved[16];

static mutter_saved_mode_t *find_saved_mode_locked(const char *connector, bool create_if_missing) {
    if (!connector || !connector[0]) return NULL;
    mutter_saved_mode_t *empty_slot = NULL;
    for (size_t i = 0; i < 16; ++i) {
        if (g_mutter_saved[i].connector[0] &&
            strcmp(g_mutter_saved[i].connector, connector) == 0) {
            return &g_mutter_saved[i];
        }
        if (!empty_slot && !g_mutter_saved[i].active && !g_mutter_saved[i].connector[0]) {
            empty_slot = &g_mutter_saved[i];
        }
    }
    if (!empty_slot && create_if_missing) {
        for (size_t i = 0; i < 16; ++i) {
            if (!g_mutter_saved[i].active) {
                empty_slot = &g_mutter_saved[i];
                break;
            }
        }
        if (!empty_slot) empty_slot = &g_mutter_saved[0];
        memset(empty_slot, 0, sizeof(*empty_slot));
        snprintf(empty_slot->connector, sizeof(empty_slot->connector), "%s", connector);
    } else if (empty_slot && create_if_missing) {
        memset(empty_slot, 0, sizeof(*empty_slot));
        snprintf(empty_slot->connector, sizeof(empty_slot->connector), "%s", connector);
    }
    return create_if_missing ? empty_slot : NULL;
}

typedef struct {
    char connector[64];
    char display_name[128];
    char cur_mode_id[96];
    int32_t mode_w;
    int32_t mode_h;
    int32_t refresh_hz;
    double  cur_refresh;
    bool has_current_mode;
} mutter_phys_mon_t;

static GVariant *mutter_get_current_state(GDBusConnection *conn) {
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_sync(
        conn,
        "org.gnome.Mutter.DisplayConfig",
        "/org/gnome/Mutter/DisplayConfig",
        "org.gnome.Mutter.DisplayConfig",
        "GetCurrentState",
        NULL,
        G_VARIANT_TYPE("(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})"),
        G_DBUS_CALL_FLAGS_NONE,
        1500,
        NULL,
        &err);
    if (!ret && err) {
        g_error_free(err);
    }
    return ret;
}

static int list_displays_mutter_dbus(tr_display_t *out, int max_out) {
    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!conn) {
        if (err) g_error_free(err);
        return -1;
    }

    GVariant *ret = mutter_get_current_state(conn);
    if (!ret) {
        g_object_unref(conn);
        return -1;
    }

    guint32 serial = 0;
    GVariant *monitors_v = NULL;
    GVariant *logical_v = NULL;
    GVariant *props_v = NULL;
    g_variant_get(ret, "(u@a((ssss)a(siiddada{sv})a{sv})@a(iiduba(ssss)a{sv})@a{sv})",
                  &serial, &monitors_v, &logical_v, &props_v);
    (void)serial;

    mutter_phys_mon_t phys[32];
    size_t phys_n = 0;

    GVariantIter mon_iter;
    g_variant_iter_init(&mon_iter, monitors_v);
    GVariant *spec_v = NULL;
    GVariant *modes_v = NULL;
    GVariant *mprops_v = NULL;
    while (phys_n < 32 &&
           g_variant_iter_next(&mon_iter, "(@(ssss)@a(siiddada{sv})@a{sv})",
                               &spec_v, &modes_v, &mprops_v)) {
        const char *connector = "";
        const char *vendor = "";
        const char *product = "";
        const char *mserial = "";
        g_variant_get(spec_v, "(&s&s&s&s)", &connector, &vendor, &product, &mserial);
        (void)mserial;

        mutter_phys_mon_t *pm = &phys[phys_n];
        memset(pm, 0, sizeof(*pm));
        snprintf(pm->connector, sizeof(pm->connector), "%s", connector);

        const char *disp_name = NULL;
        if (g_variant_lookup(mprops_v, "display-name", "&s", &disp_name) &&
            disp_name && disp_name[0]) {
            snprintf(pm->display_name, sizeof(pm->display_name), "%s", disp_name);
        } else if (product && product[0]) {
            snprintf(pm->display_name, sizeof(pm->display_name), "%s", product);
        } else if (vendor && vendor[0]) {
            snprintf(pm->display_name, sizeof(pm->display_name), "%s (%s)", vendor, connector);
        } else {
            snprintf(pm->display_name, sizeof(pm->display_name), "%s", connector);
        }

        GVariantIter mode_iter;
        g_variant_iter_init(&mode_iter, modes_v);
        const char *mode_id = NULL;
        gint32 mw = 0, mh = 0;
        gdouble mrefresh = 0.0, pref_scale = 1.0;
        GVariant *scales_v = NULL;
        GVariant *mode_props_v = NULL;
        while (g_variant_iter_next(&mode_iter, "(&siidd@ad@a{sv})",
                                   &mode_id, &mw, &mh, &mrefresh, &pref_scale,
                                   &scales_v, &mode_props_v)) {
            (void)pref_scale;
            gboolean is_cur = FALSE;
            g_variant_lookup(mode_props_v, "is-current", "b", &is_cur);
            g_variant_unref(scales_v);
            g_variant_unref(mode_props_v);
            if (is_cur && mw > 0 && mh > 0) {
                if (mode_id) {
                    snprintf(pm->cur_mode_id, sizeof(pm->cur_mode_id), "%s", mode_id);
                }
                pm->mode_w = mw;
                pm->mode_h = mh;
                pm->cur_refresh = mrefresh;
                pm->refresh_hz = (mrefresh > 0.5) ? (int32_t)lround(mrefresh) : 60;
                pm->has_current_mode = true;
                break;
            }
        }

        if (pm->connector[0]) {
            phys_n++;
        }
        g_variant_unref(spec_v);
        g_variant_unref(modes_v);
        g_variant_unref(mprops_v);
    }

    int count = 0;
    bool any_primary = false;

    GVariantIter log_iter;
    g_variant_iter_init(&log_iter, logical_v);
    gint32 lx = 0, ly = 0;
    gdouble lscale = 1.0;
    guint32 ltransform = 0;
    gboolean lprimary = FALSE;
    GVariant *assoc_v = NULL;
    GVariant *lprops_v = NULL;
    while (count < max_out &&
           g_variant_iter_next(&log_iter, "(iidub@a(ssss)@a{sv})",
                               &lx, &ly, &lscale, &ltransform, &lprimary,
                               &assoc_v, &lprops_v)) {
        GVariantIter assoc_iter;
        g_variant_iter_init(&assoc_iter, assoc_v);
        const char *aconn = "";
        const char *avend = "";
        const char *aprod = "";
        const char *aser = "";
        while (count < max_out &&
               g_variant_iter_next(&assoc_iter, "(&s&s&s&s)",
                                   &aconn, &avend, &aprod, &aser)) {
            (void)avend; (void)aser;
            const mutter_phys_mon_t *matched = NULL;
            for (size_t i = 0; i < phys_n; ++i) {
                if (strcmp(phys[i].connector, aconn) == 0) {
                    matched = &phys[i];
                    break;
                }
            }
            if (!matched || !matched->has_current_mode) {
                continue;
            }

            tr_display_t d;
            memset(&d, 0, sizeof(d));
            snprintf(d.id, sizeof(d.id), "%s", matched->connector);
            snprintf(d.name, sizeof(d.name), "%s",
                     matched->display_name[0] ? matched->display_name
                                              : (aprod[0] ? aprod : matched->connector));
            d.x = lx;
            d.y = ly;
            bool rotated = (ltransform & 1U) != 0;
            d.width = rotated ? matched->mode_h : matched->mode_w;
            d.height = rotated ? matched->mode_w : matched->mode_h;
            d.refresh_hz = matched->refresh_hz > 0 ? matched->refresh_hz : 60;
            d.scale = (lscale > 0.1) ? (float)lscale : 1.0f;
            d.primary = (lprimary != FALSE);
            d.headless = false;

            pthread_mutex_lock(&g_mutter_mode_mu);
            mutter_saved_mode_t *sv = find_saved_mode_locked(d.id, false);
            if (sv && sv->active) {
                if (strcmp(matched->cur_mode_id, sv->applied_mode_id) != 0 ||
                    fabs((double)d.scale - sv->applied_scale) > 0.05) {
                    /* User changed display settings outside TailRemote */
                    sv->active = false;
                } else if (strcmp(matched->cur_mode_id, sv->orig_mode_id) == 0 &&
                           fabs((double)d.scale - sv->orig_scale) <= 0.05) {
                    sv->active = false;
                } else {
                    d.can_restore = true;
                }
            }
            pthread_mutex_unlock(&g_mutter_mode_mu);

            if (d.primary) any_primary = true;
            out[count++] = d;
            break; /* One entry per logical monitor (handle mirror group once) */
        }
        g_variant_unref(assoc_v);
        g_variant_unref(lprops_v);
    }

    if (count > 0 && !any_primary) {
        out[0].primary = true;
    }

    g_variant_unref(monitors_v);
    g_variant_unref(logical_v);
    g_variant_unref(props_v);
    g_variant_unref(ret);
    g_object_unref(conn);
    return count;
}

static void add_unique_mode(tr_display_mode_t *out, int *count_io, int max_out,
                            int32_t lw, int32_t lh, int32_t sc) {
    if (lw < 640 || lh < 480 || *count_io >= max_out) return;
    for (int i = 0; i < *count_io; ++i) {
        if (out[i].logical_w == lw && out[i].logical_h == lh && out[i].scale == sc) {
            return;
        }
    }
    out[*count_io].logical_w = lw;
    out[*count_io].logical_h = lh;
    out[*count_io].scale = sc;
    (*count_io)++;
}

static int cmp_display_modes_desc(const void *a, const void *b) {
    const tr_display_mode_t *ma = (const tr_display_mode_t *)a;
    const tr_display_mode_t *mb = (const tr_display_mode_t *)b;
    int64_t area_a = (int64_t)ma->logical_w * (int64_t)ma->logical_h;
    int64_t area_b = (int64_t)mb->logical_w * (int64_t)mb->logical_h;
    if (area_a != area_b) return (area_b > area_a) ? 1 : -1;
    if (ma->logical_w != mb->logical_w) return (mb->logical_w > ma->logical_w) ? 1 : -1;
    if (ma->scale != mb->scale) return (mb->scale > ma->scale) ? 1 : -1;
    return 0;
}

int tr_portal_list_display_modes(const char *display_id, tr_display_mode_t *out, int max_out) {
    if (!display_id || !display_id[0] || !out || max_out <= 0) {
        return 0;
    }

    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!conn) {
        if (err) g_error_free(err);
        return 0;
    }

    GVariant *ret = mutter_get_current_state(conn);
    if (!ret) {
        g_object_unref(conn);
        return 0;
    }

    guint32 serial = 0;
    GVariant *monitors_v = NULL;
    GVariant *logical_v = NULL;
    GVariant *props_v = NULL;
    g_variant_get(ret, "(u@a((ssss)a(siiddada{sv})a{sv})@a(iiduba(ssss)a{sv})@a{sv})",
                  &serial, &monitors_v, &logical_v, &props_v);
    (void)serial;

    bool rotated = false;
    {
        GVariantIter log_iter;
        g_variant_iter_init(&log_iter, logical_v);
        gint32 lx = 0, ly = 0;
        gdouble lscale = 1.0;
        guint32 ltransform = 0;
        gboolean lprimary = FALSE;
        GVariant *assoc_v = NULL;
        GVariant *lprops_v = NULL;
        while (g_variant_iter_next(&log_iter, "(iidub@a(ssss)@a{sv})",
                                   &lx, &ly, &lscale, &ltransform, &lprimary,
                                   &assoc_v, &lprops_v)) {
            GVariantIter assoc_iter;
            g_variant_iter_init(&assoc_iter, assoc_v);
            const char *aconn = "", *avend = "", *aprod = "", *aser = "";
            bool found = false;
            while (g_variant_iter_next(&assoc_iter, "(&s&s&s&s)", &aconn, &avend, &aprod, &aser)) {
                if (strcmp(aconn, display_id) == 0) {
                    rotated = (ltransform & 1U) != 0;
                    found = true;
                    break;
                }
            }
            g_variant_unref(assoc_v);
            g_variant_unref(lprops_v);
            if (found) break;
        }
    }

    int count = 0;
    GVariantIter mon_iter;
    g_variant_iter_init(&mon_iter, monitors_v);
    GVariant *spec_v = NULL;
    GVariant *modes_v = NULL;
    GVariant *mprops_v = NULL;
    while (g_variant_iter_next(&mon_iter, "(@(ssss)@a(siiddada{sv})@a{sv})",
                               &spec_v, &modes_v, &mprops_v)) {
        const char *connector = "", *vendor = "", *product = "", *mserial = "";
        g_variant_get(spec_v, "(&s&s&s&s)", &connector, &vendor, &product, &mserial);
        if (strcmp(connector, display_id) == 0) {
            GVariantIter mode_iter;
            g_variant_iter_init(&mode_iter, modes_v);
            const char *mode_id = NULL;
            gint32 mw = 0, mh = 0;
            gdouble mrefresh = 0.0, pref_scale = 1.0;
            GVariant *scales_v = NULL;
            GVariant *mode_props_v = NULL;
            while (g_variant_iter_next(&mode_iter, "(&siidd@ad@a{sv})",
                                       &mode_id, &mw, &mh, &mrefresh, &pref_scale,
                                       &scales_v, &mode_props_v)) {
                (void)mode_id; (void)mrefresh; (void)pref_scale;
                int32_t pw = rotated ? mh : mw;
                int32_t ph = rotated ? mw : mh;
                bool has_1x = false;
                bool has_2x = false;
                GVariantIter sc_iter;
                g_variant_iter_init(&sc_iter, scales_v);
                gdouble sc_val = 0.0;
                while (g_variant_iter_next(&sc_iter, "d", &sc_val)) {
                    if (fabs(sc_val - 1.0) < 0.05) has_1x = true;
                    if (fabs(sc_val - 2.0) < 0.05) has_2x = true;
                }
                if (has_1x) {
                    add_unique_mode(out, &count, max_out, pw, ph, 1);
                }
                if (has_2x && (pw % 2) == 0 && (ph % 2) == 0) {
                    add_unique_mode(out, &count, max_out, pw / 2, ph / 2, 2);
                }
                g_variant_unref(scales_v);
                g_variant_unref(mode_props_v);
            }
            g_variant_unref(spec_v);
            g_variant_unref(modes_v);
            g_variant_unref(mprops_v);
            break;
        }
        g_variant_unref(spec_v);
        g_variant_unref(modes_v);
        g_variant_unref(mprops_v);
    }

    if (count > 1) {
        qsort(out, (size_t)count, sizeof(out[0]), cmp_display_modes_desc);
    }

    g_variant_unref(monitors_v);
    g_variant_unref(logical_v);
    g_variant_unref(props_v);
    g_variant_unref(ret);
    g_object_unref(conn);
    return count;
}

static int mutter_apply_mode_internal(const char *display_id,
                                      const char *exact_mode_id,
                                      int want_logical_w,
                                      int want_logical_h,
                                      double want_scale,
                                      bool is_restore) {
    if (!display_id || !display_id[0]) return -1;

    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!conn) {
        if (err) g_error_free(err);
        return -1;
    }

    GVariant *ret = mutter_get_current_state(conn);
    if (!ret) {
        g_object_unref(conn);
        return -1;
    }

    guint32 serial = 0;
    GVariant *monitors_v = NULL;
    GVariant *logical_v = NULL;
    GVariant *props_v = NULL;
    g_variant_get(ret, "(u@a((ssss)a(siiddada{sv})a{sv})@a(iiduba(ssss)a{sv})@a{sv})",
                  &serial, &monitors_v, &logical_v, &props_v);

    /* 1. Locate target logical monitor to read current scale, transform, and position */
    bool found_logical = false;
    gint32 target_lx = 0, target_ly = 0;
    gdouble cur_scale = 1.0;
    guint32 target_transform = 0;
    {
        GVariantIter log_iter;
        g_variant_iter_init(&log_iter, logical_v);
        gint32 lx = 0, ly = 0;
        gdouble lscale = 1.0;
        guint32 ltransform = 0;
        gboolean lprimary = FALSE;
        GVariant *assoc_v = NULL;
        GVariant *lprops_v = NULL;
        while (g_variant_iter_next(&log_iter, "(iidub@a(ssss)@a{sv})",
                                   &lx, &ly, &lscale, &ltransform, &lprimary,
                                   &assoc_v, &lprops_v)) {
            GVariantIter assoc_iter;
            g_variant_iter_init(&assoc_iter, assoc_v);
            const char *aconn = "", *avend = "", *aprod = "", *aser = "";
            while (g_variant_iter_next(&assoc_iter, "(&s&s&s&s)", &aconn, &avend, &aprod, &aser)) {
                if (strcmp(aconn, display_id) == 0) {
                    found_logical = true;
                    target_lx = lx;
                    target_ly = ly;
                    cur_scale = lscale;
                    target_transform = ltransform;
                    break;
                }
            }
            g_variant_unref(assoc_v);
            g_variant_unref(lprops_v);
            if (found_logical) break;
        }
    }

    if (!found_logical) {
        g_variant_unref(monitors_v);
        g_variant_unref(logical_v);
        g_variant_unref(props_v);
        g_variant_unref(ret);
        g_object_unref(conn);
        return -1;
    }

    bool rotated = (target_transform & 1U) != 0;
    int scale_mult = (want_scale > 1.5) ? 2 : 1;
    int32_t want_pw = (int32_t)(want_logical_w * scale_mult);
    int32_t want_ph = (int32_t)(want_logical_h * scale_mult);
    int32_t want_mw = rotated ? want_ph : want_pw;
    int32_t want_mh = rotated ? want_pw : want_ph;

    /* 2. Inspect physical monitors: collect current mode_id for every connector,
     *    and select the best mode_id for display_id */
    mutter_phys_mon_t phys[32];
    size_t phys_n = 0;
    char chosen_mode_id[96] = {0};
    double chosen_scale = want_scale;
    int32_t chosen_mw = 0, chosen_mh = 0;
    double best_score = -1e9;
    char cur_target_mode_id[96] = {0};
    int32_t old_target_mw = 0, old_target_mh = 0;

    GVariantIter mon_iter;
    g_variant_iter_init(&mon_iter, monitors_v);
    GVariant *spec_v = NULL;
    GVariant *modes_v = NULL;
    GVariant *mprops_v = NULL;
    while (phys_n < 32 &&
           g_variant_iter_next(&mon_iter, "(@(ssss)@a(siiddada{sv})@a{sv})",
                               &spec_v, &modes_v, &mprops_v)) {
        const char *connector = "", *vendor = "", *product = "", *mserial = "";
        g_variant_get(spec_v, "(&s&s&s&s)", &connector, &vendor, &product, &mserial);

        mutter_phys_mon_t *pm = &phys[phys_n];
        memset(pm, 0, sizeof(*pm));
        snprintf(pm->connector, sizeof(pm->connector), "%s", connector);

        bool is_target = (strcmp(connector, display_id) == 0);
        double target_cur_hz = 60.0;

        /* First pass on modes: record current mode */
        GVariantIter mode_iter;
        g_variant_iter_init(&mode_iter, modes_v);
        const char *mode_id = NULL;
        gint32 mw = 0, mh = 0;
        gdouble mrefresh = 0.0, pref_scale = 1.0;
        GVariant *scales_v = NULL;
        GVariant *mode_props_v = NULL;
        while (g_variant_iter_next(&mode_iter, "(&siidd@ad@a{sv})",
                                   &mode_id, &mw, &mh, &mrefresh, &pref_scale,
                                   &scales_v, &mode_props_v)) {
            (void)pref_scale;
            gboolean is_cur = FALSE;
            g_variant_lookup(mode_props_v, "is-current", "b", &is_cur);
            g_variant_unref(scales_v);
            g_variant_unref(mode_props_v);
            if (is_cur && mode_id) {
                snprintf(pm->cur_mode_id, sizeof(pm->cur_mode_id), "%s", mode_id);
                pm->mode_w = mw;
                pm->mode_h = mh;
                pm->cur_refresh = mrefresh;
                pm->has_current_mode = true;
                if (is_target) {
                    snprintf(cur_target_mode_id, sizeof(cur_target_mode_id), "%s", mode_id);
                    old_target_mw = mw;
                    old_target_mh = mh;
                    if (mrefresh > 1.0) target_cur_hz = mrefresh;
                }
                break;
            }
        }

        /* Second pass on target monitor: pick requested mode */
        if (is_target) {
            g_variant_iter_init(&mode_iter, modes_v);
            while (g_variant_iter_next(&mode_iter, "(&siidd@ad@a{sv})",
                                       &mode_id, &mw, &mh, &mrefresh, &pref_scale,
                                       &scales_v, &mode_props_v)) {
                (void)pref_scale;
                if (exact_mode_id && exact_mode_id[0]) {
                    if (mode_id && strcmp(mode_id, exact_mode_id) == 0) {
                        snprintf(chosen_mode_id, sizeof(chosen_mode_id), "%s", mode_id);
                        chosen_mw = mw;
                        chosen_mh = mh;
                        g_variant_unref(scales_v);
                        g_variant_unref(mode_props_v);
                        break;
                    }
                } else if (mode_id && mw == want_mw && mh == want_mh) {
                    bool scale_ok = false;
                    gdouble exact_scale_val = want_scale;
                    GVariantIter sc_iter;
                    g_variant_iter_init(&sc_iter, scales_v);
                    gdouble sc_val = 0.0;
                    while (g_variant_iter_next(&sc_iter, "d", &sc_val)) {
                        if (fabs(sc_val - want_scale) < 0.05) {
                            scale_ok = true;
                            exact_scale_val = sc_val;
                            break;
                        }
                    }
                    if (scale_ok) {
                        gboolean is_pref = FALSE;
                        g_variant_lookup(mode_props_v, "is-preferred", "b", &is_pref);
                        double pref_hz = (target_cur_hz >= 50.0 && target_cur_hz <= 65.0) ? target_cur_hz : 60.0;
                        double score = -fabs(mrefresh - pref_hz);
                        if (mrefresh >= 50.0) score += 50.0;
                        if (is_pref) score += 5.0;
                        if (score > best_score) {
                            best_score = score;
                            snprintf(chosen_mode_id, sizeof(chosen_mode_id), "%s", mode_id);
                            chosen_scale = exact_scale_val;
                            chosen_mw = mw;
                            chosen_mh = mh;
                        }
                    }
                }
                g_variant_unref(scales_v);
                g_variant_unref(mode_props_v);
            }
        }

        if (pm->connector[0]) {
            phys_n++;
        }
        g_variant_unref(spec_v);
        g_variant_unref(modes_v);
        g_variant_unref(mprops_v);
    }

    if (!chosen_mode_id[0] || !cur_target_mode_id[0]) {
        g_variant_unref(monitors_v);
        g_variant_unref(logical_v);
        g_variant_unref(props_v);
        g_variant_unref(ret);
        g_object_unref(conn);
        return -1;
    }

    /* No-op check if already at exact target mode & scale */
    if (strcmp(chosen_mode_id, cur_target_mode_id) == 0 &&
        fabs(chosen_scale - cur_scale) < 0.05) {
        if (is_restore) {
            pthread_mutex_lock(&g_mutter_mode_mu);
            mutter_saved_mode_t *sv = find_saved_mode_locked(display_id, false);
            if (sv) sv->active = false;
            pthread_mutex_unlock(&g_mutter_mode_mu);
        }
        g_variant_unref(monitors_v);
        g_variant_unref(logical_v);
        g_variant_unref(props_v);
        g_variant_unref(ret);
        g_object_unref(conn);
        return 0;
    }

    int32_t old_lw = (int32_t)lround((double)(rotated ? old_target_mh : old_target_mw) /
                                     (cur_scale > 0.1 ? cur_scale : 1.0));
    int32_t old_lh = (int32_t)lround((double)(rotated ? old_target_mw : old_target_mh) /
                                     (cur_scale > 0.1 ? cur_scale : 1.0));
    int32_t new_lw = (int32_t)lround((double)(rotated ? chosen_mh : chosen_mw) /
                                     (chosen_scale > 0.1 ? chosen_scale : 1.0));
    int32_t new_lh = (int32_t)lround((double)(rotated ? chosen_mw : chosen_mh) /
                                     (chosen_scale > 0.1 ? chosen_scale : 1.0));

    /* 3. Build ApplyMonitorsConfig logical_monitors payload */
    GVariantBuilder lm_builder;
    g_variant_builder_init(&lm_builder, G_VARIANT_TYPE("a(iiduba(ssa{sv}))"));

    {
        GVariantIter log_iter;
        g_variant_iter_init(&log_iter, logical_v);
        gint32 lx = 0, ly = 0;
        gdouble lscale = 1.0;
        guint32 ltransform = 0;
        gboolean lprimary = FALSE;
        GVariant *assoc_v = NULL;
        GVariant *lprops_v = NULL;
        while (g_variant_iter_next(&log_iter, "(iidub@a(ssss)@a{sv})",
                                   &lx, &ly, &lscale, &ltransform, &lprimary,
                                   &assoc_v, &lprops_v)) {
            bool group_has_target = false;
            GVariantIter assoc_iter;
            g_variant_iter_init(&assoc_iter, assoc_v);
            const char *aconn = "", *avend = "", *aprod = "", *aser = "";
            while (g_variant_iter_next(&assoc_iter, "(&s&s&s&s)", &aconn, &avend, &aprod, &aser)) {
                if (strcmp(aconn, display_id) == 0) {
                    group_has_target = true;
                    break;
                }
            }

            gint32 out_lx = lx;
            gint32 out_ly = ly;
            gdouble out_scale = group_has_target ? chosen_scale : lscale;
            if (!group_has_target) {
                if (old_lw > 0 && lx >= target_lx + old_lw) {
                    out_lx += (new_lw - old_lw);
                }
                if (old_lh > 0 && ly >= target_ly + old_lh) {
                    out_ly += (new_lh - old_lh);
                }
            }

            GVariantBuilder mon_cfg_builder;
            g_variant_builder_init(&mon_cfg_builder, G_VARIANT_TYPE("a(ssa{sv})"));
            g_variant_iter_init(&assoc_iter, assoc_v);
            while (g_variant_iter_next(&assoc_iter, "(&s&s&s&s)", &aconn, &avend, &aprod, &aser)) {
                const char *use_mode = NULL;
                if (strcmp(aconn, display_id) == 0) {
                    use_mode = chosen_mode_id;
                } else {
                    for (size_t i = 0; i < phys_n; ++i) {
                        if (strcmp(phys[i].connector, aconn) == 0 && phys[i].has_current_mode) {
                            use_mode = phys[i].cur_mode_id;
                            break;
                        }
                    }
                }
                if (use_mode && use_mode[0]) {
                    GVariantBuilder empty_mprops;
                    g_variant_builder_init(&empty_mprops, G_VARIANT_TYPE("a{sv}"));
                    g_variant_builder_add(&mon_cfg_builder, "(ssa{sv})",
                                          aconn, use_mode, &empty_mprops);
                }
            }

            g_variant_builder_add(&lm_builder, "(iiduba(ssa{sv}))",
                                  out_lx, out_ly, out_scale, ltransform, lprimary,
                                  &mon_cfg_builder);

            g_variant_unref(assoc_v);
            g_variant_unref(lprops_v);
        }
    }

    GVariantBuilder top_props;
    g_variant_builder_init(&top_props, G_VARIANT_TYPE("a{sv}"));

    /* method = 1 (TEMPORARY): applies immediately with zero GNOME confirmation dialog */
    GVariant *apply_ret = g_dbus_connection_call_sync(
        conn,
        "org.gnome.Mutter.DisplayConfig",
        "/org/gnome/Mutter/DisplayConfig",
        "org.gnome.Mutter.DisplayConfig",
        "ApplyMonitorsConfig",
        g_variant_new("(uua(iiduba(ssa{sv}))a{sv})",
                      serial, 1U, &lm_builder, &top_props),
        NULL,
        G_DBUS_CALL_FLAGS_NONE,
        3000,
        NULL,
        &err);

    bool ok = (apply_ret != NULL);
    if (apply_ret) g_variant_unref(apply_ret);
    if (err) g_error_free(err);

    if (ok) {
        pthread_mutex_lock(&g_mutter_mode_mu);
        mutter_saved_mode_t *sv = find_saved_mode_locked(display_id, !is_restore);
        if (sv) {
            if (is_restore) {
                sv->active = false;
            } else {
                bool had_owned = sv->active &&
                                 strcmp(sv->applied_mode_id, cur_target_mode_id) == 0 &&
                                 fabs(sv->applied_scale - cur_scale) <= 0.05;
                if (!had_owned) {
                    snprintf(sv->orig_mode_id, sizeof(sv->orig_mode_id), "%s", cur_target_mode_id);
                    sv->orig_scale = cur_scale;
                }
                snprintf(sv->applied_mode_id, sizeof(sv->applied_mode_id), "%s", chosen_mode_id);
                sv->applied_scale = chosen_scale;
                sv->active = !(strcmp(sv->orig_mode_id, sv->applied_mode_id) == 0 &&
                               fabs(sv->orig_scale - sv->applied_scale) <= 0.05);
            }
        }
        pthread_mutex_unlock(&g_mutter_mode_mu);

        /* Keep active Portal ScreenCast stream logical size in sync for fallback input */
        pthread_mutex_lock(&g_portal.mu);
        if (g_portal.session_open) {
            for (size_t i = 0; i < g_portal.stream_count; ++i) {
                if (g_portal.streams[i].source_type == 4U) continue;
                if (!g_portal.streams[i].id[0] ||
                    strcmp(g_portal.streams[i].id, display_id) == 0 ||
                    g_portal.stream_count == 1) {
                    g_portal.streams[i].pixel_w = rotated ? chosen_mh : chosen_mw;
                    g_portal.streams[i].pixel_h = rotated ? chosen_mw : chosen_mh;
                    g_portal.streams[i].logical_w = new_lw;
                    g_portal.streams[i].logical_h = new_lh;
                    g_portal.streams[i].has_size = true;
                }
            }
        }
        pthread_mutex_unlock(&g_portal.mu);
    }

    g_variant_unref(monitors_v);
    g_variant_unref(logical_v);
    g_variant_unref(props_v);
    g_variant_unref(ret);
    g_object_unref(conn);
    return ok ? 0 : -1;
}

int tr_portal_set_display_mode(const char *display_id, int logical_w, int logical_h, bool hidpi) {
    return mutter_apply_mode_internal(display_id, NULL, logical_w, logical_h,
                                      hidpi ? 2.0 : 1.0, false);
}

int tr_portal_restore_display_mode(const char *display_id) {
    if (!display_id || !display_id[0]) return -1;
    char orig_id[96] = {0};
    double orig_scale = 1.0;
    pthread_mutex_lock(&g_mutter_mode_mu);
    mutter_saved_mode_t *sv = find_saved_mode_locked(display_id, false);
    if (!sv || !sv->active || !sv->orig_mode_id[0]) {
        pthread_mutex_unlock(&g_mutter_mode_mu);
        return 0;
    }
    snprintf(orig_id, sizeof(orig_id), "%s", sv->orig_mode_id);
    orig_scale = sv->orig_scale;
    pthread_mutex_unlock(&g_mutter_mode_mu);

    return mutter_apply_mode_internal(display_id, orig_id, 0, 0, orig_scale, true);
}

bool tr_portal_is_available(void) {
    static atomic_int cached = -1;
    int cur = atomic_load(&cached);
    if (cur >= 0) return cur == 1;

    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!conn) {
        if (err) g_error_free(err);
        atomic_store(&cached, 0);
        return false;
    }

    GVariant *ret = g_dbus_connection_call_sync(
        conn,
        TR_PORTAL_BUS_NAME,
        TR_PORTAL_OBJ_PATH,
        "org.freedesktop.DBus.Properties",
        "Get",
        g_variant_new("(ss)", TR_PORTAL_IFACE_SC, "version"),
        G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NONE,
        1500,
        NULL,
        &err);
    bool ok = (ret != NULL);
    if (ret) g_variant_unref(ret);
    if (err) g_error_free(err);
    g_object_unref(conn);
    atomic_store(&cached, ok ? 1 : 0);
    return ok;
}

int tr_portal_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) {
        return -1;
    }

    int count = list_displays_mutter_dbus(out, max_out);
    if (count <= 0) {
        count = list_displays_wayland_fallback(out, max_out);
        if (count < 0) count = 0;
    }

    tr_display_t vdisp;
    if (count < max_out && tr_portal_has_headless(&vdisp)) {
        bool already = false;
        for (int i = 0; i < count; ++i) {
            if (strcmp(out[i].id, vdisp.id) == 0) {
                already = true;
                break;
            }
        }
        if (!already) {
            if (count == 0) vdisp.primary = true;
            out[count++] = vdisp;
        }
    }

    return count;
}

#else /* !TAILREMOTE_HAS_PORTAL */

bool tr_portal_is_available(void) {
    return false;
}

int tr_portal_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;
    return list_displays_wayland_fallback(out, max_out);
}

int tr_portal_list_display_modes(const char *display_id, tr_display_mode_t *out, int max_out) {
    (void)display_id; (void)out; (void)max_out;
    return 0;
}

int tr_portal_set_display_mode(const char *display_id, int logical_w, int logical_h, bool hidpi) {
    (void)display_id; (void)logical_w; (void)logical_h; (void)hidpi;
    return -1;
}

int tr_portal_restore_display_mode(const char *display_id) {
    (void)display_id;
    return -1;
}

#endif /* TAILREMOTE_HAS_PORTAL */
