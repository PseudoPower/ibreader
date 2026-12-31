#include "ibr_ui_internal.h"

static const char *image_mode_name(uint8_t mode) {
    switch (mode) {
        case (uint8_t)RD_IMAGE_ALL:         return "全部显示";
        case (uint8_t)RD_IMAGE_INLINE_ONLY: return "仅行内图";
        case (uint8_t)RD_IMAGE_ALT_ONLY:    return "文本占位";
        case (uint8_t)RD_IMAGE_HIDDEN:      return "隐藏插图";
        default:                            return "全部显示";
    }
}

/* -------------------------------------------------------------------------
 * Top Status Bar (for LIST and non-reader views)
 * ------------------------------------------------------------------------- */
static int32_t render_top_status_bar(ibr_shell_t *sh, const char *heading,
                                     const char *status_text) {
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    uint16_t hdr_px  = (fb->width >= 480u) ? 20u : 14u;
    uint16_t meta_px = (fb->width >= 480u) ? 15u : 11u;
    const rd_face_t *hface = ibr_resolve_ui_face(&sh->pal.ui_font, hdr_px, true);
    const rd_face_t *mface = ibr_resolve_ui_face(&sh->pal.ui_font, meta_px, false);
    int32_t bar_h = (hface != NULL && hface->line_height > 0)
                  ? ((int32_t)hface->line_height + 16)
                  : 42;
    int32_t pad = (fb->width >= 480u) ? 16 : 8;

    ibr_fb_fill_rect(fb, 0, 0, (int32_t)fb->width, bar_h,
                     (fb->fmt == IKB_PIX_I1) ? 0xFFu : 0xF4u);
    ibr_fb_fill_rect(fb, 0, bar_h - 2, (int32_t)fb->width, 2, 0x00u);

    /* Right side: [status_text] [在线/离线] [85%] */
    ibr_strbuf_t sb;
    ibr_sb_init(&sb, sh->fmt_b, sizeof(sh->fmt_b));
    if (status_text != NULL && status_text[0] != '\0') {
        ibr_sb_str(&sb, status_text);
        ibr_sb_str(&sb, "  ");
    }
    if (sh->pal.sys.network_online != NULL) {
        bool on = sh->pal.sys.network_online(sh->pal.sys.ctx);
        ibr_sb_str(&sb, on ? "在线" : "离线");
    }
    if (sh->pal.sys.battery_percent != NULL) {
        int8_t bat = sh->pal.sys.battery_percent(sh->pal.sys.ctx);
        if (bat >= 0) {
            if (sb.len > 0u) {
                ibr_sb_str(&sb, "  ");
            }
            ibr_sb_i32(&sb, (int32_t)bat);
            ibr_sb_ch(&sb, '%');
        }
    }

    int32_t right_w = 0;
    if (mface != NULL && sb.len > 0u) {
        right_w = ibr_measure_utf8(mface, sh->fmt_b, sb.len);
        int32_t max_rw = (int32_t)fb->width / 2;
        if (right_w > max_rw) {
            right_w = max_rw;
        }
        int32_t rx = (int32_t)fb->width - pad - right_w;
        int32_t rbase = (bar_h - (int32_t)mface->line_height) / 2 + (int32_t)mface->ascent;
        (void)ibr_fb_draw_utf8_clipped(fb, mface, rx, rbase, right_w + 4,
                                       sh->fmt_b, sb.len, false, 0x22u);
    }

    /* Left side: heading ( fallback to active provider display_name ) */
    const char *title = heading;
    if ((title == NULL || title[0] == '\0')) {
        const ibr_provider_t *ap = ibr_core_provider_desc(
            sh->core, ibr_core_active_provider_index(sh->core));
        if (ap != NULL) {
            title = ap->display_name;
        }
    }
    if (title != NULL && hface != NULL) {
        int32_t avail_w = (int32_t)fb->width - pad * 2 - right_w - 12;
        if (avail_w > 16) {
            int32_t hbase = (bar_h - (int32_t)hface->line_height) / 2 + (int32_t)hface->ascent;
            (void)ibr_fb_draw_utf8_clipped(fb, hface, pad, hbase, avail_w,
                                           title, strlen(title), true, 0x00u);
        }
    }
    return bar_h;
}

/* -------------------------------------------------------------------------
 * IBR_VIEW_LIST Renderer (5 cover cards/page OR 10 compact indented rows/page)
 * ------------------------------------------------------------------------- */
