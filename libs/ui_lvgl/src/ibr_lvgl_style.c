#include "ibr_lvgl_internal.h"

/* -------------------------------------------------------------------------
 * Responsive Scaling & E-Ink Monochrome Theme Helpers
 * Base design grid matches the 470 panel (684x1216) for 1:1 fidelity.
 * ------------------------------------------------------------------------- */
int32_t ibr_lv_sx(const ibr_lvgl_shell_t *sh, int32_t px_684) {
    if (px_684 == 0) {
        return 0;
    }
    int32_t w = (sh != NULL && sh->disp_w > 0u) ? (int32_t)sh->disp_w : 684;
    int32_t neg = (px_684 < 0) ? -1 : 1;
    int32_t mag = (px_684 < 0) ? -px_684 : px_684;
    int32_t out = (mag * w + 342) / 684;
    if (out < 1) {
        out = 1;
    }
    return out * neg;
}

int32_t ibr_lv_sy(const ibr_lvgl_shell_t *sh, int32_t px_1216) {
    if (px_1216 == 0) {
        return 0;
    }
    int32_t h = (sh != NULL && sh->disp_h > 0u) ? (int32_t)sh->disp_h : 1216;
    int32_t neg = (px_1216 < 0) ? -1 : 1;
    int32_t mag = (px_1216 < 0) ? -px_1216 : px_1216;
    int32_t out = (mag * h + 608) / 1216;
    if (out < 1) {
        out = 1;
    }
    return out * neg;
}

lv_color_t ibr_lv_fg(const ibr_lvgl_shell_t *sh) {
    return (sh != NULL && sh->theme.dark_mode) ? lv_color_white() : lv_color_black();
}

lv_color_t ibr_lv_bg(const ibr_lvgl_shell_t *sh) {
    return (sh != NULL && sh->theme.dark_mode) ? lv_color_black() : lv_color_white();
}

const lv_font_t *ibr_lv_font_body(const ibr_lvgl_shell_t *sh) {
    if (sh != NULL && sh->theme.font_body != NULL) {
        return sh->theme.font_body;
    }
    return lv_font_get_default();
}

const lv_font_t *ibr_lv_font_emphasis(const ibr_lvgl_shell_t *sh) {
    if (sh != NULL && sh->theme.font_emphasis != NULL) {
        return sh->theme.font_emphasis;
    }
    return ibr_lv_font_body(sh);
}

const lv_font_t *ibr_lv_font_caption(const ibr_lvgl_shell_t *sh) {
    if (sh != NULL && sh->theme.font_caption != NULL) {
        return sh->theme.font_caption;
    }
    return ibr_lv_font_body(sh);
}

/* -------------------------------------------------------------------------
 * PAL Allocator Wrappers
 * ------------------------------------------------------------------------- */
void *ibr_lv_fast_alloc(const ibr_lvgl_shell_t *sh, size_t sz) {
    if (sh != NULL && sh->pal.fast_alloc.alloc != NULL) {
        return sh->pal.fast_alloc.alloc(sh->pal.fast_alloc.ctx, sz);
    }
    return NULL;
}

void ibr_lv_fast_free(const ibr_lvgl_shell_t *sh, void *ptr) {
    if (ptr != NULL && sh != NULL && sh->pal.fast_alloc.free != NULL) {
        sh->pal.fast_alloc.free(sh->pal.fast_alloc.ctx, ptr);
    }
}

void *ibr_lv_large_alloc(const ibr_lvgl_shell_t *sh, size_t sz) {
    if (sh != NULL && sh->pal.large_alloc.alloc != NULL) {
        return sh->pal.large_alloc.alloc(sh->pal.large_alloc.ctx, sz);
    }
    return NULL;
}

void ibr_lv_large_free(const ibr_lvgl_shell_t *sh, void *ptr) {
    if (ptr != NULL && sh != NULL && sh->pal.large_alloc.free != NULL) {
        sh->pal.large_alloc.free(sh->pal.large_alloc.ctx, ptr);
    }
}

void ibr_lv_img_buf_free(ibr_lvgl_shell_t *sh, ibr_lv_img_buf_t *ib) {
    if (ib == NULL) {
        return;
    }
    if (ib->buf != NULL) {
        ibr_lv_large_free(sh, ib->buf);
    }
    memset(ib, 0, sizeof(*ib));
}

