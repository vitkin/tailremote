#include "tr_input.h"
#include "tr_input_backend.h"
#include "tr_input_keys.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

#define TR_INPUT_MAX_OUTPUTS 16

typedef struct tr_input_output {
    bool in_use;
    struct tr_input_hypr *owner;
    uint32_t global_name;
    uint32_t version;
    struct wl_output *output;
    char name[64];
} tr_input_output_t;

static void destroy_output_proxy(tr_input_output_t *e) {
    if (!e || !e->output) {
        return;
    }
    if (e->version >= 3u) {
        wl_output_release(e->output);
    } else {
        wl_output_destroy(e->output);
    }
    e->output = NULL;
    e->version = 0u;
}

struct tr_input_hypr {
    pthread_mutex_t lock;

    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_seat *seat;
    struct wl_compositor *compositor;

    struct zwlr_virtual_pointer_manager_v1 *vptr_mgr;
    uint32_t vptr_mgr_version;
    struct zwlr_virtual_pointer_v1 *vptr;

    tr_input_output_t outputs[TR_INPUT_MAX_OUTPUTS];
    char target_output_name[64];
    bool bound_to_output;
    uint32_t bound_output_global;
    bool outputs_dirty;
    bool new_output_added;

    struct zwp_virtual_keyboard_manager_v1 *vkbd_mgr;
    struct zwp_virtual_keyboard_v1 *vkbd;

    struct zwp_idle_inhibit_manager_v1 *idle_mgr;
    struct wl_surface *idle_surface;
    struct zwp_idle_inhibitor_v1 *idle_inhibitor;

    uint32_t held_buttons;      /* bitmask by DOM button_index (0..4) */
    uint64_t pressed_keys[4];   /* bitset for Linux evdev keycodes 0..255 */
    uint32_t mods_depressed;
    uint32_t mods_locked;
};

/*
 * US/evdev XKB keymap (xkb_keycode = evdev_keycode + 8),
 * uploaded via memfd_create on virtual keyboard creation.
 */