static void render_list_toolbar(ibr_shell_t *sh, int32_t *inout_y, int32_t pad) {
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    const ibr_list_view_t *lv = &ibr_core_current_view(sh->core)->list;
    uint8_t base_cnt = (lv->toolbar_actions != NULL) ? lv->toolbar_count : 0u;
    uint32_t pcnt    = ibr_core_provider_count(sh->core);
    bool has_switch  = (pcnt > 1u);
    uint8_t total    = base_cnt + (has_switch ? 1u : 0u);
    sh->hit_toolbar_count = 0u;
    if (total == 0u) {
        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
        return;
    }
    if (total > IBR_MAX_TOOLBAR_BTNS) {
        total = IBR_MAX_TOOLBAR_BTNS;
    }
    if (sh->list_toolbar_focus >= total) {
        sh->list_toolbar_focus = (uint8_t)(total - 1u);
    }

    uint16_t btn_px = (fb->width >= 480u) ? 16u : 12u;
    const rd_face_t *bface = ibr_resolve_ui_face(&sh->pal.ui_font, btn_px, false);
    int32_t row_h = (bface != NULL && bface->line_height > 0)
                  ? ((int32_t)bface->line_height + 14)
                  : 34;
    int32_t y0        = *inout_y;
    int32_t cur_x     = pad;
    int32_t cur_y     = y0;
    int32_t max_row_w = (int32_t)fb->width - pad * 2;

    for (uint8_t i = 0u; i < total; i++) {
        const char *label = NULL;
        uint32_t act_id   = 0u;
        bool active_sel   = false;
        if (i < base_cnt) {
            label      = lv->toolbar_actions[i].label;
            act_id     = lv->toolbar_actions[i].action_id;
            active_sel = lv->toolbar_actions[i].selected;
        } else {
            ibr_strbuf_t sb;
            ibr_sb_init(&sb, sh->fmt_a, sizeof(sh->fmt_a));
            ibr_sb_str(&sb, "书源 ");
            ibr_sb_u32(&sb, ibr_core_active_provider_index(sh->core) + 1u);
            ibr_sb_ch(&sb, '/');
            ibr_sb_u32(&sb, pcnt);
            label  = sh->fmt_a;
            act_id = IBR_SYNTH_SWITCH_ACT_ID;
        }
        if (label == NULL) {
            label = "?";
        }
        bool focused = sh->list_focus_toolbar && (sh->list_toolbar_focus == i);
        int32_t tw = (bface != NULL) ? ibr_measure_utf8(bface, label, strlen(label)) : 40;
        int32_t bw = tw + 20;
        if (max_row_w > 24 && bw > max_row_w) {
            bw = max_row_w;
        }
        if (cur_x > pad && cur_x + bw > (int32_t)fb->width - pad) {
            /* Wrap onto next toolbar row instead of clipping trailing buttons
             * (notably the synthetic provider switch button on 480px panels). */
            if ((cur_y - y0) + row_h * 2 > (int32_t)fb->height / 3) {
                break;
            }
            cur_x = pad;
            cur_y += row_h;
        }
        int32_t by = cur_y + 4;
        int32_t bh = row_h - 8;
        if (focused || active_sel) {
            ibr_fb_fill_rect(fb, cur_x, by, bw, bh, 0x00u);
        } else {
            ibr_fb_fill_rect(fb, cur_x, by, bw, bh, 0xFFu);
            ibr_fb_stroke_rect(fb, cur_x, by, bw, bh, 1, 0x00u);
        }
        if (bface != NULL) {
            int32_t base_y = by + (bh - (int32_t)bface->line_height) / 2 + (int32_t)bface->ascent;
            int32_t text_w = (bw > 20) ? (bw - 16) : (bw - 4);
            (void)ibr_fb_draw_utf8_clipped(fb, bface, cur_x + 10, base_y, text_w,
                                           label, strlen(label), focused,
                                           (focused || active_sel) ? 0xFFu : 0x00u);
        }
        uint8_t k = sh->hit_toolbar_count++;
        sh->hit_toolbar[k].x = (int16_t)cur_x;
        sh->hit_toolbar[k].y = (int16_t)by;
        sh->hit_toolbar[k].w = (int16_t)bw;
        sh->hit_toolbar[k].h = (int16_t)bh;
        sh->hit_toolbar_act[k] = act_id;
        cur_x += bw + 8;
    }

    if (sh->hit_toolbar_count == 0u) {
        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
    } else if (sh->list_toolbar_focus >= sh->hit_toolbar_count) {
        sh->list_toolbar_focus = (uint8_t)(sh->hit_toolbar_count - 1u);
    }

    int32_t total_h = (cur_y - y0) + row_h;
    ibr_fb_fill_rect(fb, 0, y0 + total_h - 1, (int32_t)fb->width, 1, 0x99u);
    *inout_y = y0 + total_h;
}

static void render_list_card_row(ibr_shell_t *sh, int32_t rx, int32_t ry,
                                 int32_t rw, int32_t rh, bool selected,
                                 const ibr_list_item_t *it) {
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    uint16_t t_px = (fb->width >= 480u) ? 20u : 14u;
    uint16_t s_px = (fb->width >= 480u) ? 16u : 12u;
    const rd_face_t *tface = ibr_resolve_ui_face(&sh->pal.ui_font, t_px, true);
    const rd_face_t *sface = ibr_resolve_ui_face(&sh->pal.ui_font, s_px, false);

    ibr_fb_fill_rect(fb, rx, ry, rw, rh - 4, 0xFFu);
    ibr_fb_stroke_rect(fb, rx, ry, rw, rh - 4, selected ? 3 : 1,
                       selected ? 0x00u : 0x88u);

    int32_t cov_h = rh - 18;
    if (cov_h < 24) {
        cov_h = 24;
    }
    int32_t cov_w = (cov_h * 3) / 4;
    int32_t cov_x = rx + 10;
    int32_t cov_y = ry + 7;

    if (it->cover != NULL && it->cover->pixels != NULL
        && it->cover->width > 0u && it->cover->height > 0u) {
        ibr_fb_blit_l8(fb, cov_x, cov_y, cov_w, cov_h, it->cover, true);
        ibr_fb_stroke_rect(fb, cov_x, cov_y, cov_w, cov_h, 1, 0x00u);
    } else {
        ibr_fb_fill_rect(fb, cov_x, cov_y, cov_w, cov_h,
                         (fb->fmt == IKB_PIX_I1) ? 0xFFu : 0xECu);
        ibr_fb_stroke_rect(fb, cov_x, cov_y, cov_w, cov_h, 1, 0x00u);
        if (sface != NULL) {
            const char *tag = "IKB";
            int32_t tw = ibr_measure_utf8(sface, tag, 3u);
            int32_t bx = cov_x + (cov_w - tw) / 2;
            int32_t by = cov_y + (cov_h - (int32_t)sface->line_height) / 2 + (int32_t)sface->ascent;
            (void)ibr_fb_draw_utf8_clipped(fb, sface, bx, by, cov_w - 2, tag, 3u, true, 0x00u);
        }
    }

    int32_t tx = cov_x + cov_w + 14;
    int32_t tw_avail = (rx + rw - 12) - tx;
    if (tw_avail <= 16) {
        return;
    }

    /* Highlight banner behind text block when selected (keeps cover un-inverted!) */
    uint8_t fg_main = 0x00u;
    uint8_t fg_sub  = 0x33u;
    if (selected) {
        ibr_fb_fill_rect(fb, tx - 6, ry + 6, tw_avail + 10, rh - 16, 0x00u);
        fg_main = 0xFFu;
        fg_sub  = 0xE0u;
    }

    if (tface != NULL && it->title != NULL) {
        int32_t base1 = ry + 14 + (int32_t)tface->ascent;
        (void)ibr_fb_draw_utf8_clipped(fb, tface, tx, base1, tw_avail,
                                       it->title, strlen(it->title), true, fg_main);
    }
    if (sface != NULL && it->subtitle != NULL && it->subtitle[0] != '\0') {
        int32_t lh1 = (tface != NULL) ? (int32_t)tface->line_height : 22;
        int32_t base2 = ry + 18 + lh1 + (int32_t)sface->ascent;
        (void)ibr_fb_draw_utf8_clipped(fb, sface, tx, base2, tw_avail,
                                       it->subtitle, strlen(it->subtitle), false, fg_sub);
    }
    if (sface != NULL && (it->badge != NULL || it->meta_right != NULL)) {
        int32_t base3 = ry + rh - 14;
        if (it->badge != NULL && it->badge[0] != '\0') {
            (void)ibr_fb_draw_utf8_clipped(fb, sface, tx, base3, tw_avail / 2,
                                           it->badge, strlen(it->badge), true, fg_main);
        }
        if (it->meta_right != NULL && it->meta_right[0] != '\0') {
            int32_t mw = ibr_measure_utf8(sface, it->meta_right, strlen(it->meta_right));
            if (mw > tw_avail / 2) {
                mw = tw_avail / 2;
            }
            (void)ibr_fb_draw_utf8_clipped(fb, sface, rx + rw - 12 - mw, base3,
                                           mw + 4, it->meta_right,
                                           strlen(it->meta_right), false, fg_sub);
        }
    }
}