static bool ensure_img_buf(ibr_lvgl_shell_t *sh, ibr_lv_img_buf_t *ib, size_t need) {
    if (need == 0u) {
        return false;
    }
    if (ib->buf != NULL && ib->buf_bytes >= need) {
        return true;
    }
    uint8_t *p = (uint8_t *)ibr_lv_large_alloc(sh, need);
    if (p == NULL) {
        return false;
    }
    if (ib->buf != NULL) {
        ibr_lv_large_free(sh, ib->buf);
    }
    ib->buf       = p;
    ib->buf_bytes = need;
    return true;
}

/* -------------------------------------------------------------------------
 * Zero-Stdio String Builder
 * ------------------------------------------------------------------------- */
void ibr_lv_sb_init(ibr_lv_sb_t *sb, char *buf, size_t cap) {
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0u;
    if (cap > 0u) {
        buf[0] = '\0';
    }
}

void ibr_lv_sb_ch(ibr_lv_sb_t *sb, char c) {
    if (sb->len + 1u < sb->cap) {
        sb->buf[sb->len++] = c;
        sb->buf[sb->len]   = '\0';
    }
}

void ibr_lv_sb_str(ibr_lv_sb_t *sb, const char *s) {
    if (s == NULL) {
        return;
    }
    while (*s != '\0' && sb->len + 1u < sb->cap) {
        sb->buf[sb->len++] = *s++;
    }
    if (sb->cap > 0u) {
        sb->buf[sb->len] = '\0';
    }
}

void ibr_lv_sb_slice(ibr_lv_sb_t *sb, const char *s, size_t n) {
    if (s == NULL) {
        return;
    }
    for (size_t i = 0u; i < n && sb->len + 1u < sb->cap; i++) {
        sb->buf[sb->len++] = s[i];
    }
    if (sb->cap > 0u) {
        sb->buf[sb->len] = '\0';
    }
}

