/*
 * x11_draw.c - Xft fonts, text measurement, drawing surface, rect/text/image drawing, graphics release.
 *
 * Split from x11_host.c; behaviour is unchanged. The private interface
 * shared with the other modules is x11_host.h.
 */

#include "x11_host.h"

/* Text helpers (moved here from the event pump section: only drawing uses
 * them). */

/* Decode one UTF-8 scalar; invalid input yields U+FFFD and consumes 1 byte. */
static size_t utf8_next(const uint8_t *s, size_t len, size_t at, uint32_t *cp) {
    uint8_t b = s[at];
    if (b < 0x80) {
        *cp = b;
        return 1;
    }
    size_t need = 0;
    uint32_t v = 0;
    if ((b & 0xE0) == 0xC0) {
        need = 1;
        v = b & 0x1F;
    } else if ((b & 0xF0) == 0xE0) {
        need = 2;
        v = b & 0x0F;
    } else if ((b & 0xF8) == 0xF0) {
        need = 3;
        v = b & 0x07;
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
    *cp = v;
    return need + 1;
}

/* Nerd Font icon ranges (same policy as the Rust bar text code). */
static uint32_t role_for_cp(uint32_t cp) {
    if ((cp >= 0xE000 && cp <= 0xF8FF) || (cp >= 0xF0000 && cp <= 0xFFFFD) ||
        (cp >= 0x100000 && cp <= 0x10FFFD) || (cp >= 0x23FB && cp <= 0x23FE) || cp == 0x2B58) {
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Fonts and drawing (Xlib + Xft)                                              */
/* ------------------------------------------------------------------------- */

static int font_append(XftFont *xfont, FcPattern *pattern, int owns_pattern,
                       uint32_t role) {
    if (xfont == NULL || g_host.font_count >= WM_MAX_FONTS) return -1;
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

static int nomatch_contains(uint32_t cp) {
    for (int i = 0; i < g_host.nomatch_count; i++) {
        if (g_host.nomatches[i] == cp) return 1;
    }
    return 0;
}

static void nomatch_add(uint32_t cp) {
    if (g_host.nomatch_count >= WM_NOMATCH) {
        memmove(g_host.nomatches, g_host.nomatches + 1,
                sizeof(uint32_t) * (WM_NOMATCH - 1));
        g_host.nomatch_count = WM_NOMATCH - 1;
    }
    g_host.nomatches[g_host.nomatch_count++] = cp;
}

/* Find (or load) a font covering `cp`; falls back to the role's base face. */
static int font_for_cp(uint32_t cp) {
    if (g_host.font_count == 0) return -1;
    uint32_t role = role_for_cp(cp);
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role &&
            XftCharExists(g_host.dpy, g_host.fonts[i].xfont, cp)) {
            return i;
        }
    }
    int base = -1;
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role) {
            base = i;
            break;
        }
    }
    if (base < 0) base = 0;
    if (nomatch_contains(cp)) return base;

    /* Fontconfig fallback, mirroring the Rust DrawContext::font_for_char. */
    int anchor = -1;
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role && g_host.fonts[i].pattern != NULL) {
            anchor = i;
            break;
        }
    }
    if (anchor < 0) {
        for (int i = 0; i < g_host.font_count; i++) {
            if (g_host.fonts[i].pattern != NULL) {
                anchor = i;
                break;
            }
        }
    }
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
    nomatch_add(cp);
    return base;
}

/* Line height of the first face for `role` (0 when not loaded). */
int32_t wm_font_height(uint32_t role) {
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role) return g_host.fonts[i].height;
    }
    return g_host.font_count > 0 ? g_host.fonts[0].height : 0;
}

int32_t wm_font_ascent(uint32_t role) {
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role) return g_host.fonts[i].ascent;
    }
    return g_host.font_count > 0 ? g_host.fonts[0].ascent : 0;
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
        size_t n = utf8_next(text, text_len, at, &cp);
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
    uint32_t a = (argb >> 24) & 0xFF;
    uint32_t r = ((argb >> 16) & 0xFF) * a / 255;
    uint32_t g = ((argb >> 8) & 0xFF) * a / 255;
    uint32_t b = (argb & 0xFF) * a / 255;
    XRenderColor c;
    c.red = (unsigned short)(r * 0x101);
    c.green = (unsigned short)(g * 0x101);
    c.blue = (unsigned short)(b * 0x101);
    c.alpha = (unsigned short)(a * 0x101);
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
        size_t n = utf8_next(text, text_len, at, &cp);
        int fi = font_for_cp(cp);
        if (fi < 0) break;
        WmFont *font = &g_host.fonts[fi];
        uint32_t adv = glyph_advance(font->xfont, text + at, n);
        if (clip_w > 0 && pen - x + (int32_t)adv > clip_w) break;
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
    if (w <= 0 || h <= 0) return 0;
    if (rgba_len < (size_t)w * (size_t)h * 4u) return 0;
    if (x < 0 || y < 0 || x + w > g_host.draw_w || y + h > g_host.draw_h) return 0;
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