static void render_list_compact_row(ibr_shell_t *sh, int32_t rx, int32_t ry,
                                    int32_t rw, int32_t rh, bool selected,
                                    const ibr_list_item_t *it) {
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    uint16_t b_px = (fb->width >= 480u) ? 18u : 13u;
    const rd_face_t *bface = ibr_resolve_ui_face(&sh->pal.ui_font, b_px, false);

    if (selected) {
        ibr_fb_fill_rect(fb, rx, ry, rw, rh - 1, 0x00u);
    } else {
        ibr_fb_fill_rect(fb, rx, ry + rh - 1, rw, 1, 0xCCCCCCu & 0xFFu);
    }
    if (bface == NULL) {
        return;
    }

    uint8_t fg = selected ? 0xFFu : 0x00u;
    int32_t indent = (int32_t)it->indent_level * 16;
    if (indent > rw / 2) {
        indent = rw / 2;
    }
    int32_t tx = rx + 8 + indent;
    int32_t base_y = ry + (rh - (int32_t)bface->line_height) / 2 + (int32_t)bface->ascent;

    int32_t right_reserve = 8;
    if (it->meta_right != NULL && it->meta_right[0] != '\0') {
        int32_t mw = ibr_measure_utf8(bface, it->meta_right, strlen(it->meta_right));
        if (mw > rw / 3) {
            mw = rw / 3;
        }
        (void)ibr_fb_draw_utf8_clipped(fb, bface, rx + rw - 8 - mw, base_y, mw + 4,
                                       it->meta_right, strlen(it->meta_right),
                                       false, selected ? 0xE0u : 0x44u);
        right_reserve = mw + 16;
    }
    if (it->badge != NULL && it->badge[0] != '\0') {
        int32_t bw = ibr_measure_utf8(bface, it->badge, strlen(it->badge));
        if (bw < rw / 4) {
            (void)ibr_fb_draw_utf8_clipped(fb, bface, rx + rw - right_reserve - bw,
                                           base_y, bw + 4, it->badge,
                                           strlen(it->badge), true, fg);
            right_reserve += bw + 10;
        }
    }

    int32_t avail = (rx + rw - right_reserve) - tx;
    if (avail > 8 && it->title != NULL) {
        (void)ibr_fb_draw_utf8_clipped(fb, bface, tx, base_y, avail,
                                       it->title, strlen(it->title), selected, fg);
    }
}

