/*
 * wayland_bar.c - compositor-drawn bar overlay: fonts/fallback faces, text and fill, draw entry points.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"
#include "host_text_util.h"

/* ------------------------------------------------------------------------- */
/* Bar overlay and text                                                       */
/* ------------------------------------------------------------------------- */

/* Bar slot, draw sizing, clipping/alpha, face-order, fallback-cache and font
 * metric policy is shared with backend/bar_policy.blood. The C side keeps
 * FT/Fontconfig objects, pixel buffers, GL textures and the per-pixel loops. */
#define BAR_PLAN_NONE 0u
#define BAR_PLAN_OPAQUE 1u
#define BAR_PLAN_BLEND 2u
#define BAR_PLAN_IMAGE 3u
#define BAR_PLAN_GLYPH 4u

typedef struct BarDrawPlan {
    uint32_t alloc;
    int32_t alloc_w, alloc_h;
    int32_t want_w, want_h;
    int32_t active_w, active_h;
} BarDrawPlan;

typedef struct BarClipPlan {
    uint32_t mode;
    int32_t x0, y0, x1, y1;
} BarClipPlan;

typedef struct BarFallbackPlan {
    uint32_t index;
    uint32_t count;
    uint32_t evict;
    uint32_t pad;
} BarFallbackPlan;

_Static_assert(sizeof(BarDrawPlan) == 28, "BarDrawPlan layout");
_Static_assert(sizeof(BarClipPlan) == 20, "BarClipPlan layout");
_Static_assert(sizeof(BarFallbackPlan) == 16, "BarFallbackPlan layout");

extern int32_t wmwl_bar_slot_choose(uint32_t count, uint32_t dead_mask, uint32_t cap);
extern uint32_t wmwl_bar_draw_plan(uint32_t mapped, int32_t w_arg, int32_t h_arg,
                                   int32_t want_w, int32_t want_h, int32_t buf_w,
                                   int32_t buf_h, uint32_t has_pixels, BarDrawPlan *out);
extern uint32_t wmwl_bar_fill_plan(int32_t bar_w, int32_t bar_h, int32_t x, int32_t y,
                                   int32_t w, int32_t h, uint32_t argb, BarClipPlan *out);
extern uint32_t wmwl_bar_image_plan(int32_t bar_w, int32_t bar_h, int32_t x, int32_t y,
                                    int32_t w, int32_t h, uint64_t rgba_len, BarClipPlan *out);
extern uint32_t wmwl_bar_glyph_plan(int32_t bar_w, int32_t bar_h, int32_t pen_x,
                                    int32_t clip_x, int32_t baseline, int32_t bitmap_left,
                                    int32_t bitmap_top, uint32_t bitmap_w, uint32_t bitmap_h,
                                    int32_t clip_w, BarClipPlan *out);
extern uint32_t wmwl_bar_text_clip_done(int32_t pen_x, int32_t x, int32_t clip_w);
extern uint64_t wmwl_bar_face_plan(uint32_t role, uint32_t cp);
extern uint32_t wmwl_bar_fallback_add_plan(uint32_t count, uint32_t cap,
                                           BarFallbackPlan *out);
extern int32_t wmwl_bar_font_px(int32_t size_x10, uint32_t role);
extern int32_t wmwl_bar_font_clamp_px(int32_t px);
extern int32_t wmwl_bar_font_height(int64_t ascender, int64_t descender);
extern int32_t wmwl_bar_font_ascent(int64_t ascender);
extern int32_t wmwl_bar_font_advance(int64_t advance_x);

static FT_Face font_face(WmwlHost *h, uint32_t role);
static FT_Face face_for_cp(WmwlHost *h, uint32_t role, uint32_t cp);

/* Inline per-pixel ARGB blend reference: matches bar_blend_argb in
 * backend/bar_policy.blood, kept inline because fills/images are hot loops. */
