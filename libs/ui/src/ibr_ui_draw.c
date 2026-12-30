#include "ibr_ui_internal.h"

/* 4x4 Bayer ordered threshold matrix matching libreader & libikb */
static const uint8_t k_ui_bayer4[4][4] = {
    {  0u,  8u,  2u, 10u },
    { 12u,  4u, 14u,  6u },
    {  3u, 11u,  1u,  9u },
    { 15u,  7u, 13u,  5u }
};

/* -------------------------------------------------------------------------
 * Zero-stdio string builder helpers
 * ------------------------------------------------------------------------- */
void ibr_sb_init(ibr_strbuf_t *sb, char *buf, size_t cap) {
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0u;
    if (buf != NULL && cap > 0u) {
        buf[0] = '\0';
    }
}

void ibr_sb_ch(ibr_strbuf_t *sb, char c) {
    if (sb->buf == NULL || sb->cap <= 1u || sb->len + 1u >= sb->cap) {
        return;
    }
    sb->buf[sb->len++] = c;
    sb->buf[sb->len]   = '\0';
}

void ibr_sb_slice(ibr_strbuf_t *sb, const char *s, size_t n) {
    if (sb->buf == NULL || sb->cap <= 1u || s == NULL || n == 0u) {
        return;
    }
    size_t avail = (sb->cap - 1u) - sb->len;
    size_t take  = (n < avail) ? n : avail;
    if (take > 0u) {
        memcpy(sb->buf + sb->len, s, take);
        sb->len += take;
        sb->buf[sb->len] = '\0';
    }
}

void ibr_sb_str(ibr_strbuf_t *sb, const char *s) {
    if (s != NULL) {
        ibr_sb_slice(sb, s, strlen(s));
    }
}