void ibr_ui_render_list_view(ibr_shell_t *sh) {
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    const ibr_list_view_t *lv = &ibr_core_current_view(sh->core)->list;
    ibr_fb_clear(fb, 0xFFu);
    memset(&sh->hit_prev_page, 0, sizeof(sh->hit_prev_page));
    memset(&sh->hit_next_page, 0, sizeof(sh->hit_next_page));
    sh->hit_row_count = 0u;

    int32_t pad = (fb->width >= 480u) ? 16 : 8;
    int32_t top_y = render_top_status_bar(sh, lv->heading, lv->status_text);
    render_list_toolbar(sh, &top_y, pad);

    uint16_t ftr_px = (fb->width >= 480u) ? 16u : 12u;
    const rd_face_t *fface = ibr_resolve_ui_face(&sh->pal.ui_font, ftr_px, false);
    int32_t ftr_h = (fface != NULL && fface->line_height > 0)
                  ? ((int32_t)fface->line_height + 16)
                  : 36;
    int32_t list_y = top_y + 6;
    int32_t list_h = (int32_t)fb->height - ftr_h - list_y - 4;
    if (list_h < 40) {
        list_h = 40;
    }

    uint32_t per_page    = ibr_core_list_per_page(sh->core);
    uint32_t total_items = lv->item_count;
    uint32_t total_pages = ibr_core_list_page_count(sh->core);
    uint32_t cur_sel     = ibr_core_list_selected(sh->core);
    uint32_t cur_page    = ibr_core_list_page(sh->core);

    if (total_items == 0u || lv->get_item == NULL) {
        const char *empty = "暂无内容";
        if (fface != NULL) {
            int32_t ew = ibr_measure_utf8(fface, empty, strlen(empty));
            int32_t ex = ((int32_t)fb->width - ew) / 2;
            int32_t ey = list_y + list_h / 2 + (int32_t)fface->ascent / 2;
            (void)ibr_fb_draw_utf8_clipped(fb, fface, ex, ey,
                                           (int32_t)fb->width - pad * 2,
                                           empty, strlen(empty), false, 0x44u);
        }
    } else {
        void *prov_ctx = ibr_core_provider_ctx(
            sh->core, ibr_core_active_provider_index(sh->core));
        int32_t row_h = list_h / (int32_t)per_page;
        if (row_h < 18) {
            row_h = 18;
        }
        uint32_t start_idx = cur_page * per_page;
        int32_t rw = (int32_t)fb->width - pad * 2;

        for (uint32_t r = 0u; r < per_page && (start_idx + r) < total_items; r++) {
            uint32_t abs_idx = start_idx + r;
            memset(&sh->scratch_item, 0, sizeof(sh->scratch_item));
            if (!lv->get_item(prov_ctx, abs_idx, &sh->scratch_item)) {
                continue;
            }
            int32_t ry = list_y + (int32_t)r * row_h;
            bool sel = (!sh->list_focus_toolbar) && (abs_idx == cur_sel);
            if (lv->with_covers) {
                render_list_card_row(sh, pad, ry, rw, row_h, sel, &sh->scratch_item);
            } else {
                render_list_compact_row(sh, pad, ry, rw, row_h, sel, &sh->scratch_item);
            }
            if (r < 12u) {
                sh->hit_rows[r].x = (int16_t)pad;
                sh->hit_rows[r].y = (int16_t)ry;
                sh->hit_rows[r].w = (int16_t)rw;
                sh->hit_rows[r].h = (int16_t)row_h;
                sh->hit_row_count = (uint8_t)(r + 1u);
            }
        }
    }

    /* Bottom pagination bar */
    int32_t fy = (int32_t)fb->height - ftr_h;
    ibr_fb_fill_rect(fb, 0, fy, (int32_t)fb->width, 1, 0x00u);
    if (fface != NULL) {
        int32_t fbase = fy + (ftr_h - (int32_t)fface->line_height) / 2 + (int32_t)fface->ascent;
        const char *prev_lbl = "< 上一页";
        const char *next_lbl = "下一页 >";
        int32_t pw = ibr_measure_utf8(fface, prev_lbl, strlen(prev_lbl));
        int32_t nw = ibr_measure_utf8(fface, next_lbl, strlen(next_lbl));

        (void)ibr_fb_draw_utf8_clipped(fb, fface, pad, fbase, pw + 8,
                                       prev_lbl, strlen(prev_lbl), false,
                                       (cur_page > 0u) ? 0x00u : 0x88u);
        (void)ibr_fb_draw_utf8_clipped(fb, fface, (int32_t)fb->width - pad - nw,
                                       fbase, nw + 8, next_lbl, strlen(next_lbl),
                                       false,
                                       (cur_page + 1u < total_pages) ? 0x00u : 0x88u);

        sh->hit_prev_page.x = 0;
        sh->hit_prev_page.y = (int16_t)fy;
        sh->hit_prev_page.w = (int16_t)(pad + pw + 16);
        sh->hit_prev_page.h = (int16_t)ftr_h;

        sh->hit_next_page.x = (int16_t)((int32_t)fb->width - pad - nw - 16);
        sh->hit_next_page.y = (int16_t)fy;
        sh->hit_next_page.w = (int16_t)(pad + nw + 16);
        sh->hit_next_page.h = (int16_t)ftr_h;

        ibr_strbuf_t sb;
        ibr_sb_init(&sb, sh->fmt_a, sizeof(sh->fmt_a));
        ibr_sb_u32(&sb, cur_page + 1u);
        ibr_sb_str(&sb, " / ");
        ibr_sb_u32(&sb, total_pages);
        int32_t cw = ibr_measure_utf8(fface, sh->fmt_a, sb.len);
        (void)ibr_fb_draw_utf8_clipped(fb, fface, ((int32_t)fb->width - cw) / 2,
                                       fbase, cw + 8, sh->fmt_a, sb.len, true, 0x00u);
    }
}

/* -------------------------------------------------------------------------
 * IBR_VIEW_MODAL Renderer (Title + Wrapped Body + QR/Bitmap + Progress + Buttons)
 * ------------------------------------------------------------------------- */
static void render_modal_switch_pill(ibr_shell_t *sh, int32_t top_y) {
    uint32_t pcnt = ibr_core_provider_count(sh->core);
    if (pcnt <= 1u) {
        return;
    }
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    uint16_t spx = (fb->width >= 480u) ? 15u : 11u;
    const rd_face_t *sface = ibr_resolve_ui_face(&sh->pal.ui_font, spx, false);
    if (sface == NULL) {
        return;
    }
    ibr_strbuf_t sb;
    ibr_sb_init(&sb, sh->fmt_a, sizeof(sh->fmt_a));
    ibr_sb_str(&sb, "切换书源 ");
    ibr_sb_u32(&sb, ibr_core_active_provider_index(sh->core) + 1u);
    ibr_sb_ch(&sb, '/');
    ibr_sb_u32(&sb, pcnt);
    int32_t pw = ibr_measure_utf8(sface, sh->fmt_a, sb.len) + 16;
    int32_t ph = (int32_t)sface->line_height + 10;
    int32_t px = (int32_t)fb->width - pw - 14;
    int32_t py = top_y + 6;
    ibr_fb_stroke_rect(fb, px, py, pw, ph, 1, 0x00u);
    (void)ibr_fb_draw_utf8_clipped(fb, sface, px + 8,
                                   py + 5 + (int32_t)sface->ascent,
                                   pw - 12, sh->fmt_a, sb.len, false, 0x00u);
    sh->hit_switch_pill.x = (int16_t)px;
    sh->hit_switch_pill.y = (int16_t)py;
    sh->hit_switch_pill.w = (int16_t)pw;
    sh->hit_switch_pill.h = (int16_t)ph;
}

