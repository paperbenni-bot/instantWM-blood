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
    extern uint64_t wm_raster_scalar(const uint8_t *, size_t);
    uint64_t decoded = wm_raster_scalar(s + at, len - at);
    *cp = (uint32_t)decoded;
    return decoded >> 32;
}

uint32_t host_role_for_cp(uint32_t cp) {
    extern uint32_t wm_raster_role(uint32_t);
    return wm_raster_role(cp);
}

int host_nomatch_contains(const uint32_t *cps, int count, uint32_t cp) {
    if (cps == NULL || count <= 0) return 0;
    extern int32_t wm_raster_contains(const uint32_t *, size_t, uint32_t);
    return wm_raster_contains(cps, (size_t)count, cp);
}

void host_nomatch_add(uint32_t *cps, int *count, int cap, uint32_t cp) {
    if (cps == NULL || count == NULL || cap <= 0) return;
    extern int32_t wm_raster_add(uint32_t *, size_t, int32_t, uint32_t);
    *count = wm_raster_add(cps, (size_t)cap, *count, cp);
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
