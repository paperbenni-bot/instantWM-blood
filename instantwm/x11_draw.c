/*
 * x11_draw.c - Xft fonts, text measurement, drawing surface, rect/text/image drawing, graphics release.
 *
 * Split from x11_host.c; behaviour is unchanged. The private interface
 * shared with the other modules is x11_host.h.
 */

#include "x11_host.h"
#include "host_text_util.h"

/* Blood-owned X11 host policy hooks (backend/x11_host_policy.blood). */
typedef struct X11RenderColor {
    uint16_t red, green, blue, alpha;
} X11RenderColor;
extern X11RenderColor wm_x11_render_color(uint32_t argb);
extern int32_t wm_x11_text_clip_allows(int32_t pen_delta, int32_t advance,
                                       int32_t clip_w);
extern int32_t wm_x11_image_fits(uint64_t rgba_len, int32_t x, int32_t y,
                                 int32_t w, int32_t h, int32_t surface_w,
                                 int32_t surface_h);
extern int32_t wm_x11_font_capacity_ok(int32_t count);
extern int32_t wm_x11_font_loaded_match(uint32_t role_mask,
                                        uint32_t coverage_mask, int32_t count);
extern int32_t wm_x11_font_base_index(uint32_t role_mask, int32_t count);
extern int32_t wm_x11_font_anchor_index(uint32_t role_mask,
                                        uint32_t pattern_mask, int32_t count);

/* Text decoding (UTF-8 policy, icon roles and the nomatch FIFO) is shared
 * with the Wayland rasterizer: see host_text_util.h. */

/* ------------------------------------------------------------------------- */
/* Fonts and drawing (Xlib + Xft)                                              */
/* ------------------------------------------------------------------------- */

static int font_append(XftFont *xfont, FcPattern *pattern, int owns_pattern,
                       uint32_t role) {
    if (xfont == NULL || !wm_x11_font_capacity_ok(g_host.font_count)) return -1;
    int idx = g_host.font_count++;
    WmFont *f = &g_host.fonts[idx];
    f->xfont = xfont;
    f->pattern = pattern;
    f->owns_pattern = owns_pattern;
    f->role = role;
    f->ascent = xfont->ascent;
    f->descent = xfont->descent;
    f->height = xfont->ascent + xfont->descent;
    return idx;
}

/* Load one named Xft font for a role. Returns the font index or -1. */
static int font_open_named(uint32_t role, const char *family, int32_t size_x10) {
    if (g_host.dpy == NULL || family == NULL) return -1;
    char pattern[256];
    int whole = size_x10 / 10;
    int frac = size_x10 % 10;
    if (frac < 0) frac = -frac;
    snprintf(pattern, sizeof pattern, "%s:pixelsize=%d.%d", family, whole, frac);

    XftFont *xfont = XftFontOpenName(g_host.dpy, g_host.xscreen, pattern);
    if (xfont == NULL) return -1;
    FcPattern *pat = FcNameParse((const FcChar8 *)pattern);
    if (pat == NULL) {
        XftFontClose(g_host.dpy, xfont);
        return -1;
    }
    int idx = font_append(xfont, pat, 1, role);
    if (idx < 0) {
        FcPatternDestroy(pat);
        XftFontClose(g_host.dpy, xfont);
    }
    return idx;
}

/* Load the two base faces (text and icon). Sizes are in tenths of a pixel.
 * Returns the number of faces loaded (0 when drawing is unavailable). */
int32_t wm_fonts_load(const uint8_t *text_family, size_t text_family_len,
                     int32_t text_size_x10, const uint8_t *icon_family,
                     size_t icon_family_len, int32_t icon_size_x10) {
    if (g_host.dpy == NULL) return 0;
    release_fonts();
    char textbuf[128];
    char iconbuf[128];
    const char *text = cstr_arg(text_family, text_family_len, textbuf, sizeof textbuf);
    const char *icon = cstr_arg(icon_family, icon_family_len, iconbuf, sizeof iconbuf);
    if (text != NULL) font_open_named(0, text, text_size_x10);
    if (icon != NULL) font_open_named(1, icon, icon_size_x10);
    return g_host.font_count;
}