static void render_modal_progress_and_buttons(ibr_shell_t *sh,
                                              const rd_face_t *bface,
                                              int32_t card_x, int32_t card_y,
                                              int32_t card_w, int32_t card_h,
                                              int32_t cur_y, int32_t body_limit_y) {
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    const ibr_modal_view_t *mv = &ibr_core_current_view(sh->core)->modal;
    int32_t inner_x = card_x + 18;
    int32_t inner_w = card_w - 36;

    if (mv->progress_permille >= 0) {
        int32_t pm = mv->progress_permille;
        if (pm > 1000) pm = 1000;
        int32_t bar_h = 18;
        int32_t py = (cur_y + bar_h + 18 <= body_limit_y) ? cur_y : (body_limit_y - bar_h - 16);
        ibr_fb_fill_rect(fb, inner_x, py, inner_w, bar_h, 0xFFu);
        ibr_fb_stroke_rect(fb, inner_x, py, inner_w, bar_h, 2, 0x00u);
        int32_t fill_w = ((inner_w - 4) * pm) / 1000;
        if (fill_w > 0) {
            ibr_fb_fill_rect(fb, inner_x + 2, py + 2, fill_w, bar_h - 4, 0x00u);
        }
        if (bface != NULL) {
            ibr_strbuf_t sb;
            ibr_sb_init(&sb, sh->fmt_a, sizeof(sh->fmt_a));
            ibr_sb_u32(&sb, (uint32_t)pm / 10u);
            ibr_sb_ch(&sb, '.');
            ibr_sb_u32(&sb, (uint32_t)pm % 10u);
            ibr_sb_ch(&sb, '%');
            int32_t lw = ibr_measure_utf8(bface, sh->fmt_a, sb.len);
            (void)ibr_fb_draw_utf8_clipped(fb, bface,
                                           card_x + (card_w - lw) / 2,
                                           py + bar_h + 4 + (int32_t)bface->ascent,
                                           lw + 8, sh->fmt_a, sb.len, true, 0x00u);
        }
    }

    uint8_t bcnt = (mv->buttons != NULL) ? mv->button_count : 0u;
    if (bcnt > IBR_MAX_MODAL_BTNS) {
        bcnt = IBR_MAX_MODAL_BTNS;
    }
    if (bcnt == 0u) {
        return;
    }
    if (sh->modal_last_count != bcnt) {
        sh->modal_last_count = bcnt;
        sh->modal_btn_focus  = 0u;
        for (uint8_t i = 0u; i < bcnt; i++) {
            if (mv->buttons[i].selected) {
                sh->modal_btn_focus = i;
                break;
            }
        }
    }
    if (sh->modal_btn_focus >= bcnt) {
        sh->modal_btn_focus = 0u;
    }
    int32_t gap = 12;
    int32_t bw  = (inner_w - gap * ((int32_t)bcnt - 1)) / (int32_t)bcnt;
    if (bw < 36) bw = 36;
    int32_t bh  = 40;
    int32_t by  = card_y + card_h - bh - 14;
    for (uint8_t i = 0u; i < bcnt; i++) {
        int32_t bx = inner_x + (int32_t)i * (bw + gap);
        bool sel = (i == sh->modal_btn_focus);
        if (sel) {
            ibr_fb_fill_rect(fb, bx, by, bw, bh, 0x00u);
        } else {
            ibr_fb_fill_rect(fb, bx, by, bw, bh, 0xFFu);
            ibr_fb_stroke_rect(fb, bx, by, bw, bh, 2, 0x00u);
        }
        const char *lbl = (mv->buttons[i].label != NULL) ? mv->buttons[i].label : "OK";
        if (bface != NULL) {
            int32_t lw = ibr_measure_utf8(bface, lbl, strlen(lbl));
            int32_t tx = (lw < bw - 8) ? (bx + (bw - lw) / 2) : (bx + 4);
            int32_t ty = by + (bh - (int32_t)bface->line_height) / 2 + (int32_t)bface->ascent;
            (void)ibr_fb_draw_utf8_clipped(fb, bface, tx, ty, bw - 8,
                                           lbl, strlen(lbl), true,
                                           sel ? 0xFFu : 0x00u);
        }
        sh->hit_modal_btns[i].x = (int16_t)bx;
        sh->hit_modal_btns[i].y = (int16_t)by;
        sh->hit_modal_btns[i].w = (int16_t)bw;
        sh->hit_modal_btns[i].h = (int16_t)bh;
        sh->hit_modal_count = (uint8_t)(i + 1u);
    }
}