static const char k_us_evdev_keymap[] =
"xkb_keymap {\n"
"xkb_keycodes \"evdev+aliases(qwerty)\" {\n"
"    minimum = 8;\n"
"    maximum = 255;\n"
"    <ESC>  = 9;\n"
"    <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14;\n"
"    <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19;\n"
"    <AE11> = 20; <AE12> = 21; <BKSP> = 22; <TAB>  = 23;\n"
"    <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28;\n"
"    <AD06> = 29; <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33;\n"
"    <AD11> = 34; <AD12> = 35; <RTRN> = 36; <LCTL> = 37;\n"
"    <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42;\n"
"    <AC06> = 43; <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47;\n"
"    <AC11> = 48; <TLDE> = 49; <LFSH> = 50; <BKSL> = 51;\n"
"    <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56;\n"
"    <AB06> = 57; <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61;\n"
"    <RTSH> = 62; <KPMU> = 63; <LALT> = 64; <SPCE> = 65; <CAPS> = 66;\n"
"    <FK01> = 67; <FK02> = 68; <FK03> = 69; <FK04> = 70; <FK05> = 71;\n"
"    <FK06> = 72; <FK07> = 73; <FK08> = 74; <FK09> = 75; <FK10> = 76;\n"
"    <NMLK> = 77; <SCLK> = 78;\n"
"    <KP7>  = 79; <KP8>  = 80; <KP9>  = 81; <KPSU> = 82;\n"
"    <KP4>  = 83; <KP5>  = 84; <KP6>  = 85; <KPAD> = 86;\n"
"    <KP1>  = 87; <KP2>  = 88; <KP3>  = 89; <KP0>  = 90; <KPDL> = 91;\n"
"    <LSGT> = 94; <FK11> = 95; <FK12> = 96;\n"
"    <KPEN> = 104; <RCTL> = 105; <KPDV> = 106; <PRSC> = 107; <RALT> = 108;\n"
"    <HOME> = 110; <UP>   = 111; <PGUP> = 112; <LEFT> = 113; <RGHT> = 114;\n"
"    <END>  = 115; <DOWN> = 116; <PGDN> = 117; <INS>  = 118; <DELE> = 119;\n"
"    <MUTE> = 121; <VOL-> = 122; <VOL+> = 123; <KPEQ> = 125; <PAUS> = 127;\n"
"    <KPCO> = 129;\n"
"    <LWIN> = 133; <RWIN> = 134; <COMP> = 135;\n"
"    <FK13> = 191; <FK14> = 192; <FK15> = 193; <FK16> = 194;\n"
"    <FK17> = 195; <FK18> = 196; <FK19> = 197; <FK20> = 198;\n"
"    <FK21> = 199; <FK22> = 200; <FK23> = 201; <FK24> = 202;\n"
"};\n"
"xkb_types \"complete\" {\n"
"    virtual_modifiers NumLock,Alt,Super;\n"
"    type \"ONE_LEVEL\" {\n"
"        modifiers= none;\n"
"        level_name[Level1]= \"Any\";\n"
"    };\n"
"    type \"TWO_LEVEL\" {\n"
"        modifiers= Shift;\n"
"        map[Shift]= Level2;\n"
"        level_name[Level1]= \"Base\";\n"
"        level_name[Level2]= \"Shift\";\n"
"    };\n"
"    type \"ALPHABETIC\" {\n"
"        modifiers= Shift+Lock;\n"
"        map[Shift]= Level2;\n"
"        map[Lock]= Level2;\n"
"        level_name[Level1]= \"Base\";\n"
"        level_name[Level2]= \"Caps\";\n"
"    };\n"
"    type \"KEYPAD\" {\n"
"        modifiers= Shift+NumLock;\n"
"        map[Shift]= Level2;\n"
"        map[NumLock]= Level2;\n"
"        level_name[Level1]= \"Base\";\n"
"        level_name[Level2]= \"Number\";\n"
"    };\n"
"};\n"
"xkb_compatibility \"complete\" {\n"
"    virtual_modifiers NumLock,Alt,Super;\n"
"    interpret Shift_L+AnyOf(all) { action= SetMods(modifiers=Shift); };\n"
"    interpret Shift_R+AnyOf(all) { action= SetMods(modifiers=Shift); };\n"
"    interpret Control_L+AnyOf(all) { action= SetMods(modifiers=Control); };\n"
"    interpret Control_R+AnyOf(all) { action= SetMods(modifiers=Control); };\n"
"    interpret Alt_L+AnyOf(all) { action= SetMods(modifiers=Mod1); };\n"
"    interpret Alt_R+AnyOf(all) { action= SetMods(modifiers=Mod1); };\n"
"    interpret Super_L+AnyOf(all) { action= SetMods(modifiers=Mod4); };\n"
"    interpret Super_R+AnyOf(all) { action= SetMods(modifiers=Mod4); };\n"
"    interpret Caps_Lock+AnyOf(all) { action= LockMods(modifiers=Lock); };\n"
"    interpret Num_Lock+AnyOf(all) { action= LockMods(modifiers=Mod2); };\n"
"};\n"
"xkb_symbols \"pc+us+inet(evdev)\" {\n"
"    name[group1]=\"English (US)\";\n"
"    key <ESC>  { [ Escape ] };\n"
"    key <AE01> { [ 1, exclam ] };\n"
"    key <AE02> { [ 2, at ] };\n"
"    key <AE03> { [ 3, numbersign ] };\n"
"    key <AE04> { [ 4, dollar ] };\n"
"    key <AE05> { [ 5, percent ] };\n"
"    key <AE06> { [ 6, asciicircum ] };\n"
"    key <AE07> { [ 7, ampersand ] };\n"
"    key <AE08> { [ 8, asterisk ] };\n"
"    key <AE09> { [ 9, parenleft ] };\n"
"    key <AE10> { [ 0, parenright ] };\n"
"    key <AE11> { [ minus, underscore ] };\n"
"    key <AE12> { [ equal, plus ] };\n"
"    key <BKSP> { [ BackSpace ] };\n"
"    key <TAB>  { [ Tab, ISO_Left_Tab ] };\n"
"    key <AD01> { [ q, Q ] };\n"
"    key <AD02> { [ w, W ] };\n"
"    key <AD03> { [ e, E ] };\n"
"    key <AD04> { [ r, R ] };\n"
"    key <AD05> { [ t, T ] };\n"
"    key <AD06> { [ y, Y ] };\n"
"    key <AD07> { [ u, U ] };\n"
"    key <AD08> { [ i, I ] };\n"
"    key <AD09> { [ o, O ] };\n"
"    key <AD10> { [ p, P ] };\n"
"    key <AD11> { [ bracketleft, braceleft ] };\n"
"    key <AD12> { [ bracketright, braceright ] };\n"
"    key <RTRN> { [ Return ] };\n"
"    key <LCTL> { [ Control_L ] };\n"
"    key <AC01> { [ a, A ] };\n"
"    key <AC02> { [ s, S ] };\n"
"    key <AC03> { [ d, D ] };\n"
"    key <AC04> { [ f, F ] };\n"
"    key <AC05> { [ g, G ] };\n"
"    key <AC06> { [ h, H ] };\n"
"    key <AC07> { [ j, J ] };\n"
"    key <AC08> { [ k, K ] };\n"
"    key <AC09> { [ l, L ] };\n"
"    key <AC10> { [ semicolon, colon ] };\n"
"    key <AC11> { [ apostrophe, quotedbl ] };\n"
"    key <TLDE> { [ grave, asciitilde ] };\n"
"    key <LFSH> { [ Shift_L ] };\n"
"    key <BKSL> { [ backslash, bar ] };\n"
"    key <AB01> { [ z, Z ] };\n"
"    key <AB02> { [ x, X ] };\n"
"    key <AB03> { [ c, C ] };\n"
"    key <AB04> { [ v, V ] };\n"
"    key <AB05> { [ b, B ] };\n"
"    key <AB06> { [ n, N ] };\n"
"    key <AB07> { [ m, M ] };\n"
"    key <AB08> { [ comma, less ] };\n"
"    key <AB09> { [ period, greater ] };\n"
"    key <AB10> { [ slash, question ] };\n"
"    key <RTSH> { [ Shift_R ] };\n"
"    key <KPMU> { [ KP_Multiply ] };\n"
"    key <LALT> { [ Alt_L ] };\n"
"    key <SPCE> { [ space ] };\n"
"    key <CAPS> { [ Caps_Lock ] };\n"
"    key <FK01> { [ F1 ] }; key <FK02> { [ F2 ] }; key <FK03> { [ F3 ] };\n"
"    key <FK04> { [ F4 ] }; key <FK05> { [ F5 ] }; key <FK06> { [ F6 ] };\n"
"    key <FK07> { [ F7 ] }; key <FK08> { [ F8 ] }; key <FK09> { [ F9 ] };\n"
"    key <FK10> { [ F10 ] }; key <FK11> { [ F11 ] }; key <FK12> { [ F12 ] };\n"
"    key <FK13> { [ F13 ] }; key <FK14> { [ F14 ] }; key <FK15> { [ F15 ] };\n"
"    key <FK16> { [ F16 ] }; key <FK17> { [ F17 ] }; key <FK18> { [ F18 ] };\n"
"    key <FK19> { [ F19 ] }; key <FK20> { [ F20 ] }; key <FK21> { [ F21 ] };\n"
"    key <FK22> { [ F22 ] }; key <FK23> { [ F23 ] }; key <FK24> { [ F24 ] };\n"
"    key <NMLK> { [ Num_Lock ] };\n"
"    key <SCLK> { [ Scroll_Lock ] };\n"
"    key <KP7>  { type=\"KEYPAD\", [ KP_Home, KP_7 ] };\n"
"    key <KP8>  { type=\"KEYPAD\", [ KP_Up, KP_8 ] };\n"
"    key <KP9>  { type=\"KEYPAD\", [ KP_Prior, KP_9 ] };\n"
"    key <KPSU> { [ KP_Subtract ] };\n"
"    key <KP4>  { type=\"KEYPAD\", [ KP_Left, KP_4 ] };\n"
"    key <KP5>  { type=\"KEYPAD\", [ KP_Begin, KP_5 ] };\n"
"    key <KP6>  { type=\"KEYPAD\", [ KP_Right, KP_6 ] };\n"
"    key <KPAD> { [ KP_Add ] };\n"
"    key <KP1>  { type=\"KEYPAD\", [ KP_End, KP_1 ] };\n"
"    key <KP2>  { type=\"KEYPAD\", [ KP_Down, KP_2 ] };\n"
"    key <KP3>  { type=\"KEYPAD\", [ KP_Next, KP_3 ] };\n"
"    key <KP0>  { type=\"KEYPAD\", [ KP_Insert, KP_0 ] };\n"
"    key <KPDL> { type=\"KEYPAD\", [ KP_Delete, KP_Decimal ] };\n"
"    key <LSGT> { [ less, greater ] };\n"
"    key <KPEN> { [ KP_Enter ] };\n"
"    key <RCTL> { [ Control_R ] };\n"
"    key <KPDV> { [ KP_Divide ] };\n"
"    key <PRSC> { [ Print ] };\n"
"    key <RALT> { [ Alt_R ] };\n"
"    key <HOME> { [ Home ] };\n"
"    key <UP>   { [ Up ] };\n"
"    key <PGUP> { [ Prior ] };\n"
"    key <LEFT> { [ Left ] };\n"
"    key <RGHT> { [ Right ] };\n"
"    key <END>  { [ End ] };\n"
"    key <DOWN> { [ Down ] };\n"
"    key <PGDN> { [ Next ] };\n"
"    key <INS>  { [ Insert ] };\n"
"    key <DELE> { [ Delete ] };\n"
"    key <MUTE> { [ XF86AudioMute ] };\n"
"    key <VOL-> { [ XF86AudioLowerVolume ] };\n"
"    key <VOL+> { [ XF86AudioRaiseVolume ] };\n"
"    key <KPEQ> { [ KP_Equal ] };\n"
"    key <PAUS> { [ Pause ] };\n"
"    key <KPCO> { [ KP_Separator ] };\n"
"    key <LWIN> { [ Super_L ] };\n"
"    key <RWIN> { [ Super_R ] };\n"
"    key <COMP> { [ Menu ] };\n"
"    modifier_map Shift   { <LFSH>, <RTSH> };\n"
"    modifier_map Lock    { <CAPS> };\n"
"    modifier_map Control { <LCTL>, <RCTL> };\n"
"    modifier_map Mod1    { <LALT>, <RALT> };\n"
"    modifier_map Mod2    { <NMLK> };\n"
"    modifier_map Mod4    { <LWIN>, <RWIN> };\n"
"};\n"
"};\n";