static uint32_t blend_argb(uint32_t dst, uint32_t src) {
    uint32_t sa = src >> 24;
    if (sa == 0) return dst;
    if (sa == 255) return src;
    uint32_t sr = (src >> 16) & 0xFFu, sg = (src >> 8) & 0xFFu, sb = src & 0xFFu;
    uint32_t dr = (dst >> 16) & 0xFFu, dg = (dst >> 8) & 0xFFu, db = dst & 0xFFu;
    uint32_t ia = 255u - sa;
    uint32_t r = (sr * sa + dr * ia) / 255u;
    uint32_t g = (sg * sa + dg * ia) / 255u;
    uint32_t b = (sb * sa + db * ia) / 255u;
    return 0xFF000000u | r << 16 | g << 8 | b;
}

static void bar_fill(WmwlBar *bar, int32_t x, int32_t y, int32_t w, int32_t ht, uint32_t argb) {
    if (bar->pixels == NULL) return;
    BarClipPlan plan;
    uint32_t mode = wmwl_bar_fill_plan(bar->w, bar->h, x, y, w, ht, argb, &plan);
    if (mode == BAR_PLAN_NONE) return;
    for (int32_t yy = plan.y0; yy < plan.y1; yy++) {
        uint32_t *row = &bar->pixels[(size_t)yy * (size_t)bar->w];
        for (int32_t xx = plan.x0; xx < plan.x1; xx++) {
            uint32_t *px = &row[(size_t)xx];
            *px = mode == BAR_PLAN_OPAQUE ? argb : blend_argb(*px, argb);
        }
    }
}

static void bar_draw_text(WmwlHost *h, WmwlBar *bar, uint32_t role, int32_t x, int32_t baseline,
                          const uint8_t *text, size_t len, uint32_t argb, int32_t clip_w) {
    int32_t pen = x;
    size_t i = 0;
    while (i < len) {
        uint32_t cp = host_utf8_step(text, len, &i);
        FT_Face face = face_for_cp(h, role, cp);
        if (face == NULL || FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) continue;
        FT_GlyphSlot g = face->glyph;
        int32_t gx = pen + g->bitmap_left;
        int32_t gy = baseline - g->bitmap_top;
        BarClipPlan plan;
        uint32_t mode = wmwl_bar_glyph_plan(
            bar->w, bar->h, pen, x, baseline, g->bitmap_left, g->bitmap_top,
            g->bitmap.width, g->bitmap.rows, clip_w, &plan);
        if (mode != BAR_PLAN_NONE) {
            for (int32_t yy = plan.y0; yy < plan.y1; yy++) {
                uint32_t row = (uint32_t)(yy - gy);
                const uint8_t *src_row = g->bitmap.buffer
                    + (size_t)row * (size_t)g->bitmap.pitch;
                uint32_t *dst_row = &bar->pixels[(size_t)yy * (size_t)bar->w];
                for (int32_t xx = plan.x0; xx < plan.x1; xx++) {
                    uint32_t col = (uint32_t)(xx - gx);
                    uint32_t cov = src_row[col];
                    if (cov == 0) continue;
                    uint32_t a = (cov * (argb >> 24)) / 255u;
                    uint32_t src = a << 24 | (argb & 0x00FFFFFFu);
                    uint32_t *px = &dst_row[(size_t)xx];
                    *px = blend_argb(*px, src);
                }
            }
        }
        pen += wmwl_bar_font_advance((int64_t)g->advance.x);
        if (wmwl_bar_text_clip_done(pen, x, clip_w) != 0u) break;
    }
}

static int32_t text_advance(WmwlHost *h, uint32_t role, const uint8_t *text, size_t len) {
    int32_t pen = 0;
    size_t i = 0;
    while (i < len) {
        uint32_t cp = host_utf8_step(text, len, &i);
        FT_Face face = face_for_cp(h, role, cp);
        if (face == NULL || FT_Load_Char(face, cp, FT_LOAD_DEFAULT) != 0) continue;
        pen += wmwl_bar_font_advance((int64_t)face->glyph->advance.x);
    }
    return pen;
}

/* Load one face for `family` (fontconfig resolves the name, so a missing
 * family still yields some font). `out_pattern` receives an owned copy of the
 * matched pattern; it anchors the per-codepoint fallback search. */