void ibr_ui_render_modal_view(ibr_shell_t *sh) {
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    const ibr_modal_view_t *mv = &ibr_core_current_view(sh->core)->modal;
    ibr_fb_clear(fb, 0xFFu);
    sh->hit_modal_count = 0u;
    memset(&sh->hit_switch_pill, 0, sizeof(sh->hit_switch_pill));

    int32_t top_y = render_top_status_bar(sh, mv->title, NULL);
    render_modal_switch_pill(sh, top_y);

    int32_t margin_x = (fb->width >= 480u) ? ((int32_t)fb->width / 10) : 14;
    int32_t avail_h  = (int32_t)fb->height - top_y;
    int32_t card_w   = (int32_t)fb->width - margin_x * 2;
    int32_t card_h   = (avail_h * 78) / 100;
    if (card_h < 220 && avail_h > 220) {
        card_h = 220;
    }
    if (card_h > avail_h - 24) {
        card_h = avail_h - 24;
    }
    int32_t card_x = margin_x;
    int32_t card_y = top_y + (avail_h - card_h) / 2;

    ibr_fb_fill_rect(fb, card_x + 4, card_y + 4, card_w, card_h,
                     (fb->fmt == IKB_PIX_I1) ? 0x00u : 0x55u);
    ibr_fb_fill_rect(fb, card_x, card_y, card_w, card_h, 0xFFu);
    ibr_fb_stroke_rect(fb, card_x, card_y, card_w, card_h, 2, 0x00u);

    const rd_face_t *tface = ibr_resolve_ui_face(&sh->pal.ui_font,
                                                 (fb->width >= 480u) ? 22u : 15u, true);
    const rd_face_t *bface = ibr_resolve_ui_face(&sh->pal.ui_font,
                                                 (fb->width >= 480u) ? 18u : 13u, false);

    int32_t inner_x = card_x + 18;
    int32_t inner_w = card_w - 36;
    int32_t cur_y   = card_y + 16;

    if (tface != NULL && mv->title != NULL && mv->title[0] != '\0') {
        int32_t tw = ibr_measure_utf8(tface, mv->title, strlen(mv->title));
        int32_t tx = (tw < inner_w) ? (inner_x + (inner_w - tw) / 2) : inner_x;
        (void)ibr_fb_draw_utf8_clipped(fb, tface, tx, cur_y + (int32_t)tface->ascent,
                                       inner_w, mv->title, strlen(mv->title), true, 0x00u);
        cur_y += (int32_t)tface->line_height + 10;
        ibr_fb_fill_rect(fb, inner_x, cur_y, inner_w, 1, 0x00u);
        cur_y += 12;
    }

    int32_t body_limit_y = card_y + card_h - ((mv->button_count > 0u) ? 68 : 24);
    if (bface != NULL && mv->body != NULL && mv->body[0] != '\0') {
        int32_t max_bh = (mv->center_image != NULL)
                       ? ((int32_t)bface->line_height * 3 + 12)
                       : (body_limit_y - cur_y);
        if (max_bh > 0) {
            cur_y += ibr_fb_draw_utf8_wrapped(fb, bface, inner_x, cur_y,
                                              inner_w, max_bh,
                                              mv->body, strlen(mv->body),
                                              0x00u, true) + 10;
        }
    }

    if (mv->center_image != NULL && mv->center_image->pixels != NULL
        && mv->center_image->width > 0u && mv->center_image->height > 0u) {
        int32_t avail_img_h = body_limit_y - ((mv->progress_permille >= 0) ? 42 : 8) - cur_y;
        int32_t avail_img_w = inner_w - 16;
        if (avail_img_h > 32 && avail_img_w > 32) {
            int32_t box = (avail_img_w < avail_img_h) ? avail_img_w : avail_img_h;
            if (box > 280) box = 280;
            int32_t ix = card_x + (card_w - box) / 2;
            int32_t iy = cur_y + 4;
            ibr_fb_blit_l8(fb, ix, iy, box, box, mv->center_image, true);
            ibr_fb_stroke_rect(fb, ix - 2, iy - 2, box + 4, box + 4, 1, 0x00u);
            cur_y = iy + box + 12;
        }
    }

    render_modal_progress_and_buttons(sh, bface, card_x, card_y, card_w, card_h,
                                      cur_y, body_limit_y);
}

/* -------------------------------------------------------------------------
 * IBR_VIEW_READER Bottom Reading Footer & Missing-Chapter Banner
 * ------------------------------------------------------------------------- */
void ibr_ui_render_reader_chrome(ibr_shell_t *sh) {
    const rd_session_t *sess = ibr_core_reader_session(sh->core);
    if (sess == NULL) {
        return;
    }
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    (void)rd_session_get_page_info(sess, &sh->scratch_pinfo);
    const rd_page_info_t *pi = &sh->scratch_pinfo;

    uint16_t fpx = (fb->width >= 480u) ? 14u : 11u;
    const rd_face_t *fface = ibr_resolve_ui_face(&sh->pal.ui_font, fpx, false);
    if (fface == NULL) {
        return;
    }

    /* Missing chapter helper banner ("正在加载章节 UID=...  按返回退出") */
    if (pi->missing_chapter) {
        ibr_strbuf_t mb;
        ibr_sb_init(&mb, sh->fmt_a, sizeof(sh->fmt_a));
        ibr_sb_str(&mb, "正在加载章节 #");
        ibr_sb_u32(&mb, pi->chapter_index + 1u);
        ibr_sb_str(&mb, " (UID ");
        ibr_sb_u32(&mb, pi->chapter_uid);
        ibr_sb_str(&mb, ") ...");
        int32_t mw = ibr_measure_utf8(fface, sh->fmt_a, mb.len);
        int32_t mx = ((int32_t)fb->width - mw) / 2;
        if (mx < 12) mx = 12;
        int32_t my = ((int32_t)fb->height * 2) / 3;
        (void)ibr_fb_draw_utf8_clipped(fb, fface, mx, my,
                                       (int32_t)fb->width - 24,
                                       sh->fmt_a, mb.len, false, 0x22u);
    }

    int32_t fh  = (int32_t)fface->line_height + 10;
    int32_t fy  = (int32_t)fb->height - fh;
    int32_t pad = (int32_t)sess->layout_cfg.margin_left;
    if (pad < 10) pad = 10;

    ibr_fb_fill_rect(fb, 0, fy, (int32_t)fb->width, fh, 0xFFu);
    ibr_fb_fill_rect(fb, pad, fy, (int32_t)fb->width - pad * 2, 1, 0x88u);

    /* Right footer: Ch c/C  P p/P  XX.X%  [85%] */
    ibr_strbuf_t rb;
    ibr_sb_init(&rb, sh->fmt_b, sizeof(sh->fmt_b));
    ibr_sb_str(&rb, "Ch ");
    ibr_sb_u32(&rb, pi->chapter_index + 1u);
    ibr_sb_ch(&rb, '/');
    ibr_sb_u32(&rb, sess->chapter_count);
    ibr_sb_str(&rb, "  ");
    ibr_sb_u32(&rb, pi->page_index + 1u);
    ibr_sb_ch(&rb, '/');
    ibr_sb_u32(&rb, pi->page_count);
    ibr_sb_str(&rb, "  ");
    ibr_sb_u32(&rb, pi->progress_permille / 10u);
    ibr_sb_ch(&rb, '.');
    ibr_sb_u32(&rb, pi->progress_permille % 10u);
    ibr_sb_ch(&rb, '%');
    if (sh->pal.sys.battery_percent != NULL) {
        int8_t bat = sh->pal.sys.battery_percent(sh->pal.sys.ctx);
        if (bat >= 0) {
            ibr_sb_str(&rb, "  ");
            ibr_sb_i32(&rb, (int32_t)bat);
            ibr_sb_ch(&rb, '%');
        }
    }

    int32_t rw = ibr_measure_utf8(fface, sh->fmt_b, rb.len);
    int32_t base_y = fy + (fh - (int32_t)fface->line_height) / 2 + (int32_t)fface->ascent;
    int32_t rx = (int32_t)fb->width - pad - rw;
    if (rx < pad) rx = pad;
    (void)ibr_fb_draw_utf8_clipped(fb, fface, rx, base_y,
                                   (int32_t)fb->width - pad - rx + 2,
                                   sh->fmt_b, rb.len, false, 0x33u);

    const char *btitle = ibr_core_current_view(sh->core)->reader.book_title;
    if (btitle != NULL && btitle[0] != '\0' && rx > pad + 32) {
        (void)ibr_fb_draw_utf8_clipped(fb, fface, pad, base_y, rx - pad - 12,
                                       btitle, strlen(btitle), false, 0x33u);
    }
}

