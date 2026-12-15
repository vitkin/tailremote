#pragma once

/* Unicode codepoint -> evdev keycode mapping for soft-keyboard text input
 * (web/input-touch.js sends {type:"text"} chunks; there are no per-key DOM
 * events for IME-composed text). US layout only, matching the embedded
 * XKB keymap and the DOM-code tables: shifted symbols synthesize a
 * temporary Shift press in the backends. Codepoints with no US-layout key
 * (non-ASCII letters, emoji, ...) return 0 and are skipped by callers. */

#include <stdbool.h>
#include <stdint.h>

static inline uint32_t tr_text_char_to_evdev(uint32_t cp, bool *needs_shift) {
    static const uint16_t k_letters[26] = {
        30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
        49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
    };
    *needs_shift = false;
    if (cp >= 'a' && cp <= 'z') {
        return k_letters[cp - 'a'];
    }
    if (cp >= 'A' && cp <= 'Z') {
        *needs_shift = true;
        return k_letters[cp - 'A'];
    }
    if (cp >= '1' && cp <= '9') {
        return 2u + (cp - '1');
    }
    switch (cp) {
    case '0': return 11;
    case '!': *needs_shift = true; return 2;   /* Digit1 */
    case '@': *needs_shift = true; return 3;   /* Digit2 */
    case '#': *needs_shift = true; return 4;   /* Digit3 */
    case '$': *needs_shift = true; return 5;   /* Digit4 */
    case '%': *needs_shift = true; return 6;   /* Digit5 */
    case '^': *needs_shift = true; return 7;   /* Digit6 */
    case '&': *needs_shift = true; return 8;   /* Digit7 */
    case '*': *needs_shift = true; return 9;   /* Digit8 */
    case '(': *needs_shift = true; return 10;  /* Digit9 */
    case ')': *needs_shift = true; return 11;  /* Digit0 */
    case '-': return 12;
    case '_': *needs_shift = true; return 12;
    case '=': return 13;
    case '+': *needs_shift = true; return 13;
    case '[': return 26;
    case '{': *needs_shift = true; return 26;
    case ']': return 27;
    case '}': *needs_shift = true; return 27;
    case ';': return 39;
    case ':': *needs_shift = true; return 39;
    case '\'': return 40;
    case '"': *needs_shift = true; return 40;
    case '`': return 41;
    case '~': *needs_shift = true; return 41;
    case '\\': return 43;
    case '|': *needs_shift = true; return 43;
    case ',': return 51;
    case '<': *needs_shift = true; return 51;
    case '.': return 52;
    case '>': *needs_shift = true; return 52;
    case '/': return 53;
    case '?': *needs_shift = true; return 53;
    case ' ': return 57;
    case 0x00A0: return 57;    /* no-break space */
    case '\n':
    case '\r': return 28;      /* Enter */
    case '\t': return 15;      /* Tab */
    case 0x08:
    case 0x7f: return 14;      /* Backspace */
    default: return 0;
    }
}

/* Decode one UTF-8 codepoint at *pp. Returns the codepoint (>= 0) and
 * advances *pp past it, or -1 on invalid/truncated input (advancing by
 * one byte so callers can resync). */
static inline int32_t tr_text_utf8_next(const char **pp) {
    const unsigned char *p = (const unsigned char *)*pp;
    unsigned char c = p[0];
    if (c < 0x80) {
        *pp += 1;
        return c;
    }
    int len;
    uint32_t cp;
    if ((c & 0xE0) == 0xC0)      { len = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
    else {
        *pp += 1;
        return -1;
    }
    for (int i = 1; i < len; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            *pp += 1;
            return -1;
        }
        cp = (cp << 6) | (uint32_t)(p[i] & 0x3F);
    }
    static const uint32_t k_min[5] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < k_min[len] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        *pp += 1;
        return -1;
    }
    *pp += len;
    return (int32_t)cp;
}
