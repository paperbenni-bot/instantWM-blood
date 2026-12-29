/* LD_PRELOAD FFI call counter by category.
 *
 * Counts calls that cross shared-library boundaries (fontconfig, FreeType,
 * Xft, xkbcommon, X11 pixel access, xcb flush, wayland dispatch, EGL/GLES).
 * Generated WmwlHost field accessors are counted separately in C with
 * -DWM_FFI_COUNT; syscall-style file I/O is measured with strace.
 *
 * Set FFI_COUNT_OUT=/path/file to write "category name count" lines at exit.
 * Build with: cc -shared -fPIC -O2 -I/usr/include/freetype2 -o ffi-count.so \
 *                  scripts/ffi-count.c -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xft/Xft.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <xkbcommon/xkbcommon.h>
#include <xcb/xcb.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

enum {
    CAT_FONTCONFIG,
    CAT_FREETYPE,
    CAT_XFT,
    CAT_XKB,
    CAT_X11_PIXEL,
    CAT_XCB,
    CAT_WAYLAND,
    CAT_EGL,
    CAT_GL,
    CAT_COUNT
};

static const char *ffi_cat_names[CAT_COUNT] = {
    "fontconfig", "freetype", "xft", "xkb", "x11_pixel",
    "xcb", "wayland", "egl", "gl",
};
static uint64_t ffi_cat_counts[CAT_COUNT];

#define FFI_MAX_SYMBOLS 192
struct FfiSymbol {
    const char *name;
    unsigned cat;
    uint64_t *count;
};
static struct FfiSymbol ffi_symbols[FFI_MAX_SYMBOLS];
static unsigned ffi_symbol_count;

static void ffi_register(const char *name, unsigned cat, uint64_t *count) {
    if (ffi_symbol_count < FFI_MAX_SYMBOLS) {
        ffi_symbols[ffi_symbol_count].name = name;
        ffi_symbols[ffi_symbol_count].cat = cat;
        ffi_symbols[ffi_symbol_count].count = count;
        ffi_symbol_count += 1u;
    }
}

static inline void ffi_bump(unsigned cat) {
    __atomic_add_fetch(&ffi_cat_counts[cat], 1u, __ATOMIC_RELAXED);
}

/* Count only calls whose direct caller is the main executable (Blood code
 * and linked host C). Internal calls made between shared libraries (for
 * example libxkbcommon resolving names inside xkb_keymap_new_from_names) are
 * not WM FFI edges and would double-count library internals. */
static uintptr_t ffi_main_base;
static int ffi_find_main(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size; (void)data;
    if (!info->dlpi_name || !info->dlpi_name[0]) {
        ffi_main_base = (uintptr_t)info->dlpi_addr;
        return 1;
    }
    return 0;
}
__attribute__((constructor(101))) static void ffi_init_main_base(void) {
    dl_iterate_phdr(ffi_find_main, NULL);
}
static inline int ffi_direct(void *ra) {
    Dl_info info;
    if (ffi_main_base == 0u) return 1;
    if (!dladdr(ra, &info)) return 0;
    return (uintptr_t)info.dli_fbase == ffi_main_base;
}

