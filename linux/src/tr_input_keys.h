#pragma once

/* Shared DOM -> evdev mapping + modifier tracking for the input backends
 * (Hyprland virtual-pointer/keyboard and portal RemoteDesktop/libei).
 * Keycodes are Linux evdev codes; both backends consume them directly
 * (the Wayland virtual keyboard uploads an evdev XKB keymap, libei
 * expects evdev scan codes). */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Linux evdev mouse button codes (<linux/input-event-codes.h>) */
enum {
    TR_BTN_LEFT   = 0x110,
    TR_BTN_RIGHT  = 0x111,
    TR_BTN_MIDDLE = 0x112,
    TR_BTN_SIDE   = 0x113,
    TR_BTN_EXTRA  = 0x114,
};

/* Standard XKB modifier masks matching the embedded US/evdev keymap */
enum {
    TR_XKB_MOD_SHIFT = 1u << 0,
    TR_XKB_MOD_LOCK  = 1u << 1,
    TR_XKB_MOD_CTRL  = 1u << 2,
    TR_XKB_MOD_MOD1  = 1u << 3, /* Alt */
    TR_XKB_MOD_MOD2  = 1u << 4, /* NumLock */
    TR_XKB_MOD_MOD4  = 1u << 6, /* Super / Meta */
};

/* Linux evdev keycodes for modifier tracking */
enum {
    TR_KEY_LEFTCTRL   = 29,
    TR_KEY_LEFTSHIFT  = 42,
    TR_KEY_RIGHTSHIFT = 54,
    TR_KEY_LEFTALT    = 56,
    TR_KEY_CAPSLOCK   = 58,
    TR_KEY_NUMLOCK    = 69,
    TR_KEY_RIGHTCTRL  = 97,
    TR_KEY_RIGHTALT   = 100,
    TR_KEY_LEFTMETA   = 125,
    TR_KEY_RIGHTMETA  = 126,
};

static inline bool tr_keys_bitset_get(const uint64_t bits[4], uint32_t keycode) {
    if (keycode >= 256) {
        return false;
    }
    return (bits[keycode >> 6] & (1ULL << (keycode & 63u))) != 0;
}

static inline void tr_keys_bitset_set(uint64_t bits[4], uint32_t keycode, bool down) {
    if (keycode >= 256) {
        return;
    }
    uint64_t mask = 1ULL << (keycode & 63u);
    if (down) {
        bits[keycode >> 6] |= mask;
    } else {
        bits[keycode >> 6] &= ~mask;
    }
}

static inline uint32_t tr_keys_button_to_evdev(uint32_t button_index) {
    switch (button_index) {
    case 0: return TR_BTN_LEFT;
    case 1: return TR_BTN_MIDDLE;
    case 2: return TR_BTN_RIGHT;
    case 3: return TR_BTN_SIDE;
    case 4: return TR_BTN_EXTRA;
    default: return 0;
    }
}