static uint32_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

static int upload_xkb_keymap(struct zwp_virtual_keyboard_v1 *vkbd) {
    const size_t size = sizeof(k_us_evdev_keymap); /* includes trailing NUL */
    int fd = memfd_create("tailremote-xkb-keymap", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }

    const char *p = k_us_evdev_keymap;
    size_t remaining = size;
    while (remaining > 0) {
        ssize_t n = write(fd, p, remaining);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        p += (size_t)n;
        remaining -= (size_t)n;
    }

    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }

    zwp_virtual_keyboard_v1_keymap(vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                   fd, (uint32_t)size);
    close(fd);
    return 0;
}

static void output_handle_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                                   int32_t pw, int32_t ph, int32_t subpixel,
                                   const char *make, const char *model, int32_t transform) {
    (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_handle_mode(void *data, struct wl_output *o, uint32_t flags,
                               int32_t w, int32_t h, int32_t refresh) {
    (void)data; (void)o; (void)flags; (void)w; (void)h; (void)refresh;
}

static void output_handle_done(void *data, struct wl_output *o) {
    (void)data; (void)o;
}

static void output_handle_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)data; (void)o; (void)factor;
}

static void output_handle_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    tr_input_output_t *entry = (tr_input_output_t *)data;
    if (!entry || !entry->in_use || !entry->owner || !name) {
        return;
    }
    snprintf(entry->name, sizeof(entry->name), "%s", name);
    entry->owner->outputs_dirty = true;
}