static FT_Face load_face_pattern(WmwlHost *h, const char *family, int px, FcPattern **out_pattern) {
    if (h->ft == NULL) {
        if (FT_Init_FreeType(&h->ft) != 0) {
            h->ft = NULL;
            return NULL;
        }
    }
    FcPattern *pat = FcNameParse((const FcChar8 *)(family != NULL && family[0] ? family : "monospace"));
    if (pat == NULL) return NULL;
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    /* Anchor fallback searches on the *request*, not the match: a matched
     * pattern pins FC_FILE and would resolve to the same (non-covering)
     * font no matter what charset is asked for. */
    if (out_pattern != NULL) *out_pattern = FcPatternDuplicate(pat);
    FcResult result;
    FcPattern *match = FcFontMatch(NULL, pat, &result);
    FcPatternDestroy(pat);
    if (match == NULL) return NULL;
    FcChar8 *file = NULL;
    int index = 0;
    if (FcPatternGetString(match, FC_FILE, 0, &file) != FcResultMatch) {
        FcPatternDestroy(match);
        return NULL;
    }
    FcPatternGetInteger(match, FC_INDEX, 0, &index);
    FT_Face face = NULL;
    int err = FT_New_Face(h->ft, (const char *)file, index, &face);
    FcPatternDestroy(match);
    if (err != 0) return NULL;
    FT_Set_Pixel_Sizes(face, 0, (FT_UInt)wmwl_bar_font_clamp_px(px));
    return face;
}

static __attribute__((unused)) FT_Face load_face(WmwlHost *h, const char *family, int px) {
    return load_face_pattern(h, family, px, NULL);
}

static FT_Face font_face(WmwlHost *h, uint32_t role) {
    if (role == 1u) {
        if (h->ft_icon == NULL) {
            h->ft_icon = load_face_pattern(h, "monospace", wmwl_bar_font_px(0, 1u),
                                           &h->ft_icon_pattern);
        }
        return h->ft_icon;
    }
    if (h->ft_text == NULL) {
        h->ft_text = load_face_pattern(h, "monospace", wmwl_bar_font_px(0, 0u),
                                       &h->ft_text_pattern);
    }
    return h->ft_text;
}

/* Does `face` have a real glyph (not .notdef) for `cp`? */
static int face_covers(FT_Face face, uint32_t cp) {
    return face != NULL && FT_Get_Char_Index(face, cp) != 0;
}

static FcPattern *font_pattern(WmwlHost *h, uint32_t role) {
    return role == 1u ? h->ft_icon_pattern : h->ft_text_pattern;
}

/* Drop every cached fallback face (font set changed or host closing). */
void fallbacks_clear(WmwlHost *h) {
    for (int i = 0; i < h->fallback_count; i++) {
        if (h->fallbacks[i].face != NULL) FT_Done_Face(h->fallbacks[i].face);
        h->fallbacks[i].face = NULL;
        h->fallbacks[i].cp = 0;
    }
    h->fallback_count = 0;
    h->nomatch_count = 0;
}

/* Find (or load) a font covering `cp`, anchored on the `role` base pattern.
 * Cached per codepoint; misses are cached too so a bar full of unrenderable
 * text does not re-run fontconfig matching every frame. */