void ibr_lv_sb_u32(ibr_lv_sb_t *sb, uint32_t v) {
    char tmp[12];
    size_t n = 0u;
    if (v == 0u) {
        tmp[n++] = '0';
    } else {
        while (v > 0u && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0u) {
        ibr_lv_sb_ch(sb, tmp[--n]);
    }
}

/* -------------------------------------------------------------------------
 * Bitmap Conversion Helpers (L8 Covers/QR and I4/I1/L8 Rasterized Pages)
 * ------------------------------------------------------------------------- */
bool ibr_lv_upload_l8_bitmap(ibr_lvgl_shell_t *sh, ibr_lv_img_buf_t *dst,
                             const rd_bitmap_t *src, uint16_t max_w, uint16_t max_h,
                             bool integer_scale) {
    if (sh == NULL || dst == NULL || src == NULL || src->pixels == NULL
        || src->width == 0u || src->height == 0u || max_w == 0u || max_h == 0u) {
        return false;
    }

    uint16_t out_w = src->width;
    uint16_t out_h = src->height;
    if (integer_scale) {
        uint32_t sx = (uint32_t)max_w / (uint32_t)src->width;
        uint32_t sy = (uint32_t)max_h / (uint32_t)src->height;
        uint32_t k  = (sx < sy) ? sx : sy;
        if (k >= 1u) {
            out_w = (uint16_t)(src->width * k);
            out_h = (uint16_t)(src->height * k);
        } else {
            /* Shrink preserving aspect ratio */
            uint32_t w_by_h = ((uint32_t)src->width * (uint32_t)max_h) / (uint32_t)src->height;
            if (w_by_h <= (uint32_t)max_w) {
                out_w = (uint16_t)(w_by_h > 0u ? w_by_h : 1u);
                out_h = max_h;
            } else {
                uint32_t h_by_w = ((uint32_t)src->height * (uint32_t)max_w) / (uint32_t)src->width;
                out_w = max_w;
                out_h = (uint16_t)(h_by_w > 0u ? h_by_w : 1u);
            }
        }
    } else {
        /* Fit inside max_w x max_h preserving aspect ratio */
        uint32_t w_by_h = ((uint32_t)src->width * (uint32_t)max_h) / (uint32_t)src->height;
        if (w_by_h <= (uint32_t)max_w) {
            out_w = (uint16_t)(w_by_h > 0u ? w_by_h : 1u);
            out_h = max_h;
        } else {
            uint32_t h_by_w = ((uint32_t)src->height * (uint32_t)max_w) / (uint32_t)src->width;
            out_w = max_w;
            out_h = (uint16_t)(h_by_w > 0u ? h_by_w : 1u);
        }
    }

    size_t need = (size_t)out_w * (size_t)out_h;
    if (!ensure_img_buf(sh, dst, need)) {
        return false;
    }

    uint16_t src_stride = (src->stride >= src->width) ? src->stride : src->width;
    for (uint16_t y = 0u; y < out_h; y++) {
        uint32_t sy = ((uint32_t)y * (uint32_t)src->height) / (uint32_t)out_h;
        const uint8_t *srow = src->pixels + sy * (size_t)src_stride;
        uint8_t *drow = dst->buf + (size_t)y * (size_t)out_w;
        for (uint16_t x = 0u; x < out_w; x++) {
            uint32_t sx = ((uint32_t)x * (uint32_t)src->width) / (uint32_t)out_w;
            drow[x] = srow[sx];
        }
    }

    memset(&dst->dsc, 0, sizeof(dst->dsc));
    dst->dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    dst->dsc.header.cf     = LV_COLOR_FORMAT_L8;
    dst->dsc.header.flags  = 0u;
    dst->dsc.header.w      = out_w;
    dst->dsc.header.h      = out_h;
    dst->dsc.header.stride = out_w;
    dst->dsc.data_size     = (uint32_t)need;
    dst->dsc.data          = dst->buf;
    return true;
}

bool ibr_lv_upload_page_fb(ibr_lvgl_shell_t *sh, const rd_fb_t *fb,
                           bool want_gray, const lv_image_dsc_t **out_dsc,
                           bool *out_has_mid_gray) {
    if (out_dsc != NULL)          *out_dsc = NULL;
    if (out_has_mid_gray != NULL) *out_has_mid_gray = false;
    if (sh == NULL || fb == NULL || fb->pixels == NULL
        || fb->width == 0u || fb->height == 0u) {
        return false;
    }

    const ibr_display_caps_t *caps = ibr_core_display_caps(sh->core);
    bool use_l8 = want_gray && (caps != NULL && caps->gray_levels > 2u);
    bool invert = sh->theme.dark_mode;

    if (use_l8) {
        size_t need = (size_t)fb->width * (size_t)fb->height;
        if (!ensure_img_buf(sh, &sh->page_l8, need)) {
            return false;
        }
        bool has_mid = false;
        for (uint16_t y = 0u; y < fb->height; y++) {
            const uint8_t *srow = fb->pixels + (size_t)y * (size_t)fb->stride;
            uint8_t *drow = sh->page_l8.buf + (size_t)y * (size_t)fb->width;
            if (fb->fmt == IKB_PIX_I4) {
                uint16_t x = 0u;
                for (; x + 1u < fb->width; x += 2u) {
                    uint8_t b  = srow[x >> 1];
                    uint8_t hi = (uint8_t)(b >> 4);
                    uint8_t lo = (uint8_t)(b & 0x0Fu);
                    uint8_t v0 = (uint8_t)((hi << 4) | hi);
                    uint8_t v1 = (uint8_t)((lo << 4) | lo);
                    drow[x]      = invert ? (uint8_t)(255u - v0) : v0;
                    drow[x + 1u] = invert ? (uint8_t)(255u - v1) : v1;
                    if ((hi > 0u && hi < 15u) || (lo > 0u && lo < 15u)) {
                        has_mid = true;
                    }
                }
                if (x < fb->width) {
                    uint8_t hi = (uint8_t)(srow[x >> 1] >> 4);
                    uint8_t v0 = (uint8_t)((hi << 4) | hi);
                    drow[x] = invert ? (uint8_t)(255u - v0) : v0;
                    if (hi > 0u && hi < 15u) {
                        has_mid = true;
                    }
                }
            } else if (fb->fmt == IKB_PIX_L8) {
                for (uint16_t x = 0u; x < fb->width; x++) {
                    uint8_t v = srow[x];
                    drow[x] = invert ? (uint8_t)(255u - v) : v;
                    if (v != 0u && v != 255u) {
                        has_mid = true;
                    }
                }
            } else {
                for (uint16_t x = 0u; x < fb->width; x++) {
                    uint8_t bit = (uint8_t)((srow[x >> 3] >> (7u - (x & 7u))) & 1u);
                    uint8_t v = bit ? 255u : 0u;
                    drow[x] = invert ? (uint8_t)(255u - v) : v;
                }
            }
        }
        memset(&sh->page_l8.dsc, 0, sizeof(sh->page_l8.dsc));
        sh->page_l8.dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
        sh->page_l8.dsc.header.cf     = LV_COLOR_FORMAT_L8;
        sh->page_l8.dsc.header.flags  = 0u;
        sh->page_l8.dsc.header.w      = fb->width;
        sh->page_l8.dsc.header.h      = fb->height;
        sh->page_l8.dsc.header.stride = fb->width;
        sh->page_l8.dsc.data_size     = (uint32_t)need;
        sh->page_l8.dsc.data          = sh->page_l8.buf;
        if (out_has_mid_gray != NULL) *out_has_mid_gray = has_mid;
        if (out_dsc != NULL)          *out_dsc = &sh->page_l8.dsc;
        return true;
    }

    /* Fast crisp 1-bit monochrome path (standard LVGL I1 with 8B palette,
     * or host direct-I1 without palette when theme.use_direct_i1 is set). */
    uint16_t i1_stride = (uint16_t)((fb->width + 7u) >> 3);
    size_t   hdr_off   = sh->theme.use_direct_i1 ? 0u : 8u;
    size_t   pix_bytes = (size_t)i1_stride * (size_t)fb->height;
    size_t   need      = hdr_off + pix_bytes;
    if (!ensure_img_buf(sh, &sh->page_i1, need)) {
        return false;
    }
    if (!sh->theme.use_direct_i1) {
        /* LVGL 9 I1 palette: index 0 = ink (black), index 1 = paper (white) */
        const uint8_t pal_light[8] = {0u, 0u, 0u, 255u, 255u, 255u, 255u, 255u};
        const uint8_t pal_dark[8]  = {255u, 255u, 255u, 255u, 0u, 0u, 0u, 255u};
        memcpy(sh->page_i1.buf, invert ? pal_dark : pal_light, 8u);
    }

    uint8_t *dst_bits = sh->page_i1.buf + hdr_off;
    uint8_t  bg_fill  = (sh->theme.use_direct_i1 && invert) ? 0x00u : 0xFFu;
    memset(dst_bits, bg_fill, pix_bytes);

    for (uint16_t y = 0u; y < fb->height; y++) {
        const uint8_t *srow = fb->pixels + (size_t)y * (size_t)fb->stride;
        uint8_t *drow = dst_bits + (size_t)y * (size_t)i1_stride;
        if (fb->fmt == IKB_PIX_I1) {
            if (sh->theme.use_direct_i1 && invert) {
                for (uint16_t b = 0u; b < i1_stride; b++) {
                    drow[b] = (uint8_t)(~srow[b]);
                }
            } else {
                memcpy(drow, srow, i1_stride);
            }
        } else if (fb->fmt == IKB_PIX_I4) {
            for (uint16_t x = 0u; x < fb->width; x++) {
                uint8_t b = srow[x >> 1];
                uint8_t q = ((x & 1u) == 0u) ? (uint8_t)(b >> 4) : (uint8_t)(b & 0x0Fu);
                bool dark_px = (q < 8u);
                if (sh->theme.use_direct_i1 && invert) {
                    if (dark_px) {
                        drow[x >> 3] |= (uint8_t)(0x80u >> (x & 7u));
                    }
                } else if (dark_px) {
                    drow[x >> 3] &= (uint8_t)(~(0x80u >> (x & 7u)));
                }
            }
        } else {
            for (uint16_t x = 0u; x < fb->width; x++) {
                bool dark_px = (srow[x] < 128u);
                if (sh->theme.use_direct_i1 && invert) {
                    if (dark_px) {
                        drow[x >> 3] |= (uint8_t)(0x80u >> (x & 7u));
                    }
                } else if (dark_px) {
                    drow[x >> 3] &= (uint8_t)(~(0x80u >> (x & 7u)));
                }
            }
        }
    }

    memset(&sh->page_i1.dsc, 0, sizeof(sh->page_i1.dsc));
    sh->page_i1.dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    sh->page_i1.dsc.header.cf     = LV_COLOR_FORMAT_I1;
    sh->page_i1.dsc.header.flags  = sh->theme.use_direct_i1 ? sh->theme.direct_i1_flag : 0u;
    sh->page_i1.dsc.header.w      = fb->width;
    sh->page_i1.dsc.header.h      = fb->height;
    sh->page_i1.dsc.header.stride = i1_stride;
    sh->page_i1.dsc.data_size     = (uint32_t)need;
    sh->page_i1.dsc.data          = sh->page_i1.buf;
    if (out_dsc != NULL) *out_dsc = &sh->page_i1.dsc;
    return true;
}

/* -------------------------------------------------------------------------
 * Shared Monochrome E-Ink LVGL Widget Factories
 * ------------------------------------------------------------------------- */
void ibr_lv_set_role(const ibr_lvgl_shell_t *sh, lv_obj_t *obj,
                     ibr_lvgl_content_role_t role) {
    if (sh != NULL && obj != NULL && sh->on_set_content_role != NULL) {
        sh->on_set_content_role(sh->host_ctx, obj, role);
    }
}

void ibr_lv_attach_haptic(const ibr_lvgl_shell_t *sh, lv_obj_t *obj) {
    if (sh != NULL && obj != NULL && sh->on_attach_haptic != NULL) {
        sh->on_attach_haptic(sh->host_ctx, obj);
    }
}

static void on_draw_chevron_cb(lv_event_t *e) {
    const ibr_lvgl_shell_t *sh = (const ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *obj              = (lv_obj_t *)lv_event_get_current_target(e);
    lv_layer_t *layer          = lv_event_get_layer(e);
    if (sh == NULL || obj == NULL || layer == NULL) {
        return;
    }

    uint32_t packed = (uint32_t)(uintptr_t)lv_obj_get_user_data(obj);
    uint32_t dir    = packed & 0xFFu;
    bool     inv    = (packed & 0x100u) != 0u;

    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    int32_t cx = (a.x1 + a.x2) / 2;
    int32_t cy = (a.y1 + a.y2) / 2;

    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color       = inv ? ibr_lv_bg(sh) : ibr_lv_fg(sh);
    dsc.width       = ibr_lv_sx(sh, 4);
    dsc.round_start = 1;
    dsc.round_end   = 1;

    if (dir == (uint32_t)IBR_LV_CHEVRON_DOWN) {
        int32_t dx = ibr_lv_sx(sh, 13);
        int32_t dy = ibr_lv_sy(sh, 7);
        dsc.p1.x = (lv_value_precise_t)(cx - dx);
        dsc.p1.y = (lv_value_precise_t)(cy - dy);
        dsc.p2.x = (lv_value_precise_t)cx;
        dsc.p2.y = (lv_value_precise_t)(cy + dy);
        lv_draw_line(layer, &dsc);
        dsc.p1.x = (lv_value_precise_t)cx;
        dsc.p1.y = (lv_value_precise_t)(cy + dy);
        dsc.p2.x = (lv_value_precise_t)(cx + dx);
        dsc.p2.y = (lv_value_precise_t)(cy - dy);
        lv_draw_line(layer, &dsc);
    } else if (dir == (uint32_t)IBR_LV_CHEVRON_RIGHT) {
        int32_t dx = ibr_lv_sx(sh, 6);
        int32_t dy = ibr_lv_sy(sh, 11);
        dsc.p1.x = (lv_value_precise_t)(cx - dx);
        dsc.p1.y = (lv_value_precise_t)(cy - dy);
        dsc.p2.x = (lv_value_precise_t)(cx + dx);
        dsc.p2.y = (lv_value_precise_t)cy;
        lv_draw_line(layer, &dsc);
        dsc.p1.x = (lv_value_precise_t)(cx + dx);
        dsc.p1.y = (lv_value_precise_t)cy;
        dsc.p2.x = (lv_value_precise_t)(cx - dx);
        dsc.p2.y = (lv_value_precise_t)(cy + dy);
        lv_draw_line(layer, &dsc);
    } else {
        /* IBR_LV_CHEVRON_LEFT */
        int32_t dx = ibr_lv_sx(sh, 7);
        int32_t dy = ibr_lv_sy(sh, 13);
        dsc.p1.x = (lv_value_precise_t)(cx + dx);
        dsc.p1.y = (lv_value_precise_t)(cy - dy);
        dsc.p2.x = (lv_value_precise_t)(cx - dx);
        dsc.p2.y = (lv_value_precise_t)cy;
        lv_draw_line(layer, &dsc);
        dsc.p1.x = (lv_value_precise_t)(cx - dx);
        dsc.p1.y = (lv_value_precise_t)cy;
        dsc.p2.x = (lv_value_precise_t)(cx + dx);
        dsc.p2.y = (lv_value_precise_t)(cy + dy);
        lv_draw_line(layer, &dsc);
    }
}

static lv_obj_t *make_chevron_glyph(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                                    ibr_lv_chevron_t dir, bool inverted,
                                    int32_t x, int32_t y, int32_t w, int32_t h) {
    lv_obj_t *g = ibr_lv_make_box(parent, x, y, w, h);
    lv_obj_set_style_bg_opa(g, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(g, LV_OBJ_FLAG_CLICKABLE);
    uint32_t packed = (uint32_t)dir | (inverted ? 0x100u : 0u);
    lv_obj_set_user_data(g, (void *)(uintptr_t)packed);
    lv_obj_add_event_cb(g, on_draw_chevron_cb, LV_EVENT_DRAW_MAIN, (void *)(uintptr_t)sh);
    return g;
}

lv_obj_t *ibr_lv_make_box(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h) {
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    return obj;
}

/* Flatten newlines, tabs, and wide Unicode spaces (e.g. U+2003 EM SPACE, U+3000)
 * into single ASCII spaces so single-line LVGL labels never wrap or overlap rows. */
static void set_single_line_text(lv_obj_t *lbl, const char *text) {
    if (text == NULL || text[0] == '\0') {
        lv_label_set_text(lbl, "");
        return;
    }
    char flat[256];
    size_t out = 0u;
    bool prev_sp = true;
    const unsigned char *p = (const unsigned char *)text;
    while (*p != '\0' && out + 1u < sizeof(flat)) {
        bool is_ws = false;
        size_t adv = 1u;
        if (*p == '\r' || *p == '\n' || *p == '\t' || *p == ' ') {
            is_ws = true;
        } else if (p[0] == 0xC2u && p[1] == 0xA0u) {
            is_ws = true;
            adv   = 2u;
        } else if (p[0] == 0xE2u && p[1] == 0x80u && p[2] >= 0x80u && p[2] <= 0x8Bu) {
            is_ws = true;
            adv   = 3u;
        } else if (p[0] == 0xE3u && p[1] == 0x80u && p[2] == 0x80u) {
            is_ws = true;
            adv   = 3u;
        }
        if (is_ws) {
            if (!prev_sp) {
                flat[out++] = ' ';
                prev_sp     = true;
            }
            p += adv;
        } else {
            flat[out++] = (char)(*p++);
            prev_sp     = false;
        }
    }
    /* Avoid splitting a multi-byte UTF-8 sequence if truncated at buffer end */
    if (*p != '\0') {
        while (out > 0u && ((unsigned char)flat[out - 1u] & 0xC0u) == 0x80u) {
            out--;
        }
        if (out > 0u && ((unsigned char)flat[out - 1u] & 0x80u) != 0u) {
            out--;
        }
    }
    while (out > 0u && flat[out - 1u] == ' ') {
        out--;
    }
    flat[out] = '\0';
    lv_label_set_text(lbl, flat);
}

lv_obj_t *ibr_lv_make_label(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                            const char *text, const lv_font_t *font,
                            lv_text_align_t align, bool wrap) {
    const lv_font_t *f = (font != NULL) ? font : ibr_lv_font_body(sh);
    lv_obj_t *lbl = lv_label_create(parent);
    lv_obj_remove_style_all(lbl);
    if (wrap) {
        lv_label_set_text(lbl, (text != NULL) ? text : "");
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_WRAP);
    } else {
        set_single_line_text(lbl, text);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_DOTS);
        if (f != NULL && f->line_height > 0) {
            lv_obj_set_height(lbl, (int32_t)f->line_height);
        }
    }
    lv_obj_set_style_text_font(lbl, f, 0);
    lv_obj_set_style_text_color(lbl, ibr_lv_fg(sh), 0);
    lv_obj_set_style_text_align(lbl, align, 0);
    return lbl;
}

lv_obj_t *ibr_lv_make_pill_btn(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                               const char *label, int32_t x, int32_t y,
                               int32_t w, int32_t h, bool active,
                               lv_event_cb_t cb, void *user_data) {
    lv_obj_t *btn = ibr_lv_make_box(parent, x, y, w, h);
    lv_color_t fg = ibr_lv_fg(sh);
    lv_color_t bg = ibr_lv_bg(sh);
    lv_obj_set_style_bg_color(btn, active ? fg : bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, ibr_lv_sx(sh, 2), 0);
    lv_obj_set_style_border_color(btn, fg, 0);
    lv_obj_set_style_radius(btn, ibr_lv_sx(sh, 10), 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    {
        int32_t min_hit = ibr_lv_sy(sh, 84);
        int32_t ext = (h < min_hit) ? ((min_hit - h + 1) / 2) : 0;
        int32_t min_ext = ibr_lv_sx(sh, 6);
        if (ext < min_ext) ext = min_ext;
        lv_obj_set_ext_click_area(btn, ext);
    }
    ibr_lv_attach_haptic(sh, btn);
    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    }

    const lv_font_t *bf = active ? ibr_lv_font_emphasis(sh) : ibr_lv_font_body(sh);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_obj_remove_style_all(lbl);
    set_single_line_text(lbl, label);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(lbl, (w > 12) ? (w - 12) : w);
    if (bf != NULL && bf->line_height > 0) {
        lv_obj_set_height(lbl, (int32_t)bf->line_height);
    }
    lv_obj_set_style_text_font(lbl, bf, 0);
    lv_obj_set_style_text_color(lbl, active ? bg : fg, 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(lbl);
    return btn;
}

lv_obj_t *ibr_lv_make_chevron_btn(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                                  ibr_lv_chevron_t dir, int32_t x, int32_t y,
                                  int32_t w, int32_t h,
                                  lv_event_cb_t cb, void *user_data) {
    lv_obj_t *btn = ibr_lv_make_box(parent, x, y, w, h);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(btn, ibr_lv_sx(sh, 12));
    ibr_lv_attach_haptic(sh, btn);
    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    }
    int32_t gw = ibr_lv_sx(sh, 40);
    int32_t gh = ibr_lv_sy(sh, 40);
    (void)make_chevron_glyph(sh, btn, dir, false, (w - gw) / 2, (h - gh) / 2, gw, gh);
    return btn;
}

lv_obj_t *ibr_lv_make_row_btn(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                              const char *title, const char *right_text,
                              int32_t x, int32_t y, int32_t w, int32_t h,
                              bool show_chevron, bool active, bool show_divider,
                              lv_event_cb_t cb, void *user_data) {
    lv_obj_t *row = ibr_lv_make_box(parent, x, y, w, h);
    lv_color_t fg = ibr_lv_fg(sh);
    lv_color_t bg = ibr_lv_bg(sh);
    lv_obj_set_style_bg_color(row, active ? fg : bg, 0);
    lv_obj_set_style_bg_opa(row, active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    ibr_lv_attach_haptic(sh, row);
    if (cb != NULL) {
        lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user_data);
    }

    int32_t pad_h = ibr_lv_sx(sh, 24);
    int32_t right_end = w - pad_h;
    if (show_chevron) {
        int32_t cw = ibr_lv_sx(sh, 28);
        int32_t ch = ibr_lv_sy(sh, 32);
        (void)make_chevron_glyph(sh, row, IBR_LV_CHEVRON_RIGHT, active,
                                 right_end - cw, (h - ch) / 2, cw, ch);
        right_end -= cw + ibr_lv_sx(sh, 8);
    }

    if (right_text != NULL && right_text[0] != '\0') {
        const lv_font_t *rf = ibr_lv_font_caption(sh);
        lv_point_t rsz;
        rsz.x = 0;
        rsz.y = 0;
        lv_text_get_size(&rsz, right_text, rf, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int32_t rw = rsz.x + ibr_lv_sx(sh, 10);
        if (rw > w / 3) rw = w / 3;
        lv_obj_t *rl = ibr_lv_make_label(sh, row, right_text, rf, LV_TEXT_ALIGN_RIGHT, false);
        lv_obj_set_style_text_color(rl, active ? bg : fg, 0);
        lv_obj_set_width(rl, rw);
        lv_obj_set_pos(rl, right_end - rw, (h - (int32_t)rf->line_height) / 2);
        lv_obj_clear_flag(rl, LV_OBJ_FLAG_CLICKABLE);
        right_end -= rw + ibr_lv_sx(sh, 12);
    }

    const lv_font_t *tf = active ? ibr_lv_font_emphasis(sh) : ibr_lv_font_body(sh);
    lv_obj_t *tl = ibr_lv_make_label(sh, row, title, tf, LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_style_text_color(tl, active ? bg : fg, 0);
    int32_t tw = right_end - pad_h;
    lv_obj_set_width(tl, (tw > 20) ? tw : 20);
    lv_obj_set_pos(tl, pad_h, (h - (int32_t)tf->line_height) / 2);
    lv_obj_clear_flag(tl, LV_OBJ_FLAG_CLICKABLE);

    if (show_divider) {
        ibr_lv_make_divider(sh, row, pad_h, h - 1, (w > 2 * pad_h) ? (w - 2 * pad_h) : w);
    }
    return row;
}

lv_obj_t *ibr_lv_make_switch_row(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                                 const char *title, int32_t x, int32_t y,
                                 int32_t w, int32_t h, bool is_on,
                                 bool show_divider,
                                 lv_event_cb_t cb, void *user_data) {
    lv_obj_t *row = ibr_lv_make_box(parent, x, y, w, h);
    lv_color_t fg = ibr_lv_fg(sh);
    lv_color_t bg = ibr_lv_bg(sh);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    ibr_lv_attach_haptic(sh, row);
    if (cb != NULL) {
        lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user_data);
    }

    int32_t pad_h    = ibr_lv_sx(sh, 24);
    int32_t track_w  = ibr_lv_sx(sh, 74);
    int32_t track_h  = ibr_lv_sy(sh, 40);
    int32_t border_w = ibr_lv_sx(sh, 3);
    int32_t track_x  = w - pad_h - track_w;
    int32_t track_y  = (h - track_h) / 2;

    lv_obj_t *track = ibr_lv_make_box(row, track_x, track_y, track_w, track_h);
    lv_obj_set_style_radius(track, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(track, border_w, 0);
    lv_obj_set_style_border_color(track, fg, 0);
    lv_obj_set_style_bg_color(track, is_on ? fg : bg, 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_clear_flag(track, LV_OBJ_FLAG_CLICKABLE);

    /* LVGL child coordinates are relative to track's content area (inset by border_w).
     * Match knob diameter parity to inner_h so the dot sits strictly on the centerline
     * with equal top, bottom, and endcap margins across all display scales. */
    int32_t inner_w = track_w - 2 * border_w;
    int32_t inner_h = track_h - 2 * border_w;
    int32_t knob_d  = ibr_lv_sy(sh, 26);
    if (knob_d > inner_h - 2) {
        knob_d = (inner_h > 4) ? (inner_h - 2) : inner_h;
    }
    if (knob_d > 2 && ((inner_h - knob_d) & 1) != 0) {
        knob_d--;
    }
    int32_t knob_pad = (inner_h > knob_d) ? ((inner_h - knob_d) / 2) : 0;
    int32_t knob_x   = is_on ? (inner_w - knob_d - knob_pad) : knob_pad;
    int32_t knob_y   = knob_pad;
    lv_obj_t *knob   = ibr_lv_make_box(track, knob_x, knob_y, knob_d, knob_d);
    lv_obj_set_style_radius(knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(knob, is_on ? bg : fg, 0);
    lv_obj_set_style_bg_opa(knob, LV_OPA_COVER, 0);
    lv_obj_clear_flag(knob, LV_OBJ_FLAG_CLICKABLE);

    const lv_font_t *sf = ibr_lv_font_caption(sh);
    int32_t sw = ibr_lv_sx(sh, 54);
    int32_t sx = track_x - sw - ibr_lv_sx(sh, 10);
    lv_obj_t *sl = ibr_lv_make_label(sh, row, is_on ? "已开" : "已关", sf,
                                     LV_TEXT_ALIGN_RIGHT, false);
    lv_obj_set_width(sl, sw);
    lv_obj_set_pos(sl, sx, (h - (int32_t)sf->line_height) / 2);
    lv_obj_clear_flag(sl, LV_OBJ_FLAG_CLICKABLE);

    const lv_font_t *tf = ibr_lv_font_body(sh);
    lv_obj_t *tl = ibr_lv_make_label(sh, row, title, tf, LV_TEXT_ALIGN_LEFT, false);
    int32_t tw = sx - pad_h - ibr_lv_sx(sh, 8);
    lv_obj_set_width(tl, (tw > 20) ? tw : 20);
    lv_obj_set_pos(tl, pad_h, (h - (int32_t)tf->line_height) / 2);
    lv_obj_clear_flag(tl, LV_OBJ_FLAG_CLICKABLE);

    if (show_divider) {
        ibr_lv_make_divider(sh, row, pad_h, h - 1, (w > 2 * pad_h) ? (w - 2 * pad_h) : w);
    }
    return row;
}

void ibr_lv_make_divider(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                         int32_t x, int32_t y, int32_t w) {
    lv_obj_t *line = ibr_lv_make_box(parent, x, y, w, 1);
    lv_obj_set_style_bg_color(line, ibr_lv_fg(sh), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    lv_obj_clear_flag(line, LV_OBJ_FLAG_CLICKABLE);
}