static void output_handle_description(void *data, struct wl_output *o, const char *desc) {
    (void)data; (void)o; (void)desc;
}

static const struct wl_output_listener k_output_listener = {
    .geometry    = output_handle_geometry,
    .mode        = output_handle_mode,
    .done        = output_handle_done,
    .scale       = output_handle_scale,
    .name        = output_handle_name,
    .description = output_handle_description,
};

static void release_held_buttons_locked(struct tr_input_hypr *in) {
    if (!in || !in->vptr || in->held_buttons == 0) {
        return;
    }
    const uint32_t ts = now_ms();
    for (uint32_t idx = 0; idx <= 4u; ++idx) {
        if (in->held_buttons & (1u << idx)) {
            const uint32_t code = tr_keys_button_to_evdev(idx);
            if (code != 0) {
                zwlr_virtual_pointer_v1_button(
                    in->vptr, ts, code, WL_POINTER_BUTTON_STATE_RELEASED);
            }
        }
    }
    in->held_buttons = 0;
    zwlr_virtual_pointer_v1_frame(in->vptr);
}

static tr_input_output_t *find_target_output_locked(struct tr_input_hypr *in) {
    if (!in || !in->target_output_name[0]) {
        return NULL;
    }
    for (size_t i = 0; i < TR_INPUT_MAX_OUTPUTS; ++i) {
        tr_input_output_t *e = &in->outputs[i];
        if (e->in_use && e->output && e->name[0] &&
            strcmp(e->name, in->target_output_name) == 0) {
            return e;
        }
    }
    return NULL;
}