static FT_Face fallback_face(WmwlHost *h, uint32_t cp, uint32_t role) {
    for (int i = 0; i < h->fallback_count; i++) {
        if (h->fallbacks[i].cp == cp) return h->fallbacks[i].face;
    }
    if (host_nomatch_contains(h->nomatch_cps, h->nomatch_count, cp)) return NULL;
    FcPattern *anchor = font_pattern(h, role);
    if (anchor == NULL || h->ft == NULL) return NULL;
    FT_Face found = NULL;
    FcPattern *pat = FcPatternDuplicate(anchor);
    FcCharSet *charset = FcCharSetCreate();
    if (pat != NULL && charset != NULL) {
        FcCharSetAddChar(charset, cp);
        FcPatternAddCharSet(pat, FC_CHARSET, charset);
        FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
        FcConfigSubstitute(NULL, pat, FcMatchPattern);
        FcDefaultSubstitute(pat);
        FcResult result;
        FcPattern *match = FcFontMatch(NULL, pat, &result);
        if (match != NULL) {
            FcChar8 *file = NULL;
            int index = 0;
            if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch) {
                FcPatternGetInteger(match, FC_INDEX, 0, &index);
                FT_Face f = NULL;
                if (FT_New_Face(h->ft, (const char *)file, index, &f) == 0) {
                    FT_Face base = font_face(h, role);
                    int px = base != NULL && base->size != NULL ? (int)base->size->metrics.y_ppem : 12;
                    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)wmwl_bar_font_clamp_px(px));
                    if (face_covers(f, cp)) found = f; else FT_Done_Face(f);
                }
            }
            FcPatternDestroy(match);
        }
    }
    if (charset != NULL) FcCharSetDestroy(charset);
    if (pat != NULL) FcPatternDestroy(pat);
    if (found == NULL) {
        host_nomatch_add(h->nomatch_cps, &h->nomatch_count, WM_NOMATCH_CPS, cp);
        return NULL;
    }
    BarFallbackPlan plan;
    (void)wmwl_bar_fallback_add_plan((uint32_t)h->fallback_count, WM_FALLBACK_FACES, &plan);
    if (plan.evict != 0u) {
        /* Bounded: evict the oldest cached face. */
        FT_Done_Face(h->fallbacks[0].face);
        memmove(h->fallbacks, h->fallbacks + 1, sizeof(WmwlFallbackFace) * (WM_FALLBACK_FACES - 1));
    }
    h->fallbacks[plan.index].cp = cp;
    h->fallbacks[plan.index].face = found;
    h->fallback_count = (int)plan.count;
    return found;
}

/* The face that should draw `cp`: the codepoint's natural role first (PUA
 * codepoints are icons even when the paint list says .Text), the requested
 * role next, then a fontconfig charset fallback. Falls back to the base face
 * so missing glyphs still paint as .notdef like before. */
static FT_Face face_for_cp(WmwlHost *h, uint32_t role, uint32_t cp) {
    uint64_t packed = wmwl_bar_face_plan(role, cp);
    uint32_t order[2];
    order[0] = (uint32_t)packed;
    order[1] = (uint32_t)(packed >> 32u);
    for (int i = 0; i < 2; i++) {
        FT_Face f = font_face(h, order[i]);
        if (face_covers(f, cp)) return f;
    }
    for (int i = 0; i < 2; i++) {
        FT_Face f = fallback_face(h, cp, order[i]);
        if (f != NULL) return f;
    }
    return font_face(h, order[0]);
}

/* --- bar overlay --- */

uint32_t wmwl_create_bar(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t h) {
    WmwlHost *host = host_of(handle);
    if (host == NULL || w <= 0 || h <= 0) return 0;
    /* Reuse slots whose bar was destroyed (WM overlays/menus), so repeated
     * opens cannot exhaust the fixed bar table. */
    uint32_t dead_mask = 0u;
    for (int i = 0; i < host->bar_count && i < WM_MAX_BARS; i++) {
        if (host->bars[i].dead) dead_mask |= 1u << (unsigned)i;
    }
    int32_t slot = wmwl_bar_slot_choose((uint32_t)host->bar_count, dead_mask, WM_MAX_BARS);
    if (slot < 0) return 0;
    if (slot >= host->bar_count) host->bar_count = (int)slot + 1;
    WmwlBar *b = &host->bars[slot];
    memset(b, 0, sizeof *b);
    b->id = host->next_bar++;
    b->x = x;
    b->y = y;
    b->want_w = w;
    b->want_h = h;
    b->buf_w = w;
    b->buf_h = h;
    b->w = w;
    b->h = h;
    b->mapped = 1;
    b->pixels = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    if (b->pixels == NULL) {
        b->dead = 1;
        b->mapped = 0;
        b->w = 0;
        b->h = 0;
        return 0;
    }
    mark_dirty(host);
    return b->id;
}

