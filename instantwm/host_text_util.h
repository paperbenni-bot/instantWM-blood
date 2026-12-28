/*
 * host_text_util.h - inline C helpers for the remaining C host shims.
 *
 * Shared raster text decoding and FFI string argument helpers for the Wayland
 * core/DRM C bridge and the X11 native test clients. The scalar/role/cache
 * implementations live in backend/wayland/render/raster_text.blood and are called through
 * their C ABI exports so the rasterizers cannot drift.
 */

#ifndef INSTANTWM_HOST_TEXT_UTIL_H
#define INSTANTWM_HOST_TEXT_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern uint64_t wm_raster_scalar(const uint8_t *s, size_t len);
extern uint32_t wm_raster_role(uint32_t cp);
extern int32_t wm_raster_contains(const uint32_t *cps, size_t len, uint32_t cp);
extern int32_t wm_raster_add(uint32_t *cps, size_t cap, int32_t count, uint32_t cp);

/*
 * UTF-8 policy: strict, decided once for both rasterizers.
 *
 * - Well-formed scalars decode normally, including 4-byte private-use-area
 *   codepoints (U+F0000..U+FFFFD and U+100000..U+10FFFD).
 * - Every ill-formed sequence reports U+FFFD and consumes exactly ONE byte:
 *   bad lead byte, bad continuation, truncated sequence, overlong encoding,
 *   surrogate, or a value above U+10FFFF. Consuming one byte lets a following
 *   byte resynchronize; a truncated multi-byte prefix is therefore reported as
 *   several U+FFFD scalars (one per byte).
 *
 * Returns the number of bytes consumed (1..4) and writes the scalar to `cp`.
 */
static inline size_t host_utf8_next(const uint8_t *s, size_t len, size_t at, uint32_t *cp) {
    if (s == NULL || cp == NULL || at >= len) {
        if (cp != NULL) *cp = 0xFFFD;
        return 1;
    }
    uint64_t decoded = wm_raster_scalar(s + at, len - at);
    *cp = (uint32_t)decoded;
    return (size_t)(decoded >> 32);
}

/* Cursor form of host_utf8_next: decode at *at and advance *at. */
static inline uint32_t host_utf8_step(const uint8_t *s, size_t len, size_t *at) {
    uint32_t cp = 0;
    size_t n = host_utf8_next(s, len, *at, &cp);
    *at += n;
    return cp;
}

/* Font role for a codepoint: 1 for Nerd Font icon codepoints, else 0. */
static inline uint32_t host_role_for_cp(uint32_t cp) {
    return wm_raster_role(cp);
}

/* Bounded FIFO of codepoints no installed font covered. */
static inline int host_nomatch_contains(const uint32_t *cps, int count, uint32_t cp) {
    if (cps == NULL || count <= 0) return 0;
    return wm_raster_contains(cps, (size_t)count, cp);
}

static inline void host_nomatch_add(uint32_t *cps, int *count, int cap, uint32_t cp) {
    if (cps == NULL || count == NULL || cap <= 0) return;
    *count = wm_raster_add(cps, (size_t)cap, *count, cp);
}

/* NUL-terminated copy of an FFI string span (NULL for an empty span). */
static inline const char *cstr_arg(const uint8_t *data, size_t len, char *buf, size_t cap) {
    if (data == NULL || len == 0 || cap == 0) return NULL;
    size_t n = len < cap - 1 ? len : cap - 1;
    memcpy(buf, data, n);
    buf[n] = 0;
    return buf;
}

/* The opaque u64 handle Blood sees is the address of the host struct. */
static inline uint64_t host_handle_of(const void *host) {
    return (uint64_t)(uintptr_t)host;
}

#endif /* INSTANTWM_HOST_TEXT_UTIL_H */