static void rebind_virtual_pointer_locked(struct tr_input_hypr *in) {
    if (!in || !in->vptr_mgr) {
        return;
    }

    tr_input_output_t *target =
        (in->vptr_mgr_version >= 2u) ? find_target_output_locked(in) : NULL;
    const bool want_pinned = (target != NULL);
    const uint32_t want_global = target ? target->global_name : 0u;

    if (in->vptr && in->bound_to_output == want_pinned &&
        (!want_pinned || in->bound_output_global == want_global)) {
        return;
    }

    if (in->vptr) {
        release_held_buttons_locked(in);
        zwlr_virtual_pointer_v1_destroy(in->vptr);
        in->vptr = NULL;
        in->bound_to_output = false;
        in->bound_output_global = 0u;
    }

    if (want_pinned) {
        in->vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(
            in->vptr_mgr, in->seat, target->output);
        if (in->vptr) {
            in->bound_to_output = true;
            in->bound_output_global = target->global_name;
        }
    } else {
        in->vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(
            in->vptr_mgr, in->seat);
        in->bound_to_output = false;
        in->bound_output_global = 0u;
    }

    if (in->display) {
        wl_display_flush(in->display);
    }
}

static void sync_wayland_events_locked(struct tr_input_hypr *in, bool force_roundtrip) {
    if (!in || !in->display) {
        return;
    }

    if (force_roundtrip) {
        in->new_output_added = false;
        wl_display_roundtrip(in->display);
        if (in->new_output_added) {
            in->new_output_added = false;
            wl_display_roundtrip(in->display);
        }
        return;
    }

    if (wl_display_prepare_read(in->display) == 0) {
        struct pollfd pfd;
        pfd.fd = wl_display_get_fd(in->display);
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
            if (wl_display_read_events(in->display) == 0) {
                wl_display_dispatch_pending(in->display);
            }
        } else {
            wl_display_cancel_read(in->display);
        }
    } else {
        wl_display_dispatch_pending(in->display);
    }

    if (in->new_output_added) {
        in->new_output_added = false;
        wl_display_roundtrip(in->display);
    }

    if (in->outputs_dirty || !in->vptr) {
        in->outputs_dirty = false;
        rebind_virtual_pointer_locked(in);
    }
}

static void registry_handle_global(void *data, struct wl_registry *registry,
                                   uint32_t name, const char *interface,
                                   uint32_t version) {
    struct tr_input_hypr *in = (struct tr_input_hypr *)data;

    if (strcmp(interface, wl_seat_interface.name) == 0 && !in->seat) {
        uint32_t v = version < 9u ? version : 9u;
        in->seat = (struct wl_seat *)wl_registry_bind(registry, name, &wl_seat_interface, v);
    } else if (strcmp(interface, wl_compositor_interface.name) == 0 && !in->compositor) {
        uint32_t v = version < 4u ? version : 4u;
        in->compositor = (struct wl_compositor *)wl_registry_bind(
            registry, name, &wl_compositor_interface, v);
    } else if (strcmp(interface, zwlr_virtual_pointer_manager_v1_interface.name) == 0 &&
               !in->vptr_mgr) {
        uint32_t v = version < 2u ? version : 2u;
        in->vptr_mgr = (struct zwlr_virtual_pointer_manager_v1 *)wl_registry_bind(
            registry, name, &zwlr_virtual_pointer_manager_v1_interface, v);
        in->vptr_mgr_version = v;
    } else if (strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name) == 0 &&
               !in->vkbd_mgr) {
        in->vkbd_mgr = (struct zwp_virtual_keyboard_manager_v1 *)wl_registry_bind(
            registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1u);
    } else if (strcmp(interface, zwp_idle_inhibit_manager_v1_interface.name) == 0 &&
               !in->idle_mgr) {
        in->idle_mgr = (struct zwp_idle_inhibit_manager_v1 *)wl_registry_bind(
            registry, name, &zwp_idle_inhibit_manager_v1_interface, 1u);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        for (size_t i = 0; i < TR_INPUT_MAX_OUTPUTS; ++i) {
            if (!in->outputs[i].in_use) {
                uint32_t v = version < 4u ? version : 4u;
                tr_input_output_t *e = &in->outputs[i];
                memset(e, 0, sizeof(*e));
                e->in_use = true;
                e->owner = in;
                e->global_name = name;
                e->version = v;
                e->output = (struct wl_output *)wl_registry_bind(
                    registry, name, &wl_output_interface, v);
                if (e->output) {
                    wl_output_add_listener(e->output, &k_output_listener, e);
                    in->new_output_added = true;
                    in->outputs_dirty = true;
                } else {
                    e->in_use = false;
                }
                break;
            }
        }
    }
}