/* Find (or load) a font covering `cp`; falls back to the role's base face. */
static int font_for_cp(uint32_t cp) {
    if (g_host.font_count == 0) return -1;
    uint32_t role = host_role_for_cp(cp);
    uint32_t role_mask = 0u;
    uint32_t coverage_mask = 0u;
    for (int i = 0; i < g_host.font_count && i < WM_MAX_FONTS; i++) {
        if (g_host.fonts[i].role == role) {
            role_mask |= (1u << i);
            if (coverage_mask == 0u && XftCharExists(g_host.dpy, g_host.fonts[i].xfont, cp)) {
                coverage_mask |= (1u << i);
                break;
            }
        }
    }
    int match = wm_x11_font_loaded_match(role_mask, coverage_mask, g_host.font_count);
    if (match >= 0) return match;
    int base = wm_x11_font_base_index(role_mask, g_host.font_count);
    if (base < 0) return -1;
    if (host_nomatch_contains(g_host.nomatches, g_host.nomatch_count, cp)) return base;

    /* Fontconfig fallback, mirroring the Rust DrawContext::font_for_char. */
    uint32_t pattern_mask = 0u;
    for (int i = 0; i < g_host.font_count && i < WM_MAX_FONTS; i++) {
        if (g_host.fonts[i].pattern != NULL) pattern_mask |= (1u << i);
    }
    int anchor = wm_x11_font_anchor_index(role_mask, pattern_mask, g_host.font_count);
    if (anchor >= 0) {
        FcCharSet *charset = FcCharSetCreate();
        if (charset != NULL) {
            FcCharSetAddChar(charset, cp);
            FcPattern *pat = FcPatternDuplicate(g_host.fonts[anchor].pattern);
            if (pat != NULL) {
                FcPatternAddCharSet(pat, FC_CHARSET, charset);
                FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
                FcConfigSubstitute(NULL, pat, FcMatchPattern);
                FcDefaultSubstitute(pat);
                XftResult result = 0;
                FcPattern *match =
                    XftFontMatch(g_host.dpy, g_host.xscreen, pat, &result);
                FcPatternDestroy(pat);
                if (match != NULL) {
                    /* XftFontOpenPattern takes ownership of `match`
                     * (also on failure), so it is never destroyed here. */
                    XftFont *xfont = XftFontOpenPattern(g_host.dpy, match);
                    if (xfont != NULL) {
                        if (XftCharExists(g_host.dpy, xfont, cp)) {
                            int idx = font_append(xfont, match, 0, role);
                            if (idx >= 0) {
                                FcCharSetDestroy(charset);
                                return idx;
                            }
                        }
                        XftFontClose(g_host.dpy, xfont);
                    }
                }
            }
            FcCharSetDestroy(charset);
        }
    }
    host_nomatch_add(g_host.nomatches, &g_host.nomatch_count, WM_NOMATCH, cp);
    return base;
}

static int font_role_base(uint32_t role) {
    uint32_t role_mask = 0u;
    for (int i = 0; i < g_host.font_count && i < WM_MAX_FONTS; i++) {
        if (g_host.fonts[i].role == role) role_mask |= (1u << i);
    }
    return wm_x11_font_base_index(role_mask, g_host.font_count);
}

/* Line height of the first face for `role` (0 when not loaded). */
int32_t wm_font_height(uint32_t role) {
    int idx = font_role_base(role);
    return idx >= 0 ? g_host.fonts[idx].height : 0;
}

int32_t wm_font_ascent(uint32_t role) {
    int idx = font_role_base(role);
    return idx >= 0 ? g_host.fonts[idx].ascent : 0;
}

/* Advance width of a scalar in `font`. */
static uint32_t glyph_advance(XftFont *font, const uint8_t *bytes, size_t len) {
    XGlyphInfo ext;
    memset(&ext, 0, sizeof ext);
    XftTextExtentsUtf8(g_host.dpy, font, bytes, (int)len, &ext);
    return ext.xOff;
}

/* Sum the advance widths of `text`, selecting a face per scalar. */
int32_t wm_text_width(const uint8_t *text, size_t text_len, uint32_t role) {
    (void)role;
    if (g_host.dpy == NULL || text == NULL || text_len == 0) return 0;
    int32_t width = 0;
    size_t at = 0;
    while (at < text_len) {
        uint32_t cp = 0;
        size_t n = host_utf8_next(text, text_len, at, &cp);
        int fi = font_for_cp(cp);
        if (fi < 0) {
            at += n;
            continue;
        }
        width += (int32_t)glyph_advance(g_host.fonts[fi].xfont, text + at, n);
        at += n;
    }
    return width;
}

