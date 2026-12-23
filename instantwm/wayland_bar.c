/*
 * wayland_bar.c - compositor-drawn bar overlay: fonts/fallback faces, text and fill, draw entry points.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

/* ------------------------------------------------------------------------- */
/* Bar overlay and text                                                       */
/* ------------------------------------------------------------------------- */

static FT_Face font_face(WmwlHost *h, uint32_t role);
static FT_Face face_for_cp(WmwlHost *h, uint32_t role, uint32_t cp);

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
    uint32_t sa = argb >> 24;
    if (sa == 0) return;
    int32_t x0 = x < 0 ? 0 : x;
    int32_t y0 = y < 0 ? 0 : y;
    int32_t x1 = x + w > bar->w ? bar->w : x + w;
    int32_t y1 = y + ht > bar->h ? bar->h : y + ht;
    for (int32_t yy = y0; yy < y1; yy++) {
        for (int32_t xx = x0; xx < x1; xx++) {
            uint32_t *px = &bar->pixels[(size_t)yy * (size_t)bar->w + (size_t)xx];
            *px = blend_argb(*px, argb);
        }
    }
}

static uint32_t utf8_next(const uint8_t *str, size_t len, size_t *i) {
    uint32_t c = str[*i];
    (*i)++;
    if (c < 0x80u) return c;
    if ((c & 0xE0u) == 0xC0u && *i < len) { uint32_t c2 = str[*i]; (*i)++; return ((c & 0x1Fu) << 6) | (c2 & 0x3Fu); }
    if ((c & 0xF0u) == 0xE0u && *i + 1 < len) { uint32_t c2 = str[*i], c3 = str[*i + 1]; *i += 2; return ((c & 0x0Fu) << 12) | ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu); }
    if ((c & 0xF8u) == 0xF0u && *i + 2 < len) { uint32_t c2 = str[*i], c3 = str[*i + 1], c4 = str[*i + 2]; *i += 3; return ((c & 0x07u) << 18) | ((c2 & 0x3Fu) << 12) | ((c3 & 0x3Fu) << 6) | (c4 & 0x3Fu); }
    return '?';
}

/* Nerd Font icon ranges (same policy as x11_host.c and the Rust bar text
 * code): private-use areas plus the few non-PUA power/gear glyphs. */
static uint32_t role_for_cp(uint32_t cp) {
    if ((cp >= 0xE000 && cp <= 0xF8FF) || (cp >= 0xF0000 && cp <= 0xFFFFD) ||
        (cp >= 0x100000 && cp <= 0x10FFFD) || (cp >= 0x23FB && cp <= 0x23FE) || cp == 0x2B58) {
        return 1;
    }
    return 0;
}

static void bar_draw_text(WmwlHost *h, WmwlBar *bar, uint32_t role, int32_t x, int32_t baseline,
                          const uint8_t *text, size_t len, uint32_t argb, int32_t clip_w) {
    int32_t pen = x;
    size_t i = 0;
    while (i < len) {
        uint32_t cp = utf8_next(text, len, &i);
        FT_Face face = face_for_cp(h, role, cp);
        if (face == NULL || FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) continue;
        FT_GlyphSlot g = face->glyph;
        int32_t gx = pen + g->bitmap_left;
        int32_t gy = baseline - g->bitmap_top;
        for (uint32_t row = 0; row < g->bitmap.rows; row++) {
            int32_t yy = gy + (int32_t)row;
            if (yy < 0 || yy >= bar->h) continue;
            for (uint32_t col = 0; col < g->bitmap.width; col++) {
                int32_t xx = gx + (int32_t)col;
                if (xx < 0 || xx >= bar->w) continue;
                if (clip_w > 0 && xx >= x + clip_w) continue;
                uint32_t cov = g->bitmap.buffer[row * g->bitmap.pitch + col];
                if (cov == 0) continue;
                uint32_t a = (cov * (argb >> 24)) / 255u;
                uint32_t src = a << 24 | (argb & 0x00FFFFFFu);
                uint32_t *px = &bar->pixels[(size_t)yy * (size_t)bar->w + (size_t)xx];
                *px = blend_argb(*px, src);
            }
        }
        pen += g->advance.x >> 6;
        if (clip_w > 0 && pen - x > clip_w) break;
    }
}