static void registry_handle_global_remove(void *data, struct wl_registry *registry,
                                          uint32_t name) {
    (void)registry;
    struct tr_input_hypr *in = (struct tr_input_hypr *)data;
    if (!in) {
        return;
    }
    for (size_t i = 0; i < TR_INPUT_MAX_OUTPUTS; ++i) {
        tr_input_output_t *e = &in->outputs[i];
        if (e->in_use && e->global_name == name) {
            if (in->bound_to_output && in->bound_output_global == name && in->vptr) {
                release_held_buttons_locked(in);
                zwlr_virtual_pointer_v1_destroy(in->vptr);
                in->vptr = NULL;
                in->bound_to_output = false;
                in->bound_output_global = 0u;
            }
            destroy_output_proxy(e);
            e->in_use = false;
            e->global_name = 0u;
            e->name[0] = '\0';
            in->outputs_dirty = true;
            break;
        }
    }
}

static const struct wl_registry_listener k_registry_listener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

struct tr_input_hypr *hypr_input_create_for_display(const char *display_id) {
    struct tr_input_hypr *in = (struct tr_input_hypr *)calloc(1, sizeof(*in));
    if (!in) {
        return NULL;
    }

    if (display_id && display_id[0]) {
        snprintf(in->target_output_name, sizeof(in->target_output_name), "%s", display_id);
    }

    if (pthread_mutex_init(&in->lock, NULL) != 0) {
        free(in);
        return NULL;
    }

    in->display = wl_display_connect(NULL);
    if (!in->display) {
        pthread_mutex_destroy(&in->lock);
        free(in);
        return NULL;
    }

    in->registry = wl_display_get_registry(in->display);
    if (!in->registry) {
        wl_display_disconnect(in->display);
        pthread_mutex_destroy(&in->lock);
        free(in);
        return NULL;
    }

    wl_registry_add_listener(in->registry, &k_registry_listener, in);
    sync_wayland_events_locked(in, true);
    in->outputs_dirty = false;

    rebind_virtual_pointer_locked(in);

    if (in->vkbd_mgr && in->seat) {
        in->vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(
            in->vkbd_mgr, in->seat);
        if (in->vkbd) {
            if (upload_xkb_keymap(in->vkbd) != 0) {
                zwp_virtual_keyboard_v1_destroy(in->vkbd);
                in->vkbd = NULL;
            }
        }
    }

    wl_display_roundtrip(in->display);
    return in;
}

struct tr_input_hypr *hypr_input_create(void) {
    return hypr_input_create_for_display(NULL);
}

void hypr_input_set_output(struct tr_input_hypr *in, const char *display_id) {
    if (!in) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    if (display_id && display_id[0]) {
        snprintf(in->target_output_name, sizeof(in->target_output_name), "%s", display_id);
    } else {
        in->target_output_name[0] = '\0';
    }
    if (in->display) {
        sync_wayland_events_locked(in, true);
        in->outputs_dirty = false;
        rebind_virtual_pointer_locked(in);
    }
    pthread_mutex_unlock(&in->lock);
}

void hypr_input_release_all(struct tr_input_hypr *in);

void hypr_input_destroy(struct tr_input_hypr *in) {
    if (!in) {
        return;
    }

    hypr_input_release_all(in);

    pthread_mutex_lock(&in->lock);
    if (in->idle_inhibitor) {
        zwp_idle_inhibitor_v1_destroy(in->idle_inhibitor);
        in->idle_inhibitor = NULL;
    }
    if (in->idle_surface) {
        wl_surface_destroy(in->idle_surface);
        in->idle_surface = NULL;
    }
    if (in->vptr) {
        zwlr_virtual_pointer_v1_destroy(in->vptr);
        in->vptr = NULL;
    }
    in->bound_to_output = false;
    in->bound_output_global = 0u;
    for (size_t i = 0; i < TR_INPUT_MAX_OUTPUTS; ++i) {
        if (in->outputs[i].in_use) {
            destroy_output_proxy(&in->outputs[i]);
            in->outputs[i].in_use = false;
        }
    }
    if (in->vkbd) {
        zwp_virtual_keyboard_v1_destroy(in->vkbd);
        in->vkbd = NULL;
    }
    if (in->vptr_mgr) {
        zwlr_virtual_pointer_manager_v1_destroy(in->vptr_mgr);
        in->vptr_mgr = NULL;
    }
    if (in->vkbd_mgr) {
        zwp_virtual_keyboard_manager_v1_destroy(in->vkbd_mgr);
        in->vkbd_mgr = NULL;
    }
    if (in->idle_mgr) {
        zwp_idle_inhibit_manager_v1_destroy(in->idle_mgr);
        in->idle_mgr = NULL;
    }
    if (in->compositor) {
        wl_compositor_destroy(in->compositor);
        in->compositor = NULL;
    }
    if (in->seat) {
        wl_seat_destroy(in->seat);
        in->seat = NULL;
    }
    if (in->registry) {
        wl_registry_destroy(in->registry);
        in->registry = NULL;
    }
    if (in->display) {
        wl_display_flush(in->display);
        wl_display_disconnect(in->display);
        in->display = NULL;
    }
    pthread_mutex_unlock(&in->lock);

    pthread_mutex_destroy(&in->lock);
    free(in);
}