static inline uint32_t tr_keys_dom_code_to_evdev(const char *code) {
    if (!code || !code[0]) {
        return 0;
    }

    /* Fast path: KeyA..KeyZ */
    if (strncmp(code, "Key", 3) == 0 && code[3] >= 'A' && code[3] <= 'Z' && code[4] == '\0') {
        static const uint16_t k_letters[26] = {
            30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
            49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
        };
        return k_letters[code[3] - 'A'];
    }

    /* Fast path: Digit0..Digit9 */
    if (strncmp(code, "Digit", 5) == 0 && code[5] >= '0' && code[5] <= '9' && code[6] == '\0') {
        return code[5] == '0' ? 11u : (uint32_t)(2 + (code[5] - '1'));
    }

    /* Fast path: Numpad0..Numpad9 */
    if (strncmp(code, "Numpad", 6) == 0 && code[6] >= '0' && code[6] <= '9' && code[7] == '\0') {
        static const uint16_t k_numpad[10] = {
            82, 79, 80, 81, 75, 76, 77, 71, 72, 73,
        };
        return k_numpad[code[6] - '0'];
    }

    /* Fast path: F1..F24 */
    if (code[0] == 'F' && code[1] >= '1' && code[1] <= '9') {
        int n = 0;
        if (code[2] == '\0') {
            n = code[1] - '0';
        } else if (code[2] >= '0' && code[2] <= '9' && code[3] == '\0') {
            n = (code[1] - '0') * 10 + (code[2] - '0');
        }
        if (n >= 1 && n <= 24) {
            static const uint16_t k_fkeys[24] = {
                59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,
                183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194,
            };
            return k_fkeys[n - 1];
        }
    }

    static const struct {
        const char *name;
        uint16_t keycode;
    } k_table[] = {
        {"Escape",            1},
        {"Minus",             12},
        {"Equal",             13},
        {"Backspace",         14},
        {"Tab",               15},
        {"BracketLeft",       26},
        {"BracketRight",      27},
        {"Enter",             28},
        {"ControlLeft",       29},
        {"Semicolon",         39},
        {"Quote",             40},
        {"Backquote",         41},
        {"ShiftLeft",         42},
        {"Backslash",         43},
        {"IntlHash",          43},
        {"Comma",             51},
        {"Period",            52},
        {"Slash",             53},
        {"ShiftRight",        54},
        {"NumpadMultiply",    55},
        {"AltLeft",           56},
        {"Space",             57},
        {"CapsLock",          58},
        {"NumLock",           69},
        {"ScrollLock",        70},
        {"NumpadSubtract",    74},
        {"NumpadAdd",         78},
        {"NumpadDecimal",     83},
        {"IntlBackslash",     86},
        {"IntlRo",            89},
        {"NumpadEnter",       96},
        {"ControlRight",      97},
        {"NumpadDivide",      98},
        {"PrintScreen",       99},
        {"AltRight",          100},
        {"Home",              102},
        {"ArrowUp",           103},
        {"PageUp",            104},
        {"ArrowLeft",         105},
        {"ArrowRight",        106},
        {"End",               107},
        {"ArrowDown",         108},
        {"PageDown",          109},
        {"Insert",            110},
        {"Delete",            111},
        {"AudioVolumeMute",   113},
        {"AudioVolumeDown",   114},
        {"AudioVolumeUp",     115},
        {"NumpadEqual",       117},
        {"Pause",             119},
        {"NumpadComma",       121},
        {"IntlYen",           124},
        {"MetaLeft",          125},
        {"MetaRight",         126},
        {"ContextMenu",       127},
        {"MediaTrackNext",    163},
        {"MediaPlayPause",    164},
        {"MediaTrackPrevious",165},
        {"MediaStop",         166},
    };

    for (size_t i = 0; i < sizeof(k_table) / sizeof(k_table[0]); ++i) {
        if (strcmp(code, k_table[i].name) == 0) {
            return k_table[i].keycode;
        }
    }
    return 0;
}

static inline bool tr_keys_is_modifier(uint32_t keycode) {
    return keycode == TR_KEY_LEFTSHIFT || keycode == TR_KEY_RIGHTSHIFT ||
           keycode == TR_KEY_LEFTCTRL  || keycode == TR_KEY_RIGHTCTRL  ||
           keycode == TR_KEY_LEFTALT   || keycode == TR_KEY_RIGHTALT   ||
           keycode == TR_KEY_LEFTMETA  || keycode == TR_KEY_RIGHTMETA;
}

/* Depressed-modifier mask (XKB bits) from the pressed-key bitset, merged
 * with the browser's modifier hint for non-modifier key events (and for
 * modifier presses, mirroring the original Hyprland-backend logic). */
static inline uint32_t tr_keys_compute_mods(const uint64_t pressed_keys[4],
                                            uint8_t hint_mods,
                                            uint32_t event_keycode, bool down) {
    uint32_t m = 0;
    if (tr_keys_bitset_get(pressed_keys, TR_KEY_LEFTSHIFT) ||
        tr_keys_bitset_get(pressed_keys, TR_KEY_RIGHTSHIFT)) {
        m |= TR_XKB_MOD_SHIFT;
    }
    if (tr_keys_bitset_get(pressed_keys, TR_KEY_LEFTCTRL) ||
        tr_keys_bitset_get(pressed_keys, TR_KEY_RIGHTCTRL)) {
        m |= TR_XKB_MOD_CTRL;
    }
    if (tr_keys_bitset_get(pressed_keys, TR_KEY_LEFTALT) ||
        tr_keys_bitset_get(pressed_keys, TR_KEY_RIGHTALT)) {
        m |= TR_XKB_MOD_MOD1;
    }
    if (tr_keys_bitset_get(pressed_keys, TR_KEY_LEFTMETA) ||
        tr_keys_bitset_get(pressed_keys, TR_KEY_RIGHTMETA)) {
        m |= TR_XKB_MOD_MOD4;
    }

    /* Merge browser modifier hints (TR_MOD_* from tr_input.h) */
    if (!tr_keys_is_modifier(event_keycode) || down) {
        if (hint_mods & (1u << 0)) m |= TR_XKB_MOD_SHIFT;
        if (hint_mods & (1u << 1)) m |= TR_XKB_MOD_CTRL;
        if (hint_mods & (1u << 2)) m |= TR_XKB_MOD_MOD1;
        if (hint_mods & (1u << 3)) m |= TR_XKB_MOD_MOD4;
    }
    return m;
}