static int ensure_draw_surface(int32_t w, int32_t h) {
    if (g_host.dpy == NULL || w <= 0 || h <= 0) return 0;
    if (g_host.drawable != 0 && g_host.draw_w == w && g_host.draw_h == h &&
        g_host.xft_draw != NULL) {
        return 1;
    }
    if (g_host.xft_draw != NULL) {
        XftDrawDestroy(g_host.xft_draw);
        g_host.xft_draw = NULL;
    }
    if (g_host.drawable != 0) {
        XFreePixmap(g_host.dpy, g_host.drawable);
        g_host.drawable = 0;
    }
    g_host.drawable = XCreatePixmap(g_host.dpy, DefaultRootWindow(g_host.dpy), (unsigned)w,
                                   (unsigned)h, (unsigned)g_host.depth);
    if (g_host.drawable == 0) return 0;
    if (g_host.gc == NULL) {
        g_host.gc = XCreateGC(g_host.dpy, g_host.drawable, 0, NULL);
        if (g_host.gc == NULL) {
            XFreePixmap(g_host.dpy, g_host.drawable);
            g_host.drawable = 0;
            return 0;
        }
    }
    g_host.xft_draw =
        XftDrawCreate(g_host.dpy, g_host.drawable, g_host.visual, g_host.colormap);
    if (g_host.xft_draw == NULL) {
        XFreePixmap(g_host.dpy, g_host.drawable);
        g_host.drawable = 0;
        return 0;
    }
    g_host.draw_w = w;
    g_host.draw_h = h;
    return 1;
}

/* Bind the off-screen surface to `win` and size it to w x h. The target is
 * round-tripped on the xcb connection first: drawing goes through a second
 * (Xlib) connection, and the server must already know the window id before
 * Xlib submits a request against it. */
int32_t wm_draw_begin(uint64_t win, int32_t w, int32_t h) {
    if (!host_ready() || win == 0) return 0;
    xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(
        g_host.conn, xcb_get_geometry(g_host.conn, (xcb_drawable_t)win), NULL);
    if (geometry == NULL) return 0;
    free(geometry);
    if (!ensure_draw_surface(w, h)) return 0;
    g_host.draw_target = win;
    return 1;
}

static XRenderColor render_color(uint32_t argb) {
    X11RenderColor p = wm_x11_render_color(argb);
    XRenderColor c;
    c.red = p.red;
    c.green = p.green;
    c.blue = p.blue;
    c.alpha = p.alpha;
    return c;
}

/* Fill a rectangle with a straight (non-premultiplied) ARGB color. */
int32_t wm_draw_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb) {
    if (g_host.xft_draw == NULL || w <= 0 || h <= 0) return 0;
    XftColor color;
    XRenderColor rc = render_color(argb);
    if (!XftColorAllocValue(g_host.dpy, g_host.visual, g_host.colormap, &rc, &color)) {
        return 0;
    }
    XftDrawRect(g_host.xft_draw, &color, x, y, (unsigned)w, (unsigned)h);
    XftColorFree(g_host.dpy, g_host.visual, g_host.colormap, &color);
    return 1;
}

/* Draw `text` at x with the given baseline. `clip_w` > 0 stops before the
 * first scalar that would overflow it. Returns the advance drawn. */
int32_t wm_draw_text(int32_t x, int32_t baseline, const uint8_t *text, size_t text_len,
                     uint32_t argb, uint32_t role, int32_t clip_w) {
    (void)role;
    if (g_host.xft_draw == NULL || text == NULL || text_len == 0) return 0;
    XftColor color;
    XRenderColor rc = render_color(argb);
    if (!XftColorAllocValue(g_host.dpy, g_host.visual, g_host.colormap, &rc, &color)) {
        return 0;
    }
    int32_t pen = x;
    size_t at = 0;
    while (at < text_len) {
        uint32_t cp = 0;
        size_t n = host_utf8_next(text, text_len, at, &cp);
        int fi = font_for_cp(cp);
        if (fi < 0) break;
        WmFont *font = &g_host.fonts[fi];
        uint32_t adv = glyph_advance(font->xfont, text + at, n);
        if (!wm_x11_text_clip_allows(pen - x, (int32_t)adv, clip_w)) break;
        XftDrawStringUtf8(g_host.xft_draw, &color, font->xfont, pen, baseline, text + at, n);
        pen += (int32_t)adv;
        at += n;
    }
    XftColorFree(g_host.dpy, g_host.visual, g_host.colormap, &color);
    return pen - x;
}

/* Blit the off-screen surface to `win` and flush both connections. */
int32_t wm_draw_present(uint64_t win) {
    if (g_host.dpy == NULL || g_host.drawable == 0 || g_host.gc == NULL) return 0;
    xcb_window_t target = (xcb_window_t)(win != 0 ? win : g_host.draw_target);
    if (target == 0) return 0;
    XCopyArea(g_host.dpy, g_host.drawable, (Drawable)target, g_host.gc, 0, 0,
              (unsigned)g_host.draw_w, (unsigned)g_host.draw_h, 0, 0);
    XFlush(g_host.dpy);
    if (g_host.conn != NULL) xcb_flush(g_host.conn);
    return 1;
}

static unsigned channel_shift(unsigned long mask) {
    unsigned shift = 0;
    if (mask == 0) return 0;
    while ((mask & 1u) == 0) {
        mask >>= 1;
        shift++;
    }
    return shift;
}