void hypr_input_mouse_move(struct tr_input_hypr *in, double norm_x, double norm_y) {
    if (!in) {
        return;
    }

    if (!isfinite(norm_x)) norm_x = 0.0;
    if (!isfinite(norm_y)) norm_y = 0.0;
    if (norm_x < 0.0) norm_x = 0.0;
    if (norm_x > 1.0) norm_x = 1.0;
    if (norm_y < 0.0) norm_y = 0.0;
    if (norm_y > 1.0) norm_y = 1.0;

    const uint32_t x = (uint32_t)(norm_x * 65535.0 + 0.5);
    const uint32_t y = (uint32_t)(norm_y * 65535.0 + 0.5);

    pthread_mutex_lock(&in->lock);
    sync_wayland_events_locked(in, false);
    if (in->vptr && in->display) {
        zwlr_virtual_pointer_v1_motion_absolute(in->vptr, now_ms(), x, y, 65535u, 65535u);
        zwlr_virtual_pointer_v1_frame(in->vptr);
        wl_display_flush(in->display);
    }
    pthread_mutex_unlock(&in->lock);
}

void hypr_input_mouse_button(struct tr_input_hypr *in, uint32_t button_index, bool down) {
    if (!in || button_index > 4u) {
        return;
    }

    const uint32_t code = tr_keys_button_to_evdev(button_index);
    if (code == 0) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    sync_wayland_events_locked(in, false);
    if (in->vptr && in->display) {
        const uint32_t bit = 1u << button_index;
        if (down) {
            in->held_buttons |= bit;
        } else {
            in->held_buttons &= ~bit;
        }
        zwlr_virtual_pointer_v1_button(
            in->vptr,
            now_ms(),
            code,
            down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        zwlr_virtual_pointer_v1_frame(in->vptr);
        wl_display_flush(in->display);
    }
    pthread_mutex_unlock(&in->lock);
}

void hypr_input_mouse_wheel(struct tr_input_hypr *in, double dx, double dy) {
    if (!in) {
        return;
    }

    if (!isfinite(dx)) dx = 0.0;
    if (!isfinite(dy)) dy = 0.0;
    if (dx == 0.0 && dy == 0.0) {
        return;
    }

    if (dx < -10000.0) dx = -10000.0;
    if (dx >  10000.0) dx =  10000.0;
    if (dy < -10000.0) dy = -10000.0;
    if (dy >  10000.0) dy =  10000.0;

    pthread_mutex_lock(&in->lock);
    sync_wayland_events_locked(in, false);
    if (in->vptr && in->display) {
        const uint32_t ts = now_ms();
        zwlr_virtual_pointer_v1_axis_source(in->vptr, WL_POINTER_AXIS_SOURCE_CONTINUOUS);
        if (dy != 0.0) {
            zwlr_virtual_pointer_v1_axis(in->vptr, ts,
                                         WL_POINTER_AXIS_VERTICAL_SCROLL,
                                         wl_fixed_from_double(dy));
        }
        if (dx != 0.0) {
            zwlr_virtual_pointer_v1_axis(in->vptr, ts,
                                         WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                         wl_fixed_from_double(dx));
        }
        zwlr_virtual_pointer_v1_frame(in->vptr);
        wl_display_flush(in->display);
    }
    pthread_mutex_unlock(&in->lock);
}

void hypr_input_key(struct tr_input_hypr *in, const char *dom_code, bool down, uint8_t mods) {
    if (!in || !dom_code) {
        return;
    }

    const uint32_t keycode = tr_keys_dom_code_to_evdev(dom_code);
    if (keycode == 0) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    if (in->vkbd && in->display) {
        const uint32_t ts = now_ms();
        tr_keys_bitset_set(in->pressed_keys, keycode, down);

        if (down && keycode == TR_KEY_CAPSLOCK) {
            in->mods_locked ^= TR_XKB_MOD_LOCK;
        } else if (down && keycode == TR_KEY_NUMLOCK) {
            in->mods_locked ^= TR_XKB_MOD_MOD2;
        }

        const uint32_t new_depressed = tr_keys_compute_mods(in->pressed_keys, mods, keycode, down);
        const bool is_mod = tr_keys_is_modifier(keycode);

        if (!is_mod && new_depressed != in->mods_depressed) {
            in->mods_depressed = new_depressed;
            zwp_virtual_keyboard_v1_modifiers(in->vkbd, in->mods_depressed, 0u,
                                              in->mods_locked, 0u);
        }

        zwp_virtual_keyboard_v1_key(
            in->vkbd,
            ts,
            keycode,
            down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);

        if (is_mod || keycode == TR_KEY_CAPSLOCK || keycode == TR_KEY_NUMLOCK) {
            in->mods_depressed = new_depressed;
            zwp_virtual_keyboard_v1_modifiers(in->vkbd, in->mods_depressed, 0u,
                                              in->mods_locked, 0u);
        }

        wl_display_flush(in->display);
    }
    pthread_mutex_unlock(&in->lock);
}

void hypr_input_release_all(struct tr_input_hypr *in) {
    if (!in) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    if (in->display) {
        const uint32_t ts = now_ms();
        bool need_flush = false;

        if (in->vptr && in->held_buttons != 0) {
            for (uint32_t idx = 0; idx <= 4u; ++idx) {
                if (in->held_buttons & (1u << idx)) {
                    const uint32_t code = tr_keys_button_to_evdev(idx);
                    if (code != 0) {
                        zwlr_virtual_pointer_v1_button(
                            in->vptr, ts, code, WL_POINTER_BUTTON_STATE_RELEASED);
                    }
                }
            }
            in->held_buttons = 0;
            zwlr_virtual_pointer_v1_frame(in->vptr);
            need_flush = true;
        }

        if (in->vkbd) {
            for (uint32_t keycode = 0; keycode < 256u; ++keycode) {
                if (tr_keys_bitset_get(in->pressed_keys, keycode)) {
                    zwp_virtual_keyboard_v1_key(
                        in->vkbd, ts, keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
                    tr_keys_bitset_set(in->pressed_keys, keycode, false);
                    need_flush = true;
                }
            }
            if (in->mods_depressed != 0 || in->mods_locked != 0) {
                in->mods_depressed = 0;
                in->mods_locked = 0;
                zwp_virtual_keyboard_v1_modifiers(in->vkbd, 0u, 0u, 0u, 0u);
                need_flush = true;
            }
        }

        if (need_flush) {
            wl_display_flush(in->display);
        }
    }
    pthread_mutex_unlock(&in->lock);
}

void hypr_input_set_idle_inhibit(struct tr_input_hypr *in, bool active) {
    if (!in) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    if (in->display && in->idle_mgr && in->compositor) {
        if (active) {
            if (!in->idle_inhibitor) {
                if (!in->idle_surface) {
                    in->idle_surface = wl_compositor_create_surface(in->compositor);
                }
                if (in->idle_surface) {
                    in->idle_inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(
                        in->idle_mgr, in->idle_surface);
                    wl_display_flush(in->display);
                }
            }
        } else {
            if (in->idle_inhibitor) {
                zwp_idle_inhibitor_v1_destroy(in->idle_inhibitor);
                in->idle_inhibitor = NULL;
                wl_display_flush(in->display);
            }
        }
    }
    pthread_mutex_unlock(&in->lock);
}

const tr_input_backend_t tr_input_backend_hypr = {
    .name = "hypr",
    .create = (void *(*)(const char *))hypr_input_create_for_display,
    .set_output = (void (*)(void *, const char *))hypr_input_set_output,
    .destroy = (void (*)(void *))hypr_input_destroy,
    .mouse_move = (void (*)(void *, double, double))hypr_input_mouse_move,
    .mouse_button = (void (*)(void *, uint32_t, bool))hypr_input_mouse_button,
    .mouse_wheel = (void (*)(void *, double, double))hypr_input_mouse_wheel,
    .key = (void (*)(void *, const char *, bool, uint8_t))hypr_input_key,
    .release_all = (void (*)(void *))hypr_input_release_all,
    .set_idle_inhibit = (void (*)(void *, bool))hypr_input_set_idle_inhibit,
};