/* -------------------------------------------------------------------------
 * IBR_VIEW_SHEET Overlay Drawer (Reader controls + Provider actions + Footnotes)
 * ------------------------------------------------------------------------- */
void ibr_ui_populate_sheet_items(ibr_shell_t *sh) {
    uint8_t n = 0u;

    sh->sheet_kinds[n]   = (uint8_t)IBR_SITEM_FONT_DEC;
    sh->sheet_act_ids[n] = 0u;
    sh->sheet_labels[n]  = "字号缩小 (-)";
    n++;

    sh->sheet_kinds[n]   = (uint8_t)IBR_SITEM_FONT_INC;
    sh->sheet_act_ids[n] = 0u;
    sh->sheet_labels[n]  = "字号放大 (+)";
    n++;

    sh->sheet_kinds[n]   = (uint8_t)IBR_SITEM_IMG_MODE;
    sh->sheet_act_ids[n] = 0u;
    sh->sheet_labels[n]  = "插图显示模式";
    n++;

    sh->sheet_kinds[n]   = (uint8_t)IBR_SITEM_FOOTNOTES;
    sh->sheet_act_ids[n] = 0u;
    sh->sheet_labels[n]  = "查看本页脚注";
    n++;

    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    const ibr_action_item_t *macts = view->reader.menu_actions;
    uint8_t mcnt = (macts != NULL) ? view->reader.menu_action_count : 0u;
    for (uint8_t i = 0u; i < mcnt && (n + 2u) < IBR_SHEET_MAX_ITEMS; i++) {
        sh->sheet_kinds[n]   = (uint8_t)IBR_SITEM_PROVIDER;
        sh->sheet_act_ids[n] = macts[i].action_id;
        sh->sheet_labels[n]  = (macts[i].label != NULL) ? macts[i].label : "扩展操作";
        n++;
    }

    sh->sheet_kinds[n]   = (uint8_t)IBR_SITEM_EXIT_BOOK;
    sh->sheet_act_ids[n] = 0u;
    sh->sheet_labels[n]  = "退出当前书籍";
    n++;

    sh->sheet_kinds[n]   = (uint8_t)IBR_SITEM_CLOSE;
    sh->sheet_act_ids[n] = 0u;
    sh->sheet_labels[n]  = "关闭菜单";
    n++;

    sh->sheet_count = n;
    if (sh->sheet_focus >= n) {
        sh->sheet_focus = 0u;
    }
}

static void render_footnotes_sheet(ibr_shell_t *sh) {
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    uint16_t tpx = (fb->width >= 480u) ? 20u : 14u;
    uint16_t bpx = (fb->width >= 480u) ? 17u : 12u;
    const rd_face_t *tface = ibr_resolve_ui_face(&sh->pal.ui_font, tpx, true);
    const rd_face_t *bface = ibr_resolve_ui_face(&sh->pal.ui_font, bpx, false);
    if (tface == NULL || bface == NULL) {
        return;
    }

    ibr_fb_dim_backdrop(fb);

    int32_t sh_h = ((int32_t)fb->height * 55) / 100;
    if (sh_h < 180) sh_h = (int32_t)fb->height;
    int32_t sh_y = (int32_t)fb->height - sh_h;
    sh->hit_sheet_card.x = 0;
    sh->hit_sheet_card.y = (int16_t)sh_y;
    sh->hit_sheet_card.w = (int16_t)fb->width;
    sh->hit_sheet_card.h = (int16_t)sh_h;

    ibr_fb_fill_rect(fb, 0, sh_y, (int32_t)fb->width, sh_h, 0xFFu);
    ibr_fb_stroke_rect(fb, 0, sh_y, (int32_t)fb->width, sh_h, 2, 0x00u);

    uint16_t got = ibr_core_reader_footnotes(sh->core, sh->scratch_notes, 8u);
    uint16_t tot = ibr_core_reader_footnotes(sh->core, NULL, 0u);

    ibr_strbuf_t hb;
    ibr_sb_init(&hb, sh->fmt_a, sizeof(sh->fmt_a));
    ibr_sb_str(&hb, "本页脚注 (");
    ibr_sb_u32(&hb, (uint32_t)tot);
    ibr_sb_ch(&hb, ')');

    int32_t pad = (fb->width >= 480u) ? 18 : 10;
    int32_t hdr_h = (int32_t)tface->line_height + 16;
    (void)ibr_fb_draw_utf8_clipped(fb, tface, pad, sh_y + 8 + (int32_t)tface->ascent,
                                   (int32_t)fb->width - pad * 2, sh->fmt_a, hb.len,
                                   true, 0x00u);
    ibr_fb_fill_rect(fb, 2, sh_y + hdr_h, (int32_t)fb->width - 4, 2, 0x00u);

    int32_t cur_y = sh_y + hdr_h + 10;
    int32_t end_y = (int32_t)fb->height - 12;
    if (got == 0u) {
        const char *msg = "本页无脚注";
        (void)ibr_fb_draw_utf8_clipped(fb, bface, pad, cur_y + (int32_t)bface->ascent,
                                       (int32_t)fb->width - pad * 2, msg, strlen(msg),
                                       false, 0x44u);
        return;
    }

    uint16_t start_i = (sh->fn_scroll < got) ? sh->fn_scroll : 0u;
    for (uint16_t i = start_i; i < got && cur_y + (int32_t)bface->line_height <= end_y; i++) {
        ibr_strbuf_t nb;
        ibr_sb_init(&nb, sh->fmt_b, sizeof(sh->fmt_b));
        ibr_sb_str(&nb, "[#");
        ibr_sb_u32(&nb, (uint32_t)sh->scratch_notes[i].footnote_index + 1u);
        ibr_sb_str(&nb, "] ");
        ibr_sb_slice(&nb, sh->scratch_notes[i].text, sh->scratch_notes[i].text_len);
        cur_y += ibr_fb_draw_utf8_wrapped(fb, bface, pad, cur_y,
                                          (int32_t)fb->width - pad * 2,
                                          end_y - cur_y,
                                          sh->fmt_b, nb.len, 0x00u, false) + 6;
    }
}

