/*
 * wayland_extra_tests.c - native cursor-shape test hooks moved out of the
 * production compatibility-protocol host translation unit.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

/* The policy mirrors here are Blood's now (cursor_shape_to_host, cursor_kind,
 * cursor_kind_aliases); these hooks only prove the C call sites reach them. */
int32_t wmwl_test_cursor_shape(uint32_t shape) {
    return g_wmwl_cursor_shape != NULL ? (int32_t)g_wmwl_cursor_shape(shape) : 0;
}

uint32_t wmwl_test_cursor_kind(uint32_t shape) {
    return g_wmwl_cursor_kind != NULL ? g_wmwl_cursor_kind(shape) : 0u;
}

uint32_t wmwl_test_cursor_kind_builtin(uint32_t shape) {
    return g_wmwl_cursor_kind_builtin != NULL ? g_wmwl_cursor_kind_builtin(shape) : 0u;
}

/* Primary xcursor name the host would try for `shape`, NUL-terminated. */
int32_t wmwl_test_cursor_name(uint32_t shape, uint8_t *out, size_t cap) {
    if (out == NULL || cap == 0 || g_wmwl_cursor_name == NULL || g_wmwl_cursor_kind == NULL) return 0;
    int32_t n = g_wmwl_cursor_name(g_wmwl_cursor_kind(shape), 0u, out, cap - 1);
    if (n < 0) n = 0;
    out[n] = 0;
    return n;
}

/* Load the user's cursor theme exactly like host_ensure_cursor and check the
 * two icons a terminal needs resolve to real images. -1 when there is no
 * parent compositor (headless) or no theme is installed. */
int32_t wmwl_test_cursor_theme(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->host_shm == NULL) return -1;
    const char *name = getenv("XCURSOR_THEME");
    if (name == NULL || name[0] == 0) name = "Adwaita";
    int32_t size = 24;
    const char *sz = getenv("XCURSOR_SIZE");
    if (sz != NULL && atoi(sz) > 0) size = atoi(sz);
    struct wl_cursor_theme *theme = wl_cursor_theme_load(name, (int)size, h->host_shm);
    if (theme == NULL) return -1;
    struct wl_cursor *left = wl_cursor_theme_get_cursor(theme, "left_ptr");
    struct wl_cursor *text = wl_cursor_theme_get_cursor(theme, "text");
    int32_t ok = left != NULL && left->image_count > 0
              && text != NULL && text->image_count > 0
              && wl_cursor_image_get_buffer(left->images[0]) != NULL
              && wl_cursor_image_get_buffer(text->images[0]) != NULL;
    wl_cursor_theme_destroy(theme);
    return ok;
}