#define WRAP_RET(cat, ret, name, params, args)                                  \
    static ret (*real_##name) params;                                           \
    static uint64_t count_##name;                                               \
    __attribute__((constructor)) static void reg_##name(void) {                \
        ffi_register(#name, cat, &count_##name);                                \
    }                                                                           \
    ret name params {                                                           \
        void *ra = __builtin_return_address(0);                                 \
        if (!real_##name) {                                                     \
            real_##name = (ret (*) params)dlsym(RTLD_NEXT, #name);              \
        }                                                                       \
        if (ffi_direct(ra)) {                                                   \
            ffi_bump(cat);                                                      \
            __atomic_add_fetch(&count_##name, 1u, __ATOMIC_RELAXED);            \
        }                                                                       \
        if (!real_##name) return (ret)0;                                        \
        return real_##name args;                                                \
    }

static uint64_t upload_bytes, readback_bytes;

/* GLES2 transfers used by the renderer. Exclude storage-only allocations. */
static void transfer(uint64_t *counter, GLsizei w, GLsizei h, GLenum fmt, GLenum type) {
    if (w <= 0 || h <= 0) return;
    unsigned channels = fmt == GL_RGB ? 3 : fmt == GL_LUMINANCE_ALPHA ? 2 :
        (fmt == GL_ALPHA || fmt == GL_LUMINANCE) ? 1 : 4;
    unsigned bytes = type == GL_UNSIGNED_BYTE ? channels :
        type == GL_FLOAT ? channels * 4 : 2;
    __atomic_add_fetch(counter, (uint64_t)w * h * bytes, __ATOMIC_RELAXED);
}

#define WRAP_MEASURE(cat, name, params, args, measure)                          \
    static void (*real_##name) params;                                          \
    static uint64_t count_##name;                                               \
    __attribute__((constructor)) static void reg_##name(void) {                \
        ffi_register(#name, cat, &count_##name);                                \
    }                                                                           \
    void name params {                                                          \
        void *ra = __builtin_return_address(0);                                 \
        if (!real_##name) {                                                     \
            real_##name = (void (*) params)dlsym(RTLD_NEXT, #name);             \
        }                                                                       \
        if (ffi_direct(ra)) {                                                   \
            measure;                                                            \
            ffi_bump(cat);                                                      \
            __atomic_add_fetch(&count_##name, 1u, __ATOMIC_RELAXED);            \
        }                                                                       \
        if (real_##name) real_##name args;                                      \
    }

#define WRAP_VOID(cat, name, params, args)                                      \
    WRAP_MEASURE(cat, name, params, args, (void)0)

/* fontconfig */
WRAP_RET(CAT_FONTCONFIG, FcPattern *, FcNameParse, (const FcChar8 *name), (name))
WRAP_RET(CAT_FONTCONFIG, FcBool, FcConfigSubstitute, (FcConfig *config, FcPattern *pat, FcMatchKind kind), (config, pat, kind))
WRAP_VOID(CAT_FONTCONFIG, FcDefaultSubstitute, (FcPattern *pat), (pat))
WRAP_RET(CAT_FONTCONFIG, FcPattern *, FcPatternDuplicate, (const FcPattern *p), (p))
WRAP_RET(CAT_FONTCONFIG, FcPattern *, FcFontMatch, (FcConfig *config, FcPattern *p, FcResult *result), (config, p, result))
WRAP_VOID(CAT_FONTCONFIG, FcPatternDestroy, (FcPattern *p), (p))
WRAP_RET(CAT_FONTCONFIG, FcResult, FcPatternGetString, (const FcPattern *p, const char *object, int n, FcChar8 **s), (p, object, n, s))
WRAP_RET(CAT_FONTCONFIG, FcResult, FcPatternGetInteger, (const FcPattern *p, const char *object, int n, int *i), (p, object, n, i))
WRAP_RET(CAT_FONTCONFIG, FcResult, FcPatternGetCharSet, (const FcPattern *p, const char *object, int n, FcCharSet **c), (p, object, n, c))
WRAP_RET(CAT_FONTCONFIG, FcPattern *, FcPatternCreate, (void), ())
WRAP_RET(CAT_FONTCONFIG, FcCharSet *, FcCharSetCreate, (void), ())
WRAP_VOID(CAT_FONTCONFIG, FcCharSetDestroy, (FcCharSet *fcs), (fcs))
WRAP_RET(CAT_FONTCONFIG, FcBool, FcCharSetAddChar, (FcCharSet *fcs, FcChar32 ucs4), (fcs, ucs4))
WRAP_RET(CAT_FONTCONFIG, FcBool, FcCharSetHasChar, (const FcCharSet *fcs, FcChar32 ucs4), (fcs, ucs4))
WRAP_RET(CAT_FONTCONFIG, FcBool, FcPatternAddCharSet, (FcPattern *p, const char *object, const FcCharSet *c), (p, object, c))
WRAP_RET(CAT_FONTCONFIG, FcBool, FcPatternAddBool, (FcPattern *p, const char *object, FcBool b), (p, object, b))
WRAP_RET(CAT_FONTCONFIG, FcBool, FcInit, (void), ())

/* FreeType */
WRAP_RET(CAT_FREETYPE, FT_Error, FT_Init_FreeType, (FT_Library *alibrary), (alibrary))
WRAP_RET(CAT_FREETYPE, FT_Error, FT_Done_FreeType, (FT_Library library), (library))
WRAP_RET(CAT_FREETYPE, FT_Error, FT_New_Face, (FT_Library library, const char *filepathname, FT_Long face_index, FT_Face *aface), (library, filepathname, face_index, aface))
WRAP_RET(CAT_FREETYPE, FT_Error, FT_Done_Face, (FT_Face face), (face))
WRAP_RET(CAT_FREETYPE, FT_Error, FT_Set_Pixel_Sizes, (FT_Face face, FT_UInt pixel_width, FT_UInt pixel_height), (face, pixel_width, pixel_height))
WRAP_RET(CAT_FREETYPE, FT_UInt, FT_Get_Char_Index, (FT_Face face, FT_ULong charcode), (face, charcode))
WRAP_RET(CAT_FREETYPE, FT_Error, FT_Load_Char, (FT_Face face, FT_ULong char_code, FT_Int32 load_flags), (face, char_code, load_flags))

/* Xft */
WRAP_RET(CAT_XFT, XftFont *, XftFontOpenName, (Display *dpy, int screen, const char *name), (dpy, screen, name))
WRAP_VOID(CAT_XFT, XftFontClose, (Display *dpy, XftFont *font), (dpy, font))
WRAP_RET(CAT_XFT, XftFont *, XftFontOpenPattern, (Display *dpy, FcPattern *pattern), (dpy, pattern))
WRAP_RET(CAT_XFT, FcPattern *, XftFontMatch, (Display *dpy, int screen, const FcPattern *pattern, FcResult *result), (dpy, screen, pattern, result))
WRAP_RET(CAT_XFT, Bool, XftCharExists, (Display *dpy, XftFont *pub, FcChar32 ucs4), (dpy, pub, ucs4))
WRAP_VOID(CAT_XFT, XftTextExtentsUtf8, (Display *dpy, XftFont *pub, const FcChar8 *string, int len, XGlyphInfo *extents), (dpy, pub, string, len, extents))
WRAP_RET(CAT_XFT, Bool, XftColorAllocValue, (Display *dpy, Visual *visual, Colormap cmap, _Xconst XRenderColor *c, XftColor *result), (dpy, visual, cmap, c, result))
WRAP_VOID(CAT_XFT, XftColorFree, (Display *dpy, Visual *visual, Colormap cmap, XftColor *color), (dpy, visual, cmap, color))
WRAP_RET(CAT_XFT, XftDraw *, XftDrawCreate, (Display *dpy, Drawable drawable, Visual *visual, Colormap colormap), (dpy, drawable, visual, colormap))
WRAP_VOID(CAT_XFT, XftDrawDestroy, (XftDraw *draw), (draw))
WRAP_VOID(CAT_XFT, XftDrawRect, (XftDraw *draw, _Xconst XftColor *color, int x, int y, unsigned int width, unsigned int height), (draw, color, x, y, width, height))
WRAP_VOID(CAT_XFT, XftDrawStringUtf8, (XftDraw *draw, _Xconst XftColor *color, XftFont *pub, int x, int y, const FcChar8 *string, int len), (draw, color, pub, x, y, string, len))

/* xkbcommon */
WRAP_RET(CAT_XKB, struct xkb_context *, xkb_context_new, (enum xkb_context_flags flags), (flags))
WRAP_VOID(CAT_XKB, xkb_context_unref, (struct xkb_context *context), (context))
WRAP_RET(CAT_XKB, struct xkb_keymap *, xkb_keymap_new_from_string, (struct xkb_context *context, const char *string, enum xkb_keymap_format format, enum xkb_keymap_compile_flags flags), (context, string, format, flags))
WRAP_RET(CAT_XKB, struct xkb_keymap *, xkb_keymap_new_from_names, (struct xkb_context *context, const struct xkb_rule_names *names, enum xkb_keymap_compile_flags flags), (context, names, flags))
WRAP_RET(CAT_XKB, char *, xkb_keymap_get_as_string, (struct xkb_keymap *keymap, enum xkb_keymap_format format), (keymap, format))
WRAP_VOID(CAT_XKB, xkb_keymap_unref, (struct xkb_keymap *keymap), (keymap))
WRAP_RET(CAT_XKB, struct xkb_state *, xkb_state_new, (struct xkb_keymap *keymap), (keymap))
WRAP_VOID(CAT_XKB, xkb_state_unref, (struct xkb_state *state), (state))
WRAP_RET(CAT_XKB, enum xkb_state_component, xkb_state_update_mask, (struct xkb_state *state, xkb_mod_mask_t depressed_mods, xkb_mod_mask_t latched_mods, xkb_mod_mask_t locked_mods, xkb_layout_index_t depressed_layout, xkb_layout_index_t latched_layout, xkb_layout_index_t locked_layout), (state, depressed_mods, latched_mods, locked_mods, depressed_layout, latched_layout, locked_layout))
WRAP_RET(CAT_XKB, enum xkb_state_component, xkb_state_update_key, (struct xkb_state *state, xkb_keycode_t key, enum xkb_key_direction direction), (state, key, direction))
WRAP_RET(CAT_XKB, xkb_mod_mask_t, xkb_state_serialize_mods, (struct xkb_state *state, enum xkb_state_component components), (state, components))
WRAP_RET(CAT_XKB, xkb_layout_index_t, xkb_state_serialize_layout, (struct xkb_state *state, enum xkb_state_component components), (state, components))
WRAP_RET(CAT_XKB, int, xkb_state_mod_name_is_active, (struct xkb_state *state, const char *name, enum xkb_state_component type), (state, name, type))
WRAP_RET(CAT_XKB, xkb_layout_index_t, xkb_state_key_get_layout, (struct xkb_state *state, xkb_keycode_t key), (state, key))
WRAP_RET(CAT_XKB, xkb_keysym_t, xkb_state_key_get_one_sym, (struct xkb_state *state, xkb_keycode_t key), (state, key))
WRAP_RET(CAT_XKB, xkb_keysym_t, xkb_keysym_from_name, (const char *name, enum xkb_keysym_flags flags), (name, flags))
WRAP_RET(CAT_XKB, int, xkb_keysym_get_name, (xkb_keysym_t keysym, char *buffer, size_t size), (keysym, buffer, size))

/* X11 per-pixel image path (the software image blend in wm_draw_image). */
#undef XGetPixel
#undef XPutPixel
WRAP_RET(CAT_X11_PIXEL, unsigned long, XGetPixel, (XImage *ximage, int x, int y), (ximage, x, y))
WRAP_VOID(CAT_X11_PIXEL, XPutPixel, (XImage *ximage, int x, int y, unsigned long pixel), (ximage, x, y, pixel))

/* XCB connection flush (round trips are counted by the host itself). */
WRAP_RET(CAT_XCB, int, xcb_flush, (xcb_connection_t *c), (c))

/* Wayland display-level calls; per-event sends are counted by round_trips. */
#define WRAP_WAYLAND(name, params, args)                                        \
    static int (*real_##name) params;                                           \
    static uint64_t count_##name;                                               \
    __attribute__((constructor)) static void reg_##name(void) {                \
        ffi_register(#name, CAT_WAYLAND, &count_##name);                        \
    }                                                                           \
    int name params {                                                           \
        void *ra = __builtin_return_address(0);                                 \
        if (!real_##name) real_##name = dlsym(RTLD_NEXT, #name);                \
        if (ffi_direct(ra)) {                                                   \
            ffi_bump(CAT_WAYLAND);                                              \
            __atomic_add_fetch(&count_##name, 1u, __ATOMIC_RELAXED);            \
        }                                                                       \
        return real_##name ? real_##name args : -1;                             \
    }
WRAP_WAYLAND(wl_display_roundtrip, (void *display), (display))
WRAP_WAYLAND(wl_display_roundtrip_queue, (void *display, void *queue), (display, queue))
WRAP_WAYLAND(wl_display_flush, (void *display), (display))
WRAP_WAYLAND(wl_display_dispatch, (void *display), (display))
WRAP_WAYLAND(wl_display_dispatch_pending, (void *display), (display))

/* EGL */
WRAP_RET(CAT_EGL, EGLBoolean, eglSwapBuffers, (EGLDisplay dpy, EGLSurface surface), (dpy, surface))
WRAP_RET(CAT_EGL, EGLBoolean, eglMakeCurrent, (EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx), (dpy, draw, read, ctx))
WRAP_RET(CAT_EGL, EGLBoolean, eglInitialize, (EGLDisplay dpy, EGLint *major, EGLint *minor), (dpy, major, minor))
WRAP_RET(CAT_EGL, EGLBoolean, eglBindAPI, (EGLenum api), (api))
WRAP_RET(CAT_EGL, EGLBoolean, eglChooseConfig, (EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs, EGLint config_size, EGLint *num_config), (dpy, attrib_list, configs, config_size, num_config))
WRAP_RET(CAT_EGL, EGLContext, eglCreateContext, (EGLDisplay dpy, EGLConfig config, EGLContext share_context, const EGLint *attrib_list), (dpy, config, share_context, attrib_list))
WRAP_RET(CAT_EGL, EGLSurface, eglCreateWindowSurface, (EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list), (dpy, config, win, attrib_list))
WRAP_RET(CAT_EGL, EGLSurface, eglCreatePbufferSurface, (EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list), (dpy, config, attrib_list))
WRAP_RET(CAT_EGL, EGLBoolean, eglDestroyContext, (EGLDisplay dpy, EGLContext ctx), (dpy, ctx))
WRAP_RET(CAT_EGL, EGLBoolean, eglDestroySurface, (EGLDisplay dpy, EGLSurface surface), (dpy, surface))
WRAP_RET(CAT_EGL, EGLDisplay, eglGetDisplay, (EGLNativeDisplayType display_id), (display_id))
WRAP_RET(CAT_EGL, EGLDisplay, eglGetPlatformDisplay, (EGLenum platform, void *native_display, const EGLAttrib *attrib_list), (platform, native_display, attrib_list))
WRAP_RET(CAT_EGL, EGLBoolean, eglGetConfigAttrib, (EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value), (dpy, config, attribute, value))
WRAP_RET(CAT_EGL, EGLBoolean, eglSwapInterval, (EGLDisplay dpy, EGLint interval), (dpy, interval))
WRAP_RET(CAT_EGL, const char *, eglQueryString, (EGLDisplay dpy, EGLint name), (dpy, name))

/* GLES2 */
WRAP_VOID(CAT_GL, glClear, (GLbitfield mask), (mask))
WRAP_VOID(CAT_GL, glClearColor, (GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha), (red, green, blue, alpha))
WRAP_VOID(CAT_GL, glDrawArrays, (GLenum mode, GLint first, GLsizei count), (mode, first, count))
WRAP_VOID(CAT_GL, glViewport, (GLint x, GLint y, GLsizei width, GLsizei height), (x, y, width, height))
WRAP_VOID(CAT_GL, glEnable, (GLenum cap), (cap))
WRAP_VOID(CAT_GL, glDisable, (GLenum cap), (cap))
WRAP_VOID(CAT_GL, glBlendFunc, (GLenum sfactor, GLenum dfactor), (sfactor, dfactor))
WRAP_VOID(CAT_GL, glBlendFuncSeparate, (GLenum srgb, GLenum drgb, GLenum salpha, GLenum dalpha), (srgb, drgb, salpha, dalpha))
WRAP_VOID(CAT_GL, glBindTexture, (GLenum target, GLuint texture), (target, texture))
WRAP_VOID(CAT_GL, glActiveTexture, (GLenum texture), (texture))
WRAP_MEASURE(CAT_GL, glTexImage2D, (GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels), (target, level, internalformat, width, height, border, format, type, pixels), if (pixels) transfer(&upload_bytes, width, height, format, type))
WRAP_MEASURE(CAT_GL, glTexSubImage2D, (GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels), (target, level, xoffset, yoffset, width, height, format, type, pixels), if (pixels) transfer(&upload_bytes, width, height, format, type))
WRAP_VOID(CAT_GL, glPixelStorei, (GLenum pname, GLint param), (pname, param))
WRAP_VOID(CAT_GL, glScissor, (GLint x, GLint y, GLsizei width, GLsizei height), (x, y, width, height))
WRAP_MEASURE(CAT_GL, glReadPixels, (GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels), (x, y, width, height, format, type, pixels), transfer(&readback_bytes, width, height, format, type))
WRAP_VOID(CAT_GL, glFinish, (void), ())
WRAP_VOID(CAT_GL, glFlush, (void), ())
WRAP_VOID(CAT_GL, glDrawElements, (GLenum mode, GLsizei count, GLenum type, const void *indices), (mode, count, type, indices))

WRAP_VOID(CAT_GL, glGenTextures, (GLsizei n, GLuint *textures), (n, textures))
WRAP_VOID(CAT_GL, glDeleteTextures, (GLsizei n, const GLuint *textures), (n, textures))

__attribute__((destructor))
static void ffi_count_write(void) {
    const char *path = getenv("FFI_COUNT_OUT");
    if (!path || !*path) return;
    static char buffer[32768];
    size_t len = (size_t)snprintf(buffer, sizeof buffer, "# ffi-count v1\n");
    len += snprintf(buffer + len, sizeof buffer - len,
        "gpu upload_bytes %llu\ngpu readback_bytes %llu\n",
        (unsigned long long)__atomic_load_n(&upload_bytes, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&readback_bytes, __ATOMIC_RELAXED));
    for (unsigned i = 0; i < CAT_COUNT; ++i) {
        len += (size_t)snprintf(buffer + len, sizeof buffer - len,
                        "category %s %llu\n", ffi_cat_names[i],
                        (unsigned long long)__atomic_load_n(&ffi_cat_counts[i], __ATOMIC_RELAXED));
    }
    for (unsigned i = 0; i < ffi_symbol_count; ++i) {
        long long n = snprintf(buffer + len, sizeof buffer - len,
                        "symbol %s %s %llu\n", ffi_cat_names[ffi_symbols[i].cat],
                        ffi_symbols[i].name,
                        (unsigned long long)__atomic_load_n(ffi_symbols[i].count, __ATOMIC_RELAXED));
        if (n < 0 || (size_t)n >= sizeof buffer - len) break;
        len += (size_t)n;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        ssize_t written = write(fd, buffer, (size_t)len);
        (void)written;
        close(fd);
    }
}