int32_t wmwl_draw_begin(uint64_t handle, uint32_t bar, int32_t w, int32_t h) {
    WmwlHost *host = host_of(handle);
    if (host == NULL) return 0;
    WmwlBar *b = bar_by_id(host, bar);
    if (b == NULL || b->dead) return 0;
    BarDrawPlan plan;
    (void)wmwl_bar_draw_plan(b->mapped ? 1u : 0u, w, h, b->want_w, b->want_h,
                             b->buf_w, b->buf_h, b->pixels != NULL ? 1u : 0u, &plan);
    if (plan.alloc != 0u) {
        uint32_t *px = calloc((size_t)plan.alloc_w * (size_t)plan.alloc_h, sizeof(uint32_t));
        if (px == NULL) return 0;
        free(b->pixels);
        b->pixels = px;
        b->buf_w = plan.alloc_w;
        b->buf_h = plan.alloc_h;
    }
    b->want_w = plan.want_w;
    b->want_h = plan.want_h;
    b->w = plan.active_w;
    b->h = plan.active_h;
    if (b->pixels != NULL) memset(b->pixels, 0, (size_t)b->buf_w * (size_t)b->buf_h * sizeof(uint32_t));
    host->draw_bar = b;
    host->draw_w = b->want_w;
    host->draw_h = b->want_h;
    return 1;
}

int32_t wmwl_draw_rect(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb) {
    WmwlHost *host = host_of(handle);
    if (host == NULL || host->draw_bar == NULL) return 0;
    bar_fill(host->draw_bar, x, y, w, h, argb);
    return 1;
}

int32_t wmwl_draw_text(uint64_t handle, int32_t x, int32_t baseline, const uint8_t *text, size_t text_len,
                       uint32_t argb, uint32_t role, int32_t clip_w) {
    WmwlHost *host = host_of(handle);
    if (host == NULL || host->draw_bar == NULL) return 0;
    bar_draw_text(host, host->draw_bar, role, x, baseline, text, text_len, argb, clip_w);
    return 1;
}

int32_t wmwl_draw_image(uint64_t handle, const uint8_t *rgba, size_t rgba_len,
                        int32_t x, int32_t y, int32_t w, int32_t h) {
    WmwlHost *host = host_of(handle);
    if (host == NULL || host->draw_bar == NULL || rgba == NULL) return 0;
    WmwlBar *bar = host->draw_bar;
    BarClipPlan plan;
    uint32_t mode = wmwl_bar_image_plan(bar->w, bar->h, x, y, w, h,
                                        (uint64_t)rgba_len, &plan);
    if (mode == BAR_PLAN_NONE) return 0;
    for (int32_t ty = plan.y0; ty < plan.y1; ty++) {
        int32_t yy = ty - y;
        for (int32_t tx = plan.x0; tx < plan.x1; tx++) {
            int32_t xx = tx - x;
            size_t si = ((size_t)yy * (size_t)w + (size_t)xx) * 4u;
            uint32_t a = rgba[si + 3];
            if (a == 0) continue;
            uint32_t src = a << 24 | (uint32_t)rgba[si] << 16 | (uint32_t)rgba[si + 1] << 8 | (uint32_t)rgba[si + 2];
            uint32_t *px = &bar->pixels[(size_t)ty * (size_t)bar->w + (size_t)tx];
            *px = blend_argb(*px, src);
        }
    }
    return 1;
}

int32_t wmwl_draw_present(uint64_t handle, uint32_t bar) {
    WmwlHost *host = host_of(handle);
    if (host == NULL) return 0;
    WmwlBar *b = bar_by_id(host, bar);
    if (b == NULL) return 0;
    b->tex_valid = 0;
    host->draw_bar = NULL;
    mark_dirty(host);
    return 1;
}

