/*
 * host_text_util.h - C helpers shared by the X11 and Wayland host shims.
 *
 * Both backends rasterize bar/menu text and marshal FFI string arguments, and
 * each used to carry its own copy of the same helpers. The definitions live in
 * host_text_util.c so the two rasterizers cannot drift again.
 */

#ifndef INSTANTWM_HOST_TEXT_UTIL_H
#define INSTANTWM_HOST_TEXT_UTIL_H

#include <stddef.h>
#include <stdint.h>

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
size_t host_utf8_next(const uint8_t *s, size_t len, size_t at, uint32_t *cp);

/* Cursor form of host_utf8_next: decode at *at and advance *at. */
static inline uint32_t host_utf8_step(const uint8_t *s, size_t len, size_t *at) {
    uint32_t cp = 0;
    size_t n = host_utf8_next(s, len, *at, &cp);
    *at += n;
    return cp;
}

/* Font role for a codepoint: 1 for Nerd Font icon codepoints, else 0. */
uint32_t host_role_for_cp(uint32_t cp);

/* Bounded FIFO of codepoints no installed font covered. */
int host_nomatch_contains(const uint32_t *cps, int count, uint32_t cp);
void host_nomatch_add(uint32_t *cps, int *count, int cap, uint32_t cp);

/* NUL-terminated copy of an FFI string span (NULL for an empty span). */
const char *cstr_arg(const uint8_t *data, size_t len, char *buf, size_t cap);

/* The opaque u64 handle Blood sees is the address of the host struct. */
uint64_t host_handle_of(const void *host);

/*
 * One-shot stderr warnings. Each slot prints at most once per process, so a
 * per-event overflow cannot flood the log. Slots are shared by both hosts:
 * 0 = X11 border table, 1 = X11 grab table.
 */
void host_warn_once(uint32_t slot, const char *msg);

/*
 * XKB keysym name resolution through libxkbcommon (case-insensitive), used by
 * native parity tests to cross-check the pure Blood lookup table. Accepts a
 * byte span (not NUL-terminated) and returns 0 for unknown names.
 */
uint32_t wm_keysym_from_name(const uint8_t *data, size_t len);

#endif /* INSTANTWM_HOST_TEXT_UTIL_H */
