/*
 * host_text_util.c - shared C helpers for the X11 and Wayland host shims.
 *
 * See host_text_util.h for the UTF-8 policy. The X11 and Wayland rasterizers
 * both decode text through host_utf8_next, so invalid bytes render the same
 * (U+FFFD) on both backends.
 */

#include "host_text_util.h"

#include <stdio.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>

size_t host_utf8_next(const uint8_t *s, size_t len, size_t at, uint32_t *cp) {
    if (s == NULL || cp == NULL || at >= len) {
        if (cp != NULL) *cp = 0xFFFD;
        return 1;
    }
    uint8_t b = s[at];
    if (b < 0x80) {
        *cp = b;
        return 1;
    }
    size_t need = 0;
    uint32_t v = 0;
    uint32_t min = 0;
    if ((b & 0xE0) == 0xC0) {
        need = 1;
        v = b & 0x1F;
        min = 0x80;
    } else if ((b & 0xF0) == 0xE0) {
        need = 2;
        v = b & 0x0F;
        min = 0x800;
    } else if ((b & 0xF8) == 0xF0) {
        need = 3;
        v = b & 0x07;
        min = 0x10000;
    } else {
        *cp = 0xFFFD;
        return 1;
    }
    if (at + need >= len) {
        *cp = 0xFFFD;
        return 1;
    }
    for (size_t i = 1; i <= need; i++) {
        uint8_t c = s[at + i];
        if ((c & 0xC0) != 0x80) {
            *cp = 0xFFFD;
            return 1;
        }
        v = (v << 6) | (c & 0x3F);
    }
    /* Overlong forms, UTF-16 surrogates and out-of-range values are invalid. */
    if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
        *cp = 0xFFFD;
        return 1;
    }
    *cp = v;
    return need + 1;
}

uint32_t host_role_for_cp(uint32_t cp) {
    if ((cp >= 0xE000 && cp <= 0xF8FF) || (cp >= 0xF0000 && cp <= 0xFFFFD) ||
        (cp >= 0x100000 && cp <= 0x10FFFD) || (cp >= 0x23FB && cp <= 0x23FE) || cp == 0x2B58) {
        return 1;
    }
    return 0;
}

int host_nomatch_contains(const uint32_t *cps, int count, uint32_t cp) {
    if (cps == NULL || count <= 0) return 0;
    for (int i = 0; i < count; i++) {
        if (cps[i] == cp) return 1;
    }
    return 0;
}

void host_nomatch_add(uint32_t *cps, int *count, int cap, uint32_t cp) {
    if (cps == NULL || count == NULL || cap <= 0) return;
    if (*count >= cap) {
        memmove(cps, cps + 1, sizeof(uint32_t) * (size_t)(cap - 1));
        *count = cap - 1;
    }
    cps[(*count)++] = cp;
}

const char *cstr_arg(const uint8_t *data, size_t len, char *buf, size_t cap) {
    if (data == NULL || len == 0 || cap == 0) return NULL;
    size_t n = len < cap - 1 ? len : cap - 1;
    memcpy(buf, data, n);
    buf[n] = 0;
    return buf;
}

uint64_t host_handle_of(const void *host) {
    return (uint64_t)(uintptr_t)host;
}

/* One bit per warning slot; the WM is single-threaded. */
static uint64_t g_warned_slots;

void host_warn_once(uint32_t slot, const char *msg) {
    if (slot >= 64u) return;
    uint64_t bit = 1ull << slot;
    if ((g_warned_slots & bit) != 0) return;
    g_warned_slots |= bit;
    if (msg != NULL) fprintf(stderr, "%s\n", msg);
}

/* Test hook (declared as an extern service in the Blood tests): the icon
 * role table both rasterizers use. */
uint32_t wm_test_role_for_cp(uint32_t cp) {
    return host_role_for_cp(cp);
}

/* Native cross-check helper: resolve one XKB keysym name via libxkbcommon
 * using the same case-insensitive flag as Rust's xkb::keysym_from_name. */
uint32_t wm_keysym_from_name(const uint8_t *data, size_t len) {
    if (data == NULL || len == 0 || len >= 256) return 0;
    char buf[256];
    memcpy(buf, data, len);
    buf[len] = 0;
    return (uint32_t)xkb_keysym_from_name(buf, XKB_KEYSYM_CASE_INSENSITIVE);
}
