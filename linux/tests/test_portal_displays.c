#ifdef NDEBUG
#undef NDEBUG
#endif

#include "portal/tr_portal.h"
#include "tr_capture.h"
#include "tr_settings.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    /* 1. Verify portalRestoreToken round-trip in settings.json without clobbering directNetwork */
    char tmp_path[] = "/tmp/tr_test_portal_settings_XXXXXX";
    int fd = mkstemp(tmp_path);
    assert(fd >= 0);
    close(fd);
    setenv("TAILREMOTE_SETTINGS_PATH", tmp_path, 1);

    tr_direct_settings_t dn_in = {
        .enabled = true,
        .port = 7455,
    };
    snprintf(dn_in.token, sizeof(dn_in.token), "%s", "ABCDEF");
    assert(tr_settings_save_direct(&dn_in));
    assert(tr_settings_save_share_tab_is_direct(true));
    assert(tr_settings_save_portal_token("tok-ubuntu-gnome-50-uuid"));
    assert(tr_settings_save_portal_virtual_token("vtok-ubuntu-headless-uuid"));

    /* Saving direct again must preserve both portalRestoreToken and portalVirtualRestoreToken */
    dn_in.port = 7456;
    assert(tr_settings_save_direct(&dn_in));

    char loaded_tok[128] = {0};
    char loaded_vtok[128] = {0};
    assert(tr_settings_load_portal_token(loaded_tok, sizeof(loaded_tok)));
    assert(strcmp(loaded_tok, "tok-ubuntu-gnome-50-uuid") == 0);
    assert(tr_settings_load_portal_virtual_token(loaded_vtok, sizeof(loaded_vtok)));
    assert(strcmp(loaded_vtok, "vtok-ubuntu-headless-uuid") == 0);
    assert(tr_settings_load_share_tab_is_direct() == true);

    tr_direct_settings_t dn_out;
    tr_settings_load_direct(&dn_out);
    assert(dn_out.enabled == true);
    assert(dn_out.port == 7456);
    assert(strcmp(dn_out.token, "ABCDEF") == 0);

    /* Clearing tokens independently */
    assert(tr_settings_save_portal_token(""));
    assert(!tr_settings_load_portal_token(loaded_tok, sizeof(loaded_tok)));
    assert(tr_settings_load_portal_virtual_token(loaded_vtok, sizeof(loaded_vtok)));
    assert(strcmp(loaded_vtok, "vtok-ubuntu-headless-uuid") == 0);
    assert(tr_settings_save_portal_virtual_token(""));
    assert(!tr_settings_load_portal_virtual_token(loaded_vtok, sizeof(loaded_vtok)));
    unlink(tmp_path);
    char lock_path[128];
    snprintf(lock_path, sizeof(lock_path), "%s.lock", tmp_path);
    unlink(lock_path);
    unsetenv("TAILREMOTE_SETTINGS_PATH");

    /* 2. If a desktop session is active, verify display enumeration + virtual display lifecycle */
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *dbus = getenv("DBUS_SESSION_BUS_ADDRESS");
    if ((wl && wl[0]) || (dbus && dbus[0])) {
        tr_display_t disps[8];
        int n = tr_capture_list_displays(disps, 8);
        printf("[test_portal_displays] session displays=%d, portal=%s, hyprland=%s\n",
               n,
               tr_portal_is_available() ? "yes" : "no",
               tr_portal_is_hyprland() ? "yes" : "no");
        if (n > 0) {
            for (int i = 0; i < n; ++i) {
                printf("  [%d] id=%s name='%s' %dx%d@%dHz scale=%.2f primary=%d\n",
                       i, disps[i].id, disps[i].name,
                       disps[i].width, disps[i].height,
                       disps[i].refresh_hz, (double)disps[i].scale,
                       disps[i].primary ? 1 : 0);
                assert(disps[i].width > 0 && disps[i].height > 0);
            }
        }

        if (!tr_portal_is_hyprland() && tr_portal_is_available()) {
            if (n > 0 && !disps[0].headless) {
                tr_display_mode_t modes[64];
                int mn = tr_capture_list_display_modes(disps[0].id, modes, 64);
                printf("  [%s] available modes=%d\n", disps[0].id, mn);
                assert(mn >= 1);
            }

            char vname[64] = {0};
            int erc = tr_capture_ensure_headless(1920, 1080, 60, 1.0f, vname, sizeof(vname));
            assert(erc == 0);
            assert(strcmp(vname, "TAILREMOTE") == 0);

            tr_display_t vdisps[8];
            int vn = tr_capture_list_displays(vdisps, 8);
            assert(vn == n + 1);
            bool found_virt = false;
            for (int i = 0; i < vn; ++i) {
                if (strcmp(vdisps[i].id, "TAILREMOTE") == 0) {
                    assert(vdisps[i].headless == true);
                    assert(vdisps[i].width == 1920 && vdisps[i].height == 1080);
                    found_virt = true;
                }
            }
            assert(found_virt);

            /* Resize virtual display */
            erc = tr_capture_ensure_headless(2560, 1440, 60, 2.0f, vname, sizeof(vname));
            assert(erc == 0);
            tr_display_t resized;
            assert(tr_portal_has_headless(&resized));
            assert(resized.width == 2560 && resized.height == 1440);

            /* Remove virtual display */
            int rrc = tr_capture_remove_headless("TAILREMOTE");
            assert(rrc == 0);
            assert(!tr_portal_has_headless(NULL));
            assert(tr_capture_list_displays(vdisps, 8) == n);
        }
    }

    printf("[test_portal_displays] PASS\n");
    return 0;
}