void ibr_sb_u32(ibr_strbuf_t *sb, uint32_t v) {
    char rev[12];
    uint32_t n = 0u;
    if (v == 0u) {
        ibr_sb_ch(sb, '0');
        return;
    }
    while (v > 0u && n < 12u) {
        rev[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u) {
        ibr_sb_ch(sb, rev[--n]);
    }
}

void ibr_sb_i32(ibr_strbuf_t *sb, int32_t v) {
    if (v < 0) {
        ibr_sb_ch(sb, '-');
        uint32_t mag = (v == INT32_MIN) ? ((uint32_t)INT32_MAX + 1u) : (uint32_t)(-v);
        ibr_sb_u32(sb, mag);
        return;
    }
    ibr_sb_u32(sb, (uint32_t)v);
}

/* -------------------------------------------------------------------------
 * UTF-8 & rd_font_t helpers
 * ------------------------------------------------------------------------- */
size_t ibr_utf8_decode_one(const char *s, size_t len, uint32_t *out_cp) {
    if (len == 0u || s == NULL) {
        return 0u;
    }
    const uint8_t *p = (const uint8_t *)s;
    uint8_t b0 = p[0];
    if (b0 < 0x80u) {
        *out_cp = (uint32_t)b0;
        return 1u;
    }
    if (b0 < 0xC2u) {
        *out_cp = 0xFFFDu;
        return 1u;
    }
    if (b0 < 0xE0u) {
        if (len < 2u || (p[1] & 0xC0u) != 0x80u) {
            *out_cp = 0xFFFDu;
            return 1u;
        }
        *out_cp = (((uint32_t)b0 & 0x1Fu) << 6) | ((uint32_t)p[1] & 0x3Fu);
        return 2u;
    }
    if (b0 < 0xF0u) {
        if (len < 3u || (p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u) {
            *out_cp = 0xFFFDu;
            return 1u;
        }
        uint32_t cp = (((uint32_t)b0 & 0x0Fu) << 12)
                    | (((uint32_t)p[1] & 0x3Fu) << 6)
                    | ((uint32_t)p[2] & 0x3Fu);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) {
            *out_cp = 0xFFFDu;
            return 1u;
        }
        *out_cp = cp;
        return 3u;
    }
    if (b0 <= 0xF4u) {
        if (len < 4u || (p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u
            || (p[3] & 0xC0u) != 0x80u) {
            *out_cp = 0xFFFDu;
            return 1u;
        }
        uint32_t cp = (((uint32_t)b0 & 0x07u) << 18)
                    | (((uint32_t)p[1] & 0x3Fu) << 12)
                    | (((uint32_t)p[2] & 0x3Fu) << 6)
                    | ((uint32_t)p[3] & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) {
            *out_cp = 0xFFFDu;
            return 1u;
        }
        *out_cp = cp;
        return 4u;
    }
    *out_cp = 0xFFFDu;
    return 1u;
}

bool ibr_is_ignorable_cp(uint32_t cp) {
    return (cp >= 0x200Bu && cp <= 0x200Fu)
        || (cp >= 0x2060u && cp <= 0x2064u)
        || cp == 0xFEFFu
        || (cp >= 0xFE00u && cp <= 0xFE0Fu)
        || cp == 0x00ADu;
}

const rd_face_t *ibr_resolve_ui_face(const rd_font_t *font, uint16_t size_px, bool bold) {
    if (font == NULL || font->resolve == NULL) {
        return NULL;
    }
    rd_text_style_t st;
    st.flags         = bold ? (uint8_t)RD_STYLE_BOLD : (uint8_t)RD_STYLE_NORMAL;
    st.heading_level = 0u;
    st.size_px       = size_px;
    return font->resolve(font->ctx, &st);
}

int32_t ibr_measure_cp(const rd_face_t *face, uint32_t cp) {
    if (face == NULL) {
        return 8;
    }
    int16_t adv = (face->measure_advance != NULL)
                ? face->measure_advance(face->ctx, cp)
                : face->em_width;
    return (adv > 0) ? (int32_t)adv : (int32_t)((face->size_px + 1u) / 2u);
}

int32_t ibr_measure_utf8(const rd_face_t *face, const char *str, size_t len) {
    if (face == NULL || str == NULL || len == 0u) {
        return 0;
    }
    int32_t total_w = 0;
    size_t pos = 0u;
    while (pos < len) {
        uint32_t cp = 0u;
        size_t n = ibr_utf8_decode_one(str + pos, len - pos, &cp);
        if (n == 0u) {
            break;
        }
        pos += n;
        if (cp < 0x20u || ibr_is_ignorable_cp(cp)) {
            continue;
        }
        total_w += ibr_measure_cp(face, cp);
    }
    return total_w;
}

/* -------------------------------------------------------------------------
 * L8 / I4 / I1 pixel accessors & 2D drawing primitives
 * ------------------------------------------------------------------------- */
static inline uint8_t ui_fb_get_l8(const rd_fb_t *fb, uint16_t x, uint16_t y) {
    const uint8_t *row = fb->pixels + (size_t)y * (size_t)fb->stride;
    if (fb->fmt == IKB_PIX_L8) {
        return row[x];
    }
    if (fb->fmt == IKB_PIX_I4) {
        uint8_t b = row[x >> 1];
        uint8_t v = ((x & 1u) == 0u) ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0Fu);
        return (uint8_t)((v << 4) | v);
    }
    uint8_t bit = (uint8_t)((row[x >> 3] >> (7u - (x & 7u))) & 1u);
    return bit ? 0xFFu : 0x00u;
}

static inline void ui_fb_set_l8(rd_fb_t *fb, uint16_t x, uint16_t y, uint8_t l8) {
    uint8_t *row = fb->pixels + (size_t)y * (size_t)fb->stride;
    if (fb->fmt == IKB_PIX_L8) {
        row[x] = l8;
        return;
    }
    if (fb->fmt == IKB_PIX_I4) {
        uint8_t q = (uint8_t)(((uint32_t)l8 + 8u) / 17u);
        if ((x & 1u) == 0u) {
            row[x >> 1] = (uint8_t)((row[x >> 1] & 0x0Fu) | (uint8_t)(q << 4));
        } else {
            row[x >> 1] = (uint8_t)((row[x >> 1] & 0xF0u) | (q & 0x0Fu));
        }
        return;
    }
    uint8_t mask = (uint8_t)(1u << (7u - (x & 7u)));
    if (l8 >= 128u) {
        row[x >> 3] = (uint8_t)(row[x >> 3] | mask);
    } else {
        row[x >> 3] = (uint8_t)(row[x >> 3] & (uint8_t)~mask);
    }
}

static inline void ui_fb_set_bayer4(rd_fb_t *fb, uint16_t x, uint16_t y, uint8_t l8) {
    if (fb->fmt == IKB_PIX_L8) {
        fb->pixels[(size_t)y * (size_t)fb->stride + x] = l8;
        return;
    }
    uint32_t step = (fb->fmt == IKB_PIX_I4) ? 17u : 255u;
    uint32_t q_lo = (uint32_t)l8 / step;
    uint32_t rem  = (uint32_t)l8 % step;
    uint32_t q    = q_lo;
    if (rem != 0u) {
        uint32_t b = (uint32_t)k_ui_bayer4[y & 3u][x & 3u];
        if (rem * 32u > (2u * b + 1u) * step) {
            q++;
        }
    }
    uint8_t *row = fb->pixels + (size_t)y * (size_t)fb->stride;
    if (fb->fmt == IKB_PIX_I4) {
        if ((x & 1u) == 0u) {
            row[x >> 1] = (uint8_t)((row[x >> 1] & 0x0Fu) | (uint8_t)(q << 4));
        } else {
            row[x >> 1] = (uint8_t)((row[x >> 1] & 0xF0u) | ((uint8_t)q & 0x0Fu));
        }
    } else {
        uint8_t mask = (uint8_t)(1u << (7u - (x & 7u)));
        if (q != 0u) {
            row[x >> 3] = (uint8_t)(row[x >> 3] | mask);
        } else {
            row[x >> 3] = (uint8_t)(row[x >> 3] & (uint8_t)~mask);
        }
    }
}

void ibr_fb_clear(rd_fb_t *fb, uint8_t gray_l8) {
    if (fb == NULL || fb->pixels == NULL || fb->width == 0u || fb->height == 0u) {
        return;
    }
    uint16_t min_stride = 0u;
    if (ikb_pixel_calc_stride(fb->fmt, fb->width, &min_stride) != IKB_OK) {
        return;
    }
    ibr_fb_fill_rect(fb, 0, 0, (int32_t)fb->width, (int32_t)fb->height, gray_l8);

    uint32_t bpp = ikb_pixel_bpp(fb->fmt);
    uint32_t used_bits = ((uint32_t)fb->width * bpp) & 7u;
    if (used_bits != 0u && min_stride > 0u) {
        uint8_t tail_mask = (uint8_t)~((1u << (8u - used_bits)) - 1u);
        for (uint16_t y = 0u; y < fb->height; y++) {
            uint8_t *row = fb->pixels + (size_t)y * (size_t)fb->stride;
            row[min_stride - 1u] = (uint8_t)(row[min_stride - 1u] & tail_mask);
        }
    }
}

void ibr_fb_fill_rect(rd_fb_t *fb, int32_t x, int32_t y, int32_t w, int32_t h,
                      uint8_t gray_l8) {
    if (fb == NULL || fb->pixels == NULL || w <= 0 || h <= 0) {
        return;
    }
    int32_t x0 = (x < 0) ? 0 : x;
    int32_t y0 = (y < 0) ? 0 : y;
    int32_t x1 = (x + w > (int32_t)fb->width) ? (int32_t)fb->width : (x + w);
    int32_t y1 = (y + h > (int32_t)fb->height) ? (int32_t)fb->height : (y + h);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    if (fb->fmt == IKB_PIX_L8) {
        size_t span = (size_t)(x1 - x0);
        for (int32_t py = y0; py < y1; py++) {
            memset(fb->pixels + (size_t)py * (size_t)fb->stride + (size_t)x0,
                   gray_l8, span);
        }
        return;
    }
    for (int32_t py = y0; py < y1; py++) {
        for (int32_t px = x0; px < x1; px++) {
            ui_fb_set_l8(fb, (uint16_t)px, (uint16_t)py, gray_l8);
        }
    }
}

void ibr_fb_stroke_rect(rd_fb_t *fb, int32_t x, int32_t y, int32_t w, int32_t h,
                        int32_t thick, uint8_t gray_l8) {
    if (w <= 0 || h <= 0 || thick <= 0) {
        return;
    }
    ibr_fb_fill_rect(fb, x, y, w, thick, gray_l8);
    ibr_fb_fill_rect(fb, x, y + h - thick, w, thick, gray_l8);
    ibr_fb_fill_rect(fb, x, y, thick, h, gray_l8);
    ibr_fb_fill_rect(fb, x + w - thick, y, thick, h, gray_l8);
}

void ibr_fb_invert_rect(rd_fb_t *fb, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (fb == NULL || fb->pixels == NULL || w <= 0 || h <= 0) {
        return;
    }
    int32_t x0 = (x < 0) ? 0 : x;
    int32_t y0 = (y < 0) ? 0 : y;
    int32_t x1 = (x + w > (int32_t)fb->width) ? (int32_t)fb->width : (x + w);
    int32_t y1 = (y + h > (int32_t)fb->height) ? (int32_t)fb->height : (y + h);
    for (int32_t py = y0; py < y1; py++) {
        for (int32_t px = x0; px < x1; px++) {
            uint8_t cur = ui_fb_get_l8(fb, (uint16_t)px, (uint16_t)py);
            ui_fb_set_l8(fb, (uint16_t)px, (uint16_t)py, (uint8_t)(255u - cur));
        }
    }
}

void ibr_fb_dim_backdrop(rd_fb_t *fb) {
    if (fb == NULL || fb->pixels == NULL) {
        return;
    }
    if (fb->fmt == IKB_PIX_I1) {
        /* Crisp 1-bit stipple dim so modal/sheet borders stand out on S3 panels */
        for (uint16_t y = 0u; y < fb->height; y++) {
            for (uint16_t x = 0u; x < fb->width; x++) {
                if (((x + y) & 3u) == 0u) {
                    ui_fb_set_l8(fb, x, y, 0xFFu);
                } else if (((x ^ y) & 3u) == 2u) {
                    ui_fb_set_l8(fb, x, y, 0x00u);
                }
            }
        }
        return;
    }
    for (uint16_t y = 0u; y < fb->height; y++) {
        for (uint16_t x = 0u; x < fb->width; x++) {
            uint32_t g = (uint32_t)ui_fb_get_l8(fb, x, y);
            uint32_t dg = (g * 3u + 0xB8u * 2u) / 5u;
            ui_fb_set_l8(fb, x, y, (uint8_t)dg);
        }
    }
}

void ibr_fb_blit_l8(rd_fb_t *fb, int32_t dst_x, int32_t dst_y,
                    int32_t dst_w, int32_t dst_h,
                    const rd_bitmap_t *bmp, bool dither_bayer4) {
    if (fb == NULL || fb->pixels == NULL || bmp == NULL || bmp->pixels == NULL
        || bmp->width == 0u || bmp->height == 0u || dst_w <= 0 || dst_h <= 0) {
        return;
    }
    uint16_t s_stride = (bmp->stride >= bmp->width) ? bmp->stride : bmp->width;
    int32_t x0 = (dst_x < 0) ? 0 : dst_x;
    int32_t y0 = (dst_y < 0) ? 0 : dst_y;
    int32_t x1 = (dst_x + dst_w > (int32_t)fb->width) ? (int32_t)fb->width : (dst_x + dst_w);
    int32_t y1 = (dst_y + dst_h > (int32_t)fb->height) ? (int32_t)fb->height : (dst_y + dst_h);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    for (int32_t py = y0; py < y1; py++) {
        uint32_t dy = (uint32_t)(py - dst_y);
        uint32_t sy = (dy * (uint32_t)bmp->height) / (uint32_t)dst_h;
        if (sy >= (uint32_t)bmp->height) {
            sy = (uint32_t)bmp->height - 1u;
        }
        const uint8_t *srow = bmp->pixels + (size_t)sy * (size_t)s_stride;
        for (int32_t px = x0; px < x1; px++) {
            uint32_t dx = (uint32_t)(px - dst_x);
            uint32_t sx = (dx * (uint32_t)bmp->width) / (uint32_t)dst_w;
            if (sx >= (uint32_t)bmp->width) {
                sx = (uint32_t)bmp->width - 1u;
            }
            uint8_t v = srow[sx];
            if (dither_bayer4) {
                ui_fb_set_bayer4(fb, (uint16_t)px, (uint16_t)py, v);
            } else {
                ui_fb_set_l8(fb, (uint16_t)px, (uint16_t)py, v);
            }
        }
    }
}

static inline uint8_t ui_glyph_alpha(const rd_glyph_t *gl, int32_t gx, int32_t gy) {
    if (gx < 0 || gy < 0 || gx >= (int32_t)gl->width || gy >= (int32_t)gl->height) {
        return 0u;
    }
    const uint8_t *row = gl->bitmap + (size_t)gy * (size_t)gl->stride;
    if (gl->is_a8 != 0u) {
        return row[gx];
    }
    uint8_t bit = (uint8_t)((row[(uint32_t)gx >> 3] >> (7u - ((uint32_t)gx & 7u))) & 1u);
    return bit ? 255u : 0u;
}

static void ui_blit_glyph(rd_fb_t *fb, int32_t pen_x, int32_t baseline_y,
                          const rd_glyph_t *gl, bool faux_bold, uint8_t fg_l8) {
    if (gl->bitmap == NULL || gl->width == 0u || gl->height == 0u) {
        return;
    }
    int32_t dst_x0 = pen_x + (int32_t)gl->bearing_x;
    int32_t dst_y0 = baseline_y - (int32_t)gl->bearing_y;
    int32_t out_w  = (int32_t)gl->width + (faux_bold ? 1 : 0);
    int32_t out_h  = (int32_t)gl->height;

    int32_t py_min = (dst_y0 < 0) ? 0 : dst_y0;
    int32_t py_max = (dst_y0 + out_h > (int32_t)fb->height) ? (int32_t)fb->height : (dst_y0 + out_h);
    int32_t px_min = (dst_x0 < 0) ? 0 : dst_x0;
    int32_t px_max = (dst_x0 + out_w > (int32_t)fb->width) ? (int32_t)fb->width : (dst_x0 + out_w);

    for (int32_t py = py_min; py < py_max; py++) {
        int32_t gy = py - dst_y0;
        for (int32_t px = px_min; px < px_max; px++) {
            int32_t gx = px - dst_x0;
            uint8_t a = ui_glyph_alpha(gl, gx, gy);
            if (faux_bold) {
                uint8_t ap = ui_glyph_alpha(gl, gx - 1, gy);
                if (ap > a) {
                    a = ap;
                }
            }
            if (a == 0u) {
                continue;
            }
            if (fb->fmt == IKB_PIX_I1) {
                if (a >= 112u) {
                    ui_fb_set_l8(fb, (uint16_t)px, (uint16_t)py,
                                 (fg_l8 >= 128u) ? 0xFFu : 0x00u);
                }
            } else {
                uint32_t bg = (uint32_t)ui_fb_get_l8(fb, (uint16_t)px, (uint16_t)py);
                uint32_t out_g = (bg * (255u - (uint32_t)a)
                                + (uint32_t)fg_l8 * (uint32_t)a + 127u) / 255u;
                ui_fb_set_l8(fb, (uint16_t)px, (uint16_t)py, (uint8_t)out_g);
            }
        }
    }
}

int32_t ibr_fb_draw_utf8_clipped(rd_fb_t *fb, const rd_face_t *face,
                                 int32_t x, int32_t baseline_y, int32_t max_w,
                                 const char *str, size_t len,
                                 bool bold, uint8_t fg_l8) {
    if (fb == NULL || face == NULL || face->get_glyph == NULL
        || str == NULL || len == 0u || max_w <= 0) {
        return 0;
    }
    bool faux_bold = bold && ((face->real_styles & (uint8_t)RD_STYLE_BOLD) == 0u);
    int32_t total_w = ibr_measure_utf8(face, str, len);
    bool need_ell = (total_w > max_w);
    int32_t dot_w = ibr_measure_cp(face, (uint32_t)'.');
    int32_t ell_w = need_ell ? (dot_w * 3) : 0;
    int32_t budget = (need_ell && max_w > ell_w) ? (max_w - ell_w) : max_w;

    int32_t cur_x = x;
    size_t pos = 0u;
    bool truncated = false;
    while (pos < len) {
        uint32_t cp = 0u;
        size_t n = ibr_utf8_decode_one(str + pos, len - pos, &cp);
        if (n == 0u) {
            break;
        }
        pos += n;
        if (cp < 0x20u || ibr_is_ignorable_cp(cp)) {
            continue;
        }
        int32_t adv = ibr_measure_cp(face, cp);
        if (cur_x - x + adv > budget) {
            truncated = true;
            break;
        }
        if (cp != 0x0020u && cp != 0x3000u) {
            rd_glyph_t gl;
            memset(&gl, 0, sizeof(gl));
            if (face->get_glyph(face->ctx, cp, &gl)) {
                ui_blit_glyph(fb, cur_x, baseline_y, &gl, faux_bold, fg_l8);
            }
        }
        cur_x += adv;
    }

    if (truncated && need_ell && max_w > ell_w) {
        for (int k = 0; k < 3; k++) {
            rd_glyph_t gl;
            memset(&gl, 0, sizeof(gl));
            if (face->get_glyph(face->ctx, (uint32_t)'.', &gl)) {
                ui_blit_glyph(fb, cur_x, baseline_y, &gl, faux_bold, fg_l8);
            }
            cur_x += dot_w;
        }
    }
    return cur_x - x;
}

int32_t ibr_fb_draw_utf8_wrapped(rd_fb_t *fb, const rd_face_t *face,
                                 int32_t x, int32_t y, int32_t max_w, int32_t max_h,
                                 const char *str, size_t len,
                                 uint8_t fg_l8, bool align_center) {
    if (fb == NULL || face == NULL || str == NULL || len == 0u || max_w <= 8 || max_h <= 0) {
        return 0;
    }
    int32_t lh = (face->line_height > 0) ? (int32_t)face->line_height + 4 : 20;
    int32_t cur_y = y;
    size_t pos = 0u;

    while (pos < len && (cur_y - y + lh) <= max_h) {
        size_t line_start = pos;
        size_t last_space_pos = 0u;
        size_t last_space_end = 0u;
        bool have_space = false;
        int32_t line_w = 0;
        size_t line_end = pos;

        while (pos < len) {
            uint32_t cp = 0u;
            size_t n = ibr_utf8_decode_one(str + pos, len - pos, &cp);
            if (n == 0u) {
                break;
            }
            if (cp == (uint32_t)'\n' || cp == 0x2028u) {
                line_end = pos;
                pos += n;
                break;
            }
            if (cp < 0x20u || ibr_is_ignorable_cp(cp)) {
                pos += n;
                line_end = pos;
                continue;
            }
            int32_t adv = ibr_measure_cp(face, cp);
            if (line_w > 0 && line_w + adv > max_w) {
                if (have_space && last_space_pos > line_start) {
                    line_end = last_space_pos;
                    pos      = last_space_end;
                } else {
                    line_end = pos;
                }
                break;
            }
            if (cp == 0x0020u) {
                last_space_pos = pos;
                last_space_end = pos + n;
                have_space     = true;
            }
            line_w += adv;
            pos += n;
            line_end = pos;
        }

        size_t slice_len = line_end - line_start;
        if (slice_len > 0u) {
            int32_t actual_w = ibr_measure_utf8(face, str + line_start, slice_len);
            int32_t draw_x = x;
            if (align_center && actual_w < max_w) {
                draw_x = x + (max_w - actual_w) / 2;
            }
            (void)ibr_fb_draw_utf8_clipped(fb, face, draw_x,
                                           cur_y + (int32_t)face->ascent,
                                           max_w, str + line_start, slice_len,
                                           false, fg_l8);
        }
        cur_y += lh;
    }
    return cur_y - y;
}