/* Alpha-blend a non-premultiplied RGBA8 image into the off-screen surface. */
int32_t wm_draw_image(const uint8_t *rgba, size_t rgba_len, int32_t x, int32_t y,
                      int32_t w, int32_t h) {
    if (g_host.dpy == NULL || g_host.drawable == 0 || rgba == NULL) return 0;
    if (!wm_x11_image_fits((uint64_t)rgba_len, x, y, w, h,
                           g_host.draw_w, g_host.draw_h)) return 0;
    XImage *img = XGetImage(g_host.dpy, g_host.drawable, x, y, (unsigned)w, (unsigned)h,
                            AllPlanes, ZPixmap);
    if (img == NULL) return 0;
    unsigned rs = channel_shift(img->red_mask);
    unsigned gs = channel_shift(img->green_mask);
    unsigned bs = channel_shift(img->blue_mask);
    uint32_t rm = (uint32_t)(img->red_mask >> rs);
    uint32_t gm = (uint32_t)(img->green_mask >> gs);
    uint32_t bm = (uint32_t)(img->blue_mask >> bs);
    /* Blend in 0..255, then rescale to each channel's real width (RGB565 and
     * friends have less than 8 bits per channel). */
    for (int row = 0; row < h; row++) {
        for (int col = 0; col < w; col++) {
            const uint8_t *p = rgba + ((size_t)row * (size_t)w + (size_t)col) * 4u;
            unsigned long dst = XGetPixel(img, col, row);
            uint32_t dr = (uint32_t)((dst & img->red_mask) >> rs);
            uint32_t dg = (uint32_t)((dst & img->green_mask) >> gs);
            uint32_t db = (uint32_t)((dst & img->blue_mask) >> bs);
            if (rm != 0) dr = dr * 255u / rm;
            if (gm != 0) dg = dg * 255u / gm;
            if (bm != 0) db = db * 255u / bm;
            uint32_t a = p[3];
            uint32_t r = ((uint32_t)p[0] * a + dr * (255u - a)) / 255u;
            uint32_t g = ((uint32_t)p[1] * a + dg * (255u - a)) / 255u;
            uint32_t b = ((uint32_t)p[2] * a + db * (255u - a)) / 255u;
            if (rm != 0) r = r * rm / 255u;
            if (gm != 0) g = g * gm / 255u;
            if (bm != 0) b = b * bm / 255u;
            unsigned long pixel = ((r << rs) & img->red_mask) |
                                  ((g << gs) & img->green_mask) |
                                  ((b << bs) & img->blue_mask);
            XPutPixel(img, col, row, pixel);
        }
    }
    GC gc = g_host.gc != NULL ? g_host.gc : DefaultGC(g_host.dpy, g_host.xscreen);
    XPutImage(g_host.dpy, g_host.drawable, gc, img, 0, 0, x, y, (unsigned)w, (unsigned)h);
    XDestroyImage(img);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Graphics resource release (called from wm_close)                          */
/* ------------------------------------------------------------------------- */

void release_draw(void) {
    if (g_host.dpy != NULL) {
        if (g_host.xft_draw != NULL) XftDrawDestroy(g_host.xft_draw);
        if (g_host.drawable != 0) XFreePixmap(g_host.dpy, g_host.drawable);
        if (g_host.gc != NULL) XFreeGC(g_host.dpy, g_host.gc);
        for (int i = 0; i < g_host.cursor_count; i++) {
            if (g_host.cursors[i].cursor != 0) XFreeCursor(g_host.dpy, g_host.cursors[i].cursor);
        }
    }
    g_host.xft_draw = NULL;
    g_host.drawable = 0;
    g_host.gc = NULL;
    g_host.draw_w = 0;
    g_host.draw_h = 0;
    g_host.cursor_count = 0;
}

void release_fonts(void) {
    for (int i = 0; i < g_host.font_count; i++) {
        WmFont *f = &g_host.fonts[i];
        if (f->owns_pattern && f->pattern != NULL) FcPatternDestroy(f->pattern);
        if (f->xfont != NULL && g_host.dpy != NULL) XftFontClose(g_host.dpy, f->xfont);
    }
    g_host.font_count = 0;
    g_host.nomatch_count = 0;
}

/* Test hook (declared in backend/x11_backend_tests.blood): decode a byte
 * corpus with the exact loop and policy the X11 rasterizer uses. Returns the
 * scalar count; at most `cap` scalars are written to `out`. */
uint32_t wm_test_x11_text_decode(const uint8_t *text, size_t text_len,
                                uint32_t *out, size_t cap) {
    size_t at = 0;
    size_t n = 0;
    while (at < text_len) {
        uint32_t cp = 0;
        size_t step = host_utf8_next(text, text_len, at, &cp);
        if (out != NULL && n < cap) out[n] = cp;
        n++;
        at += step;
    }
    return (uint32_t)n;
}