static int32_t text_advance(WmwlHost *h, uint32_t role, const uint8_t *text, size_t len) {
    int32_t pen = 0;
    size_t i = 0;
    while (i < len) {
        uint32_t cp = utf8_next(text, len, &i);
        FT_Face face = face_for_cp(h, role, cp);
        if (face == NULL || FT_Load_Char(face, cp, FT_LOAD_DEFAULT) != 0) continue;
        pen += face->glyph->advance.x >> 6;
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
    FT_Set_Pixel_Sizes(face, 0, (FT_UInt)(px > 0 ? px : 12));
    return face;
}

static __attribute__((unused)) FT_Face load_face(WmwlHost *h, const char *family, int px) {
    return load_face_pattern(h, family, px, NULL);
}

static FT_Face font_face(WmwlHost *h, uint32_t role) {
    if (role == 1u) {
        if (h->ft_icon == NULL) {
            h->ft_icon = load_face_pattern(h, "monospace", 14, &h->ft_icon_pattern);
        }
        return h->ft_icon;
    }
    if (h->ft_text == NULL) {
        h->ft_text = load_face_pattern(h, "monospace", 12, &h->ft_text_pattern);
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

static int nomatch_contains(WmwlHost *h, uint32_t cp) {
    for (int i = 0; i < h->nomatch_count; i++) {
        if (h->nomatch_cps[i] == cp) return 1;
    }
    return 0;
}

static void nomatch_add(WmwlHost *h, uint32_t cp) {
    if (h->nomatch_count >= WM_NOMATCH_CPS) {
        memmove(h->nomatch_cps, h->nomatch_cps + 1, sizeof(uint32_t) * (WM_NOMATCH_CPS - 1));
        h->nomatch_count = WM_NOMATCH_CPS - 1;
    }
    h->nomatch_cps[h->nomatch_count++] = cp;
}

/* Find (or load) a font covering `cp`, anchored on the `role` base pattern.
 * Cached per codepoint; misses are cached too so a bar full of unrenderable
 * text does not re-run fontconfig matching every frame. */
static FT_Face fallback_face(WmwlHost *h, uint32_t cp, uint32_t role) {
    for (int i = 0; i < h->fallback_count; i++) {
        if (h->fallbacks[i].cp == cp) return h->fallbacks[i].face;
    }
    if (nomatch_contains(h, cp)) return NULL;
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
                    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)(px > 0 ? px : 12));
                    if (face_covers(f, cp)) found = f; else FT_Done_Face(f);
                }
            }
            FcPatternDestroy(match);
        }
    }
    if (charset != NULL) FcCharSetDestroy(charset);
    if (pat != NULL) FcPatternDestroy(pat);
    if (found == NULL) {
        nomatch_add(h, cp);
        return NULL;
    }
    if (h->fallback_count >= WM_FALLBACK_FACES) {
        /* Bounded: evict the oldest cached face. */
        FT_Done_Face(h->fallbacks[0].face);
        memmove(h->fallbacks, h->fallbacks + 1, sizeof(WmwlFallbackFace) * (WM_FALLBACK_FACES - 1));
        h->fallback_count = WM_FALLBACK_FACES - 1;
    }
    h->fallbacks[h->fallback_count].cp = cp;
    h->fallbacks[h->fallback_count].face = found;
    h->fallback_count++;
    return found;
}

/* The face that should draw `cp`: the codepoint's natural role first (PUA
 * codepoints are icons even when the paint list says .Text), the requested
 * role next, then a fontconfig charset fallback. Falls back to the base face
 * so missing glyphs still paint as .notdef like before. */
static FT_Face face_for_cp(WmwlHost *h, uint32_t role, uint32_t cp) {
    uint32_t primary = role_for_cp(cp);
    if (role == 1u && primary == 0u) primary = 1u;
    uint32_t order[2];
    order[0] = primary;
    order[1] = primary == 1u ? 0u : 1u;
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
    if (host->bar_count >= WM_MAX_BARS) return 0;
    WmwlBar *b = &host->bars[host->bar_count++];
    memset(b, 0, sizeof *b);
    b->id = host->next_bar++;
    b->x = x;
    b->y = y;
    b->w = w;
    b->h = h;
    b->pixels = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    if (b->pixels == NULL) {
        host->bar_count--;
        return 0;
    }
    mark_dirty(host);
    return b->id;
}

int32_t wmwl_draw_begin(uint64_t handle, uint32_t bar, int32_t w, int32_t h) {
    WmwlHost *host = host_of(handle);
    if (host == NULL) return 0;
    WmwlBar *b = bar_by_id(host, bar);
    if (b == NULL) return 0;
    if (w > 0 && h > 0 && (w != b->w || h != b->h)) {
        uint32_t *px = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
        if (px == NULL) return 0;
        free(b->pixels);
        b->pixels = px;
        b->w = w;
        b->h = h;
    }
    if (b->pixels != NULL) memset(b->pixels, 0, (size_t)b->w * (size_t)b->h * sizeof(uint32_t));
    host->draw_bar = b;
    host->draw_w = b->w;
    host->draw_h = b->h;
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
    if (w <= 0 || h <= 0 || rgba_len < (size_t)w * (size_t)h * 4u) return 0;
    WmwlBar *bar = host->draw_bar;
    for (int32_t yy = 0; yy < h; yy++) {
        int32_t ty = y + yy;
        if (ty < 0 || ty >= bar->h) continue;
        for (int32_t xx = 0; xx < w; xx++) {
            int32_t tx = x + xx;
            if (tx < 0 || tx >= bar->w) continue;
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
    FT_Face nt = load_face_pattern(h, tfam != NULL ? tfam : "monospace", (text_size_x10 / 10) > 0 ? text_size_x10 / 10 : 12, &tp);
    FT_Face ni = load_face_pattern(h, ifam != NULL ? ifam : "monospace", (icon_size_x10 / 10) > 0 ? icon_size_x10 / 10 : 14, &ip);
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
    return f != NULL ? (int32_t)((f->size->metrics.ascender - f->size->metrics.descender) >> 6) : 0;
}

int32_t wmwl_font_ascent(uint64_t handle, uint32_t role) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    FT_Face f = font_face(h, role);
    return f != NULL ? (int32_t)(f->size->metrics.ascender >> 6) : 0;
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

