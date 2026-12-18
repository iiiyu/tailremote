#pragma once

#include "tr_portal.h"

#ifdef TAILREMOTE_HAS_PORTAL

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib.h>
#include <pthread.h>
#include <stdatomic.h>

#ifdef TAILREMOTE_HAS_LIBEI
#include <libei.h>
#endif

#define TR_PORTAL_BUS_NAME        "org.freedesktop.portal.Desktop"
#define TR_PORTAL_OBJ_PATH        "/org/freedesktop/portal/desktop"
#define TR_PORTAL_IFACE_RD        "org.freedesktop.portal.RemoteDesktop"
#define TR_PORTAL_IFACE_SC        "org.freedesktop.portal.ScreenCast"
#define TR_PORTAL_IFACE_CLIP      "org.freedesktop.portal.Clipboard"
#define TR_PORTAL_IFACE_REQ       "org.freedesktop.portal.Request"
#define TR_PORTAL_IFACE_SESS      "org.freedesktop.portal.Session"

#define TR_PORTAL_MAX_STREAMS     16
#define TR_PORTAL_MAX_CLIP_MIMES  16
#define TR_PORTAL_CLIP_MAX_BYTES  (16U * 1024U * 1024U)

#ifdef TAILREMOTE_HAS_LIBEI
#define TR_EI_MAX_DEVICES 8

typedef struct {
    struct ei_device *dev;
    bool              resumed;
    bool              emulating;
    bool              has_abs;
    bool              has_rel;
    bool              has_btn;
    bool              has_scroll;
    bool              has_kbd;
} tr_ei_dev_entry_t;
#endif

typedef struct {
    pthread_mutex_t  mu;
    bool             loop_started;
    pthread_t        loop_thread;
    GMainContext    *gctx;
    GMainLoop       *gloop;
    GDBusConnection *conn;
    pthread_mutex_t  loop_ready_mu;
    pthread_cond_t   loop_ready_cv;
    bool             loop_ready;
    bool             loop_failed;

    /* Active Portal session state (guarded by mu) */
    bool             session_open;
    bool             has_physical_source;
    bool             has_virtual_source;
    int              ref_count;
    char             session_handle[256];
    int              pw_remote_fd;
    uint32_t         granted_devices;
    bool             clipboard_enabled;
    guint            sub_closed_id;
    guint            sub_clip_owner_id;
    guint            sub_clip_transfer_id;

    size_t             stream_count;
    tr_portal_stream_t streams[TR_PORTAL_MAX_STREAMS];

    /* Virtual headless display configuration (guarded by mu) */
    bool         vdisp_active;
    tr_display_t vdisp;

    /* Clipboard state (guarded by clip_mu) */
    pthread_mutex_t clip_mu;
    bool            clip_self_owner;
    size_t          clip_peer_mime_count;
    char            clip_peer_mimes[TR_PORTAL_MAX_CLIP_MIMES][128];
    char            clip_out_mime[128];
    uint8_t        *clip_out_data;
    size_t          clip_out_len;

    /* Input state (guarded by input_mu) */
    pthread_mutex_t input_mu;
    uint32_t        held_buttons;
    uint64_t        pressed_keys[4]; /* 256-bit evdev keystate */
    double          last_norm_x;
    double          last_norm_y;
#ifdef TAILREMOTE_HAS_LIBEI
    struct ei        *ei;
    struct ei_seat   *ei_seat;
    uint32_t          ei_seq;
    tr_ei_dev_entry_t ei_devs[TR_EI_MAX_DEVICES];
#endif
} tr_portal_mgr_t;

extern tr_portal_mgr_t g_portal;

bool tr_portal_ensure_bus_loop_locked(void);
bool tr_portal_open_session_locked(bool want_virtual);
void tr_portal_close_session_locked(void);

bool tr_portal_match_stream_locked(const char *display_id,
                                   const tr_display_t *phys_list, int phys_count,
                                   tr_portal_stream_t *out);

/* Input subsystem hooks called under g_portal.mu during session open/close */
void tr_portal_input_setup_locked(void);
void tr_portal_input_teardown_locked(void);

/* Clipboard subsystem hooks */
void tr_portal_clipboard_subscribe_locked(void);
void tr_portal_clipboard_unsubscribe_locked(void);
void tr_portal_clipboard_reset(void);

#endif /* TAILREMOTE_HAS_PORTAL */