void ibr_ui_render_sheet_overlay(ibr_shell_t *sh) {
    if (sh->sheet_mode == IBR_SHEET_CLOSED) {
        return;
    }
    if (sh->sheet_mode == IBR_SHEET_FOOTNOTES) {
        render_footnotes_sheet(sh);
        return;
    }

    ibr_ui_populate_sheet_items(sh);
    rd_fb_t *fb = ibr_core_work_fb(sh->core);
    uint16_t tpx = (fb->width >= 480u) ? 20u : 14u;
    uint16_t bpx = (fb->width >= 480u) ? 18u : 13u;
    const rd_face_t *tface = ibr_resolve_ui_face(&sh->pal.ui_font, tpx, true);
    const rd_face_t *bface = ibr_resolve_ui_face(&sh->pal.ui_font, bpx, false);
    if (tface == NULL || bface == NULL) {
        return;
    }

    ibr_fb_dim_backdrop(fb);

    int32_t hdr_h = (int32_t)tface->line_height + 16;
    int32_t row_h = (int32_t)bface->line_height + 14;
    int32_t sh_h  = hdr_h + (int32_t)sh->sheet_count * row_h + 16;
    if (sh_h > (int32_t)fb->height - 24) {
        sh_h = (int32_t)fb->height - 24;
    }
    int32_t sh_y = (int32_t)fb->height - sh_h;
    int32_t pad  = (fb->width >= 480u) ? 18 : 10;

    sh->hit_sheet_card.x = 0;
    sh->hit_sheet_card.y = (int16_t)sh_y;
    sh->hit_sheet_card.w = (int16_t)fb->width;
    sh->hit_sheet_card.h = (int16_t)sh_h;

    ibr_fb_fill_rect(fb, 0, sh_y, (int32_t)fb->width, sh_h, 0xFFu);
    ibr_fb_stroke_rect(fb, 0, sh_y, (int32_t)fb->width, sh_h, 2, 0x00u);

    const char *hdr = "阅读菜单与版式设置";
    (void)ibr_fb_draw_utf8_clipped(fb, tface, pad, sh_y + 8 + (int32_t)tface->ascent,
                                   (int32_t)fb->width - pad * 2, hdr, strlen(hdr),
                                   true, 0x00u);
    ibr_fb_fill_rect(fb, 2, sh_y + hdr_h, (int32_t)fb->width - 4, 2, 0x00u);

    uint16_t fn_cnt = ibr_core_reader_footnotes(sh->core, NULL, 0u);
    int32_t list_y = sh_y + hdr_h + 6;
    int32_t rw = (int32_t)fb->width - pad * 2;

    for (uint8_t i = 0u; i < sh->sheet_count; i++) {
        int32_t ry = list_y + (int32_t)i * row_h;
        if (ry + row_h > (int32_t)fb->height - 4) {
            memset(&sh->hit_sheet_rows[i], 0, sizeof(sh->hit_sheet_rows[i]));
            continue;
        }
        bool sel = (i == sh->sheet_focus);
        if (sel) {
            ibr_fb_fill_rect(fb, pad, ry, rw, row_h - 2, 0x00u);
        } else {
            ibr_fb_fill_rect(fb, pad, ry + row_h - 2, rw, 1, 0xCCu);
        }
        uint8_t fg = sel ? 0xFFu : 0x00u;
        int32_t base_y = ry + (row_h - (int32_t)bface->line_height) / 2 + (int32_t)bface->ascent;

        ibr_strbuf_t mb;
        ibr_sb_init(&mb, sh->fmt_b, sizeof(sh->fmt_b));
        if (sh->sheet_kinds[i] == (uint8_t)IBR_SITEM_FONT_INC
            || sh->sheet_kinds[i] == (uint8_t)IBR_SITEM_FONT_DEC) {
            ibr_sb_u32(&mb, (uint32_t)ibr_core_get_font_size(sh->core));
            ibr_sb_str(&mb, " px");
        } else if (sh->sheet_kinds[i] == (uint8_t)IBR_SITEM_IMG_MODE) {
            ibr_sb_str(&mb, image_mode_name(ibr_core_get_image_mode(sh->core)));
        } else if (sh->sheet_kinds[i] == (uint8_t)IBR_SITEM_FOOTNOTES) {
            ibr_sb_u32(&mb, (uint32_t)fn_cnt);
            ibr_sb_str(&mb, " 条");
        }

        int32_t mw = 0;
        if (mb.len > 0u) {
            mw = ibr_measure_utf8(bface, sh->fmt_b, mb.len);
            (void)ibr_fb_draw_utf8_clipped(fb, bface, pad + rw - 10 - mw, base_y,
                                           mw + 4, sh->fmt_b, mb.len, false,
                                           sel ? 0xE0u : 0x44u);
        }

        const char *lbl = sh->sheet_labels[i];
        if (lbl != NULL) {
            (void)ibr_fb_draw_utf8_clipped(fb, bface, pad + 10, base_y,
                                           rw - 24 - mw, lbl, strlen(lbl),
                                           sel, fg);
        }

        sh->hit_sheet_rows[i].x = (int16_t)pad;
        sh->hit_sheet_rows[i].y = (int16_t)ry;
        sh->hit_sheet_rows[i].w = (int16_t)rw;
        sh->hit_sheet_rows[i].h = (int16_t)row_h;
    }
}