int32_t wmwl_fonts_load(uint64_t handle, const uint8_t *text_family, size_t text_family_len,
                        int32_t text_size_x10, const uint8_t *icon_family, size_t icon_family_len,
                        int32_t icon_size_x10) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    char tbuf[128], ibuf[128];
    const char *tfam = cstr_arg(text_family, text_family_len, tbuf, sizeof tbuf);
    const char *ifam = cstr_arg(icon_family, icon_family_len, ibuf, sizeof ibuf);
    FcPattern *tp = NULL, *ip = NULL;
    FT_Face nt = load_face_pattern(h, tfam != NULL ? tfam : "monospace",
                                   wmwl_bar_font_px(text_size_x10, 0u), &tp);
    FT_Face ni = load_face_pattern(h, ifam != NULL ? ifam : "monospace",
                                   wmwl_bar_font_px(icon_size_x10, 1u), &ip);
    if (nt != NULL) {
        if (h->ft_text != NULL) FT_Done_Face(h->ft_text);
        h->ft_text = nt;
        if (h->ft_text_pattern != NULL) FcPatternDestroy(h->ft_text_pattern);
        h->ft_text_pattern = tp;
        tp = NULL;
    }
    if (ni != NULL) {
        if (h->ft_icon != NULL) FT_Done_Face(h->ft_icon);
        h->ft_icon = ni;
        if (h->ft_icon_pattern != NULL) FcPatternDestroy(h->ft_icon_pattern);
        h->ft_icon_pattern = ip;
        ip = NULL;
    }
    if (tp != NULL) FcPatternDestroy(tp);
    if (ip != NULL) FcPatternDestroy(ip);
    /* Cached per-codepoint faces belong to the previous font set. */
    fallbacks_clear(h);
    return (h->ft_text != NULL) ? 1 : 0;
}

int32_t wmwl_text_width(uint64_t handle, const uint8_t *text, size_t text_len, uint32_t role) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    return text_advance(h, role, text, text_len);
}

int32_t wmwl_font_height(uint64_t handle, uint32_t role) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    FT_Face f = font_face(h, role);
    return f != NULL ? wmwl_bar_font_height((int64_t)f->size->metrics.ascender,
                                            (int64_t)f->size->metrics.descender) : 0;
}

int32_t wmwl_font_ascent(uint64_t handle, uint32_t role) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    FT_Face f = font_face(h, role);
    return f != NULL ? wmwl_bar_font_ascent((int64_t)f->size->metrics.ascender) : 0;
}

/* Glyph index the draw path would use for `cp` (0 = .notdef box / no face).
 * Exercises codepoint-based face selection and fontconfig fallback without
 * needing the GL capture path. */
uint32_t wmwl_test_glyph_index(uint64_t handle, uint32_t role, uint32_t cp) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    FT_Face f = face_for_cp(h, role, cp);
    return f != NULL ? FT_Get_Char_Index(f, cp) : 0;
}

/* Whether fontconfig knows any installed scalable font covering `cp`.
 * Independent of this host's font loading, so tests can skip cleanly on
 * machines without e.g. a Nerd Font. */
int32_t wmwl_test_font_available(uint32_t cp) {
    FcPattern *pat = FcPatternCreate();
    FcCharSet *charset = FcCharSetCreate();
    if (pat == NULL || charset == NULL) {
        if (pat != NULL) FcPatternDestroy(pat);
        if (charset != NULL) FcCharSetDestroy(charset);
        return 0;
    }
    FcCharSetAddChar(charset, cp);
    FcPatternAddCharSet(pat, FC_CHARSET, charset);
    FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult result;
    FcPattern *match = FcFontMatch(NULL, pat, &result);
    int ok = 0;
    if (match != NULL) {
        FcCharSet *got = NULL;
        if (FcPatternGetCharSet(match, FC_CHARSET, 0, &got) == FcResultMatch) {
            ok = FcCharSetHasChar(got, cp) ? 1 : 0;
        }
        FcPatternDestroy(match);
    }
    FcPatternDestroy(pat);
    FcCharSetDestroy(charset);
    return ok;
}

/* Test hook (declared in the X11 backend tests): decode a byte corpus with
 * the exact loop and policy the Wayland rasterizer uses. Returns the scalar
 * count; at most `cap` scalars are written to `out`. */
uint32_t wmwl_test_text_decode(const uint8_t *text, size_t text_len,
                               uint32_t *out, size_t cap) {
    size_t at = 0;
    size_t n = 0;
    while (at < text_len) {
        uint32_t cp = host_utf8_step(text, text_len, &at);
        if (out != NULL && n < cap) out[n] = cp;
        n++;
    }
    return (uint32_t)n;
}
