#pragma once

#include "tr_capture.h"
#include "tr_input.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t pw_node_id;
    uint32_t source_type; /* 1=MONITOR, 2=WINDOW, 4=VIRTUAL */
    int32_t x;
    int32_t y;
    int32_t logical_w;
    int32_t logical_h;
    int32_t pixel_w;
    int32_t pixel_h;
    int32_t refresh_hz;
    bool has_pos;
    bool has_size;
    char id[64];
    char mapping_id[128];
} tr_portal_stream_t;

/* True when running inside an active Hyprland compositor session. */
bool tr_portal_is_hyprland(void);

/* True when XDG Desktop Portal ScreenCast + RemoteDesktop is reachable on session D-Bus. */
bool tr_portal_is_available(void);

/* Enumerate active displays via Mutter DisplayConfig (with Wayland wl_output fallback)
 * plus any active Portal virtual headless display. Never triggers permission dialogs. */
int tr_portal_list_displays(tr_display_t *out, int max_out);

/* Ensure an active unified XDG Desktop Portal session (RemoteDesktop + ScreenCast + Clipboard).
 * Increments active session consumer refcount on success; call tr_portal_release_session() when done.
 * Returns >= 0 dup'd PipeWire remote FD on success (caller closes or passes to pw_context_connect_fd),
 * and fills *stream_out for display_id (NULL/"" = primary). Returns -1 on error. */
int tr_portal_acquire_stream(const char *display_id, tr_portal_stream_t *stream_out);

/* Decrement consumer refcount; tears down Portal session when last consumer & virtual display close. */
void tr_portal_release_session(void);

/* Virtual headless display lifecycle on GNOME / XDG Desktop Portal (ScreenCast VIRTUAL source). */
int tr_portal_ensure_headless(int width, int height, int fps, float scale,
                              char *out_name, size_t out_cap);
int tr_portal_remove_headless(const char *name);
bool tr_portal_has_headless(tr_display_t *out_disp);

/* Physical / VM monitor mode enumeration, temporary resolution/scale switching, and restore
 * via org.gnome.Mutter.DisplayConfig (GetCurrentState + ApplyMonitorsConfig method=1). */
int tr_portal_list_display_modes(const char *display_id, tr_display_mode_t *out, int max_out);
int tr_portal_set_display_mode(const char *display_id, int logical_w, int logical_h, bool hidpi);
int tr_portal_restore_display_mode(const char *display_id);

/* Input injection over libei (ConnectToEIS) with Portal D-Bus Notify* fallback. */
void tr_portal_input_mouse_move(const char *display_id, double norm_x, double norm_y);
void tr_portal_input_mouse_button(const char *display_id, uint32_t button_index, bool down);
void tr_portal_input_mouse_wheel(const char *display_id, double dx, double dy);
void tr_portal_input_key(const char *display_id, uint32_t evdev_keycode, bool down, uint8_t mods);
void tr_portal_input_release_all(void);

/* Bidirectional clipboard via org.freedesktop.portal.Clipboard on the active Portal session.
 * Returns 0 on success, -1 if unavailable or no active session with clipboard permission. */
int tr_portal_clipboard_read(char *mime_out, size_t mime_cap, uint8_t **data_out, size_t *len_out);
int tr_portal_clipboard_write(const char *mime, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
