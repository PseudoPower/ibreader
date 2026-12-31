#include "ibr_lvgl_internal.h"

#define IBR_LV_SWITCH_ACT_ID 0x7FFFFFFEu

/* -------------------------------------------------------------------------
 * Shared Event Callbacks (zero heap allocation via obj user_data)
 * ------------------------------------------------------------------------- */
static void stop_bubble_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
}

static void on_back_btn_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    if (!ibr_lvgl_shell_handle_back(sh) && sh->on_exit_requested != NULL) {
        sh->on_exit_requested(sh->host_ctx);
    }
}

static void on_toolbar_action_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *target     = (lv_obj_t *)lv_event_get_current_target(e);
    if (sh == NULL || target == NULL) {
        return;
    }
    uint32_t act_id = (uint32_t)(uintptr_t)lv_obj_get_user_data(target);
    if (act_id == IBR_LV_SWITCH_ACT_ID) {
        uint32_t pcnt = ibr_core_provider_count(sh->core);
        if (pcnt > 1u) {
            uint32_t next = (ibr_core_active_provider_index(sh->core) + 1u) % pcnt;
            (void)ibr_core_switch_provider(sh->core, next);
            sh->overlay = IBR_LV_OVERLAY_NONE;
            ibr_lv_request_sync(sh, true);
        }
        return;
    }
    sh->overlay = IBR_LV_OVERLAY_NONE;
    (void)ibr_core_trigger_action(sh->core, act_id);
    ibr_lv_request_sync(sh, false);
}

static void on_list_row_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *target     = (lv_obj_t *)lv_event_get_current_target(e);
    if (sh == NULL || target == NULL) {
        return;
    }
    uint32_t idx = (uint32_t)(uintptr_t)lv_obj_get_user_data(target);
    (void)ibr_core_select_item(sh->core, idx);
    ibr_lv_request_sync(sh, false);
}

static void on_list_page_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *target     = (lv_obj_t *)lv_event_get_current_target(e);
    if (sh == NULL || target == NULL) {
        return;
    }
    uint32_t page = (uint32_t)(uintptr_t)lv_obj_get_user_data(target);
    if (ibr_core_list_set_page(sh->core, page)) {
        ibr_lv_request_sync(sh, false);
    }
}

static void on_reader_close_overlay_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    sh->overlay = IBR_LV_OVERLAY_NONE;
    ibr_lv_request_sync(sh, false);
}

static void on_reader_toc_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    sh->overlay = IBR_LV_OVERLAY_NONE;
    if (view != NULL && view->kind == IBR_VIEW_READER
        && view->reader.menu_actions != NULL) {
        for (uint8_t i = 0u; i < view->reader.menu_action_count; i++) {
            const char *lbl = view->reader.menu_actions[i].label;
            if (lbl != NULL && strstr(lbl, "目录") != NULL) {
                (void)ibr_core_trigger_action(sh->core, view->reader.menu_actions[i].action_id);
                ibr_lv_request_sync(sh, true);
                return;
            }
        }
    }
    (void)ibr_core_reader_exit(sh->core);
    ibr_lv_request_sync(sh, true);
}

static void on_reader_open_actions_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    sh->overlay = (sh->overlay == IBR_LV_OVERLAY_ACTIONS)
                ? IBR_LV_OVERLAY_SETTINGS
                : IBR_LV_OVERLAY_ACTIONS;
    ibr_lv_request_sync(sh, false);
}

static void on_reader_open_footnotes_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    sh->fn_index = 0u;
    sh->overlay  = IBR_LV_OVERLAY_FOOTNOTES;
    ibr_lv_request_sync(sh, false);
}

static void on_fn_step_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *target     = (lv_obj_t *)lv_event_get_current_target(e);
    if (sh == NULL || target == NULL) {
        return;
    }
    uint32_t next_i = (uint32_t)(uintptr_t)lv_obj_get_user_data(target);
    sh->fn_index = (uint16_t)next_i;
    ibr_lv_request_sync(sh, false);
}

static void on_chapter_nav_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *target     = (lv_obj_t *)lv_event_get_current_target(e);
    if (sh == NULL || target == NULL) {
        return;
    }
    uint32_t mode = (uint32_t)(uintptr_t)lv_obj_get_user_data(target);
    if (mode == 0u) {
        (void)ibr_core_reader_prev_chapter(sh->core);
    } else if (mode == 1u) {
        (void)ibr_core_reader_next_chapter(sh->core);
    } else {
        on_reader_toc_cb(e);
        return;
    }
    sh->page_dirty = true;
    ibr_lv_request_sync(sh, false);
}

static void on_font_step_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *target     = (lv_obj_t *)lv_event_get_current_target(e);
    if (sh == NULL || target == NULL) {
        return;
    }
    uint32_t tag = (uint32_t)(uintptr_t)lv_obj_get_user_data(target);
    uint16_t cur = ibr_core_get_font_size(sh->core);
    uint16_t next = cur;
    if (tag == 1u) {
        next = (cur > IBR_CORE_MIN_FONT_PX + IBR_CORE_FONT_STEP_PX)
             ? (uint16_t)(cur - IBR_CORE_FONT_STEP_PX)
             : (uint16_t)IBR_CORE_MIN_FONT_PX;
    } else if (tag == 2u) {
        next = (cur + IBR_CORE_FONT_STEP_PX <= IBR_CORE_MAX_FONT_PX)
             ? (uint16_t)(cur + IBR_CORE_FONT_STEP_PX)
             : (uint16_t)IBR_CORE_MAX_FONT_PX;
    } else if (tag >= IBR_CORE_MIN_FONT_PX && tag <= IBR_CORE_MAX_FONT_PX) {
        next = (uint16_t)tag;
    }
    if (next != cur) {
        (void)ibr_core_set_font_size(sh->core, next);
        sh->page_dirty = true;
        ibr_lv_request_sync(sh, false);
    }
}

static void on_open_font_picker_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh != NULL && sh->on_open_font_picker != NULL) {
        if (sh->on_open_font_picker(sh->host_ctx)) {
            sh->page_dirty = true;
            ibr_lv_request_sync(sh, false);
        }
    }
}

static void on_pref_preset_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *target     = (lv_obj_t *)lv_event_get_current_target(e);
    if (sh == NULL || target == NULL) {
        return;
    }
    uint32_t packed = (uint32_t)(uintptr_t)lv_obj_get_user_data(target);
    uint8_t  group  = (uint8_t)(packed >> 8);
    uint8_t  val    = (uint8_t)(packed & 0xFFu);

    ibr_reader_prefs_t *p = &sh->scratch_prefs;
    ibr_core_get_reader_prefs(sh->core, p);
    if (group == 1u) {
        p->line_gap_preset = val;
        p->line_gap_px     = -1;
    } else if (group == 2u) {
        p->para_gap_preset = val;
        p->para_gap_px     = -1;
    } else if (group == 3u) {
        p->margin_preset = val;
        p->margin_h_px   = -1;
        p->margin_v_px   = -1;
    } else if (group == 4u) {
        if (val == 0u)      p->indent_enabled  = !p->indent_enabled;
        else if (val == 1u) p->justify_enabled = !p->justify_enabled;
        else if (val == 2u) p->image_mode      = (p->image_mode == (uint8_t)RD_IMAGE_HIDDEN)
                                               ? (uint8_t)RD_IMAGE_ALL
                                               : (uint8_t)RD_IMAGE_HIDDEN;
        else if (val == 3u) p->antialias       = !p->antialias;
        else if (val == 4u) p->show_footer     = !p->show_footer;
        else if (val == 5u) p->prefetch_next   = !p->prefetch_next;
    }
    (void)ibr_core_set_reader_prefs(sh->core, p);
    /* Recompute reader bottom reserve when toggling immersive vs footer */
    uint16_t reserve = p->show_footer ? (uint16_t)ibr_lv_sy(sh, 44) : 0u;
    (void)ibr_core_set_reader_viewport(sh->core, sh->disp_w, sh->disp_h, reserve);
    sh->page_dirty = true;
    ibr_lv_request_sync(sh, false);
}

static void on_reader_bg_click_cb(lv_event_t *e) {
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    if (sh->overlay != IBR_LV_OVERLAY_NONE) {
        sh->overlay = IBR_LV_OVERLAY_NONE;
        ibr_lv_request_sync(sh, false);
        return;
    }
    lv_indev_t *indev = lv_indev_active();
    lv_point_t pt;
    pt.x = (int32_t)(sh->disp_w / 2u);
    pt.y = (int32_t)(sh->disp_h / 2u);
    if (indev != NULL) {
        lv_indev_get_point(indev, &pt);
    }
    if (sh->on_reader_tap != NULL
        && sh->on_reader_tap(sh->host_ctx, (int16_t)pt.x, (int16_t)pt.y,
                             sh->disp_w, sh->disp_h)) {
        return;
    }

    int32_t w   = (sh->disp_w > 0u) ? (int32_t)sh->disp_w : 1;
    int32_t h   = (sh->disp_h > 0u) ? (int32_t)sh->disp_h : 1;
    int32_t col = (pt.x * 3) / w;
    int32_t row = (pt.y * 3) / h;
    if (col == 1 && row == 1) {
        sh->overlay = IBR_LV_OVERLAY_SETTINGS;
        ibr_lv_request_sync(sh, false);
    } else if (col <= 0 || (col == 1 && row <= 0)) {
        if (ibr_core_reader_prev_page(sh->core) == IKB_OK) {
            sh->page_dirty = true;
            ibr_lv_request_sync(sh, false);
        }
    } else {
        if (ibr_core_reader_next_page(sh->core) == IKB_OK) {
            sh->page_dirty = true;
            ibr_lv_request_sync(sh, false);
        }
    }
}

/* -------------------------------------------------------------------------
 * Optional Standalone Header (only when host doesn't supply system header)
 * ------------------------------------------------------------------------- */
static int32_t build_standalone_header(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                                       int32_t cw, const char *title) {
    if (!sh->show_own_header) {
        return 0;
    }
    int32_t hdr_h = ibr_lv_sy(sh, 54);
    lv_obj_t *hdr = ibr_lv_make_box(root, 0, 0, cw, hdr_h);
    lv_obj_set_style_bg_color(hdr, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(hdr, ibr_lv_sx(sh, 2), 0);
    lv_obj_set_style_border_color(hdr, ibr_lv_fg(sh), 0);

    int32_t pad = ibr_lv_sx(sh, 14);
    int32_t bw  = ibr_lv_sx(sh, 64);
    int32_t bh  = ibr_lv_sy(sh, 38);
    (void)ibr_lv_make_pill_btn(sh, hdr, "<", pad, (hdr_h - bh) / 2, bw, bh,
                               false, on_back_btn_cb, sh);

    lv_obj_t *tl = ibr_lv_make_label(sh, hdr, (title != NULL) ? title : "ibreader",
                                     ibr_lv_font_emphasis(sh), LV_TEXT_ALIGN_CENTER, false);
    lv_obj_set_width(tl, (cw > 2 * (pad + bw + 8)) ? (cw - 2 * (pad + bw + 8)) : cw);
    lv_obj_center(tl);
    return hdr_h + ibr_lv_sy(sh, 8);
}

static int32_t measure_pill_w(const ibr_lvgl_shell_t *sh, const char *text) {
    const lv_font_t *f = ibr_lv_font_caption(sh);
    lv_point_t sz;
    sz.x = 0;
    sz.y = 0;
    if (text != NULL && text[0] != '\0') {
        lv_text_get_size(&sz, text, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    }
    int32_t w = sz.x + ibr_lv_sx(sh, 24);
    int32_t min_w = ibr_lv_sx(sh, 64);
    if (w < min_w) {
        w = min_w;
    }
    return w;
}

/* -------------------------------------------------------------------------
 * View 1: IBR_VIEW_LIST (Shelf w/ Covers OR Compact Catalog/TOC)
 * Matches 470 offline-shelf.png / offline-catalog.png / cache-library.png
 * ------------------------------------------------------------------------- */
static int32_t build_list_header_toolbar(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                                         const ibr_list_view_t *lv,
                                         const ibr_provider_t *ap,
                                         int32_t pad, int32_t iw, int32_t cur_y) {
    int32_t gap      = ibr_lv_sx(sh, 8);
    uint8_t base_cnt = (lv->toolbar_actions != NULL) ? lv->toolbar_count : 0u;
    uint32_t pcnt    = ibr_core_provider_count(sh->core);
    uint8_t total_tb = (uint8_t)(base_cnt + ((pcnt > 1u) ? 1u : 0u));
    if (total_tb > IBR_LVGL_MAX_TB_BTNS) {
        total_tb = IBR_LVGL_MAX_TB_BTNS;
    }

    int32_t btn_h      = ibr_lv_sy(sh, 44);
    int32_t tb_total_w = 0;
    for (uint8_t i = 0u; i < total_tb; i++) {
        const char *lbl = NULL;
        if (i < base_cnt) {
            lbl = lv->toolbar_actions[i].label;
        } else {
            ibr_lv_sb_t sb;
            ibr_lv_sb_init(&sb, sh->fmt_c, sizeof(sh->fmt_c));
            ibr_lv_sb_str(&sb, "书源");
            ibr_lv_sb_u32(&sb, ibr_core_active_provider_index(sh->core) + 1u);
            ibr_lv_sb_ch(&sb, '/');
            ibr_lv_sb_u32(&sb, pcnt);
            lbl = sh->fmt_c;
        }
        sh->scratch_tb_w[i] = measure_pill_w(sh, lbl);
        tb_total_w += sh->scratch_tb_w[i] + ((i > 0u) ? gap : 0);
    }

    bool inline_tb = (total_tb > 0u) && (tb_total_w <= (iw * 62) / 100);
    const char *heading = (lv->heading != NULL && lv->heading[0] != '\0')
                        ? lv->heading
                        : ((ap != NULL) ? ap->display_name : "书架");

    int32_t head_w = inline_tb ? (iw - tb_total_w - gap) : iw;
    if (head_w < ibr_lv_sx(sh, 100)) {
        head_w    = iw;
        inline_tb = false;
    }

    lv_obj_t *hl = ibr_lv_make_label(sh, root, heading, ibr_lv_font_emphasis(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(hl, head_w);
    lv_obj_set_pos(hl, pad,
                   cur_y + (btn_h - (int32_t)ibr_lv_font_emphasis(sh)->line_height) / 2);

    if (total_tb > 0u) {
        int32_t tb_y = inline_tb ? cur_y : (cur_y + btn_h + ibr_lv_sy(sh, 6));
        int32_t x    = inline_tb ? (pad + iw - tb_total_w) : pad;
        int32_t eq_w = inline_tb ? 0 : ((iw - gap * ((int32_t)total_tb - 1)) / (int32_t)total_tb);
        for (uint8_t i = 0u; i < total_tb; i++) {
            const char *lbl = (i < base_cnt) ? lv->toolbar_actions[i].label : sh->fmt_c;
            uint32_t act_id = (i < base_cnt) ? lv->toolbar_actions[i].action_id
                                             : IBR_LV_SWITCH_ACT_ID;
            bool active     = (i < base_cnt) && lv->toolbar_actions[i].selected;
            int32_t w_i     = inline_tb
                            ? sh->scratch_tb_w[i]
                            : ((i + 1u == total_tb) ? (pad + iw - x) : eq_w);
            lv_obj_t *b = ibr_lv_make_pill_btn(sh, root, lbl, x, tb_y, w_i, btn_h,
                                               active, on_toolbar_action_cb, sh);
            lv_obj_set_user_data(b, (void *)(uintptr_t)act_id);
            x += w_i + gap;
        }
        cur_y = tb_y + btn_h + ibr_lv_sy(sh, 10);
    } else {
        cur_y += btn_h + ibr_lv_sy(sh, 8);
    }

    if (lv->status_text != NULL && lv->status_text[0] != '\0') {
        lv_obj_t *sl = ibr_lv_make_label(sh, root, lv->status_text, ibr_lv_font_caption(sh),
                                         LV_TEXT_ALIGN_LEFT, false);
        lv_obj_set_width(sl, iw);
        lv_obj_set_pos(sl, pad, cur_y);
        cur_y += (int32_t)ibr_lv_font_caption(sh)->line_height + ibr_lv_sy(sh, 14);
    } else {
        cur_y += ibr_lv_sy(sh, 6);
    }
    return cur_y;
}

static void build_list_cover_row(ibr_lvgl_shell_t *sh, lv_obj_t *row,
                                 const ibr_list_item_t *it, uint32_t r,
                                 uint32_t abs_idx, int32_t iw, int32_t row_h) {
    int32_t left_w = ibr_lv_sx(sh, 108);
    int32_t cov_h  = row_h - ibr_lv_sy(sh, 24);
    if (cov_h < ibr_lv_sy(sh, 48)) cov_h = ibr_lv_sy(sh, 48);
    int32_t cov_w  = (cov_h * 3) / 4;
    if (cov_w > left_w - ibr_lv_sx(sh, 16)) {
        cov_w = left_w - ibr_lv_sx(sh, 16);
    }

    if (r < IBR_LVGL_MAX_COVERS && it->cover != NULL
        && ibr_lv_upload_l8_bitmap(sh, &sh->cover_imgs[r], it->cover,
                                   (uint16_t)cov_w, (uint16_t)cov_h, false)) {
        lv_obj_t *img = lv_image_create(row);
        lv_image_set_src(img, &sh->cover_imgs[r].dsc);
        int32_t iw_c = (int32_t)sh->cover_imgs[r].dsc.header.w;
        int32_t ih_c = (int32_t)sh->cover_imgs[r].dsc.header.h;
        lv_obj_set_pos(img, (left_w - iw_c) / 2, (row_h - ih_c) / 2);
        lv_obj_set_style_border_width(img, 1, 0);
        lv_obj_set_style_border_color(img, ibr_lv_fg(sh), 0);
        lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
        ibr_lv_set_role(sh, img, IBR_LVGL_ROLE_COVER);
    } else {
        lv_obj_t *ph = ibr_lv_make_box(row, (left_w - cov_w) / 2, (row_h - cov_h) / 2,
                                       cov_w, cov_h);
        lv_obj_set_style_bg_color(ph, ibr_lv_bg(sh), 0);
        lv_obj_set_style_bg_opa(ph, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(ph, 1, 0);
        lv_obj_set_style_border_color(ph, ibr_lv_fg(sh), 0);
        lv_obj_set_style_radius(ph, ibr_lv_sx(sh, 6), 0);

        ibr_lv_sb_t nb;
        ibr_lv_sb_init(&nb, sh->fmt_a, sizeof(sh->fmt_a));
        ibr_lv_sb_u32(&nb, abs_idx + 1u);
        lv_obj_t *nl = ibr_lv_make_label(sh, ph, sh->fmt_a, ibr_lv_font_body(sh),
                                         LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(nl, cov_w - 4);
        lv_obj_center(nl);
    }

    int32_t tx       = left_w + ibr_lv_sx(sh, 12);
    int32_t tw       = (iw > tx) ? (iw - tx) : ibr_lv_sx(sh, 40);
    int32_t lh1      = (int32_t)ibr_lv_font_emphasis(sh)->line_height;
    int32_t lh2      = (int32_t)ibr_lv_font_caption(sh)->line_height;
    int32_t line_gap = ibr_lv_sy(sh, 10);
    bool has_sub     = (it->subtitle != NULL && it->subtitle[0] != '\0');
    bool has_meta    = (it->meta_right != NULL && it->meta_right[0] != '\0')
                    || (it->badge != NULL && it->badge[0] != '\0');
    int32_t total_th = lh1 + (has_sub ? (line_gap + lh2) : 0)
                     + (has_meta ? (line_gap + lh2) : 0);
    int32_t ty = (row_h - total_th) / 2;
    if (ty < ibr_lv_sy(sh, 8)) ty = ibr_lv_sy(sh, 8);

    lv_obj_t *tl = ibr_lv_make_label(sh, row, it->title, ibr_lv_font_emphasis(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(tl, tw);
    lv_obj_set_pos(tl, tx, ty);
    ty += lh1 + line_gap;

    if (has_sub) {
        lv_obj_t *sub = ibr_lv_make_label(sh, row, it->subtitle, ibr_lv_font_caption(sh),
                                          LV_TEXT_ALIGN_LEFT, false);
        lv_obj_set_width(sub, tw);
        lv_obj_set_pos(sub, tx, ty);
        ty += lh2 + line_gap;
    }
    if (has_meta) {
        ibr_lv_sb_t mb;
        ibr_lv_sb_init(&mb, sh->fmt_b, sizeof(sh->fmt_b));
        if (it->meta_right != NULL && it->meta_right[0] != '\0') {
            ibr_lv_sb_str(&mb, it->meta_right);
        }
        if (it->badge != NULL && it->badge[0] != '\0') {
            if (mb.len > 0u) ibr_lv_sb_str(&mb, "  ·  ");
            ibr_lv_sb_str(&mb, it->badge);
        }
        lv_obj_t *ml = ibr_lv_make_label(sh, row, sh->fmt_b, ibr_lv_font_caption(sh),
                                         LV_TEXT_ALIGN_LEFT, false);
        lv_obj_set_width(ml, tw);
        lv_obj_set_pos(ml, tx, ty);
    }
}

static void build_list_compact_row(ibr_lvgl_shell_t *sh, lv_obj_t *row,
                                   const ibr_list_item_t *it, int32_t iw, int32_t row_h) {
    int32_t indent = (int32_t)it->indent_level * ibr_lv_sx(sh, 20);
    if (indent > iw / 3) indent = iw / 3;
    int32_t lh = (int32_t)ibr_lv_font_body(sh)->line_height;
    int32_t ty = (row_h - lh) / 2;

    int32_t right_res = 0;
    ibr_lv_sb_t rb;
    ibr_lv_sb_init(&rb, sh->fmt_b, sizeof(sh->fmt_b));
    if (it->badge != NULL && it->badge[0] != '\0') {
        ibr_lv_sb_str(&rb, it->badge);
    }
    if (it->meta_right != NULL && it->meta_right[0] != '\0') {
        if (rb.len > 0u) ibr_lv_sb_str(&rb, " ");
        ibr_lv_sb_str(&rb, it->meta_right);
    }
    if (rb.len > 0u) {
        lv_point_t rsz;
        lv_text_get_size(&rsz, sh->fmt_b, ibr_lv_font_caption(sh),
                         0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int32_t rw_lbl = (rsz.x > iw / 3) ? (iw / 3) : (rsz.x + 8);
        lv_obj_t *rl = ibr_lv_make_label(sh, row, sh->fmt_b, ibr_lv_font_caption(sh),
                                         LV_TEXT_ALIGN_RIGHT, false);
        lv_obj_set_width(rl, rw_lbl);
        lv_obj_set_pos(rl, iw - rw_lbl,
                       (row_h - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);
        right_res = rw_lbl + ibr_lv_sx(sh, 10);
    }

    lv_obj_t *tl = ibr_lv_make_label(sh, row, it->title, ibr_lv_font_body(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    int32_t tw = iw - indent - right_res;
    lv_obj_set_width(tl, (tw > 20) ? tw : 20);
    lv_obj_set_pos(tl, indent, ty);
}

static void build_list_pagination(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                                  int32_t pad, int32_t iw, int32_t footer_y, int32_t footer_h) {
    uint32_t cur_page    = ibr_core_list_page(sh->core);
    uint32_t total_pages = ibr_core_list_page_count(sh->core);
    int32_t pbtn_w       = ibr_lv_sx(sh, 112);

    if (cur_page > 0u) {
        lv_obj_t *pb = ibr_lv_make_pill_btn(sh, root, "上一页", pad, footer_y,
                                            pbtn_w, footer_h, false, on_list_page_cb, sh);
        lv_obj_set_user_data(pb, (void *)(uintptr_t)(cur_page - 1u));
    }
    if (cur_page + 1u < total_pages) {
        lv_obj_t *nb = ibr_lv_make_pill_btn(sh, root, "下一页", pad + iw - pbtn_w, footer_y,
                                            pbtn_w, footer_h, false, on_list_page_cb, sh);
        lv_obj_set_user_data(nb, (void *)(uintptr_t)(cur_page + 1u));
    }
    ibr_lv_sb_t psb;
    ibr_lv_sb_init(&psb, sh->fmt_a, sizeof(sh->fmt_a));
    ibr_lv_sb_u32(&psb, cur_page + 1u);
    ibr_lv_sb_str(&psb, " / ");
    ibr_lv_sb_u32(&psb, total_pages);
    lv_obj_t *pl = ibr_lv_make_label(sh, root, sh->fmt_a, ibr_lv_font_caption(sh),
                                     LV_TEXT_ALIGN_CENTER, false);
    lv_obj_set_width(pl, iw - 2 * pbtn_w);
    lv_obj_set_pos(pl, pad + pbtn_w,
                   footer_y + (footer_h - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);
}

void ibr_lv_render_list_view(ibr_lvgl_shell_t *sh) {
    lv_obj_t *root = sh->body_root;
    lv_obj_clean(root);
    for (uint32_t i = 0u; i < IBR_LVGL_MAX_COVERS; i++) {
        ibr_lv_img_buf_free(sh, &sh->cover_imgs[i]);
    }

    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    const ibr_list_view_t *lv   = &view->list;

    int32_t cw  = lv_obj_get_width(root);
    int32_t ch  = lv_obj_get_height(root);
    int32_t pad = ibr_lv_sx(sh, 20);
    int32_t iw  = (cw > 2 * pad) ? (cw - 2 * pad) : cw;

    const ibr_provider_t *ap = ibr_core_provider_desc(
        sh->core, ibr_core_active_provider_index(sh->core));
    int32_t cur_y = build_standalone_header(sh, root, cw,
                                            (ap != NULL) ? ap->display_name : "阅读");
    cur_y = build_list_header_toolbar(sh, root, lv, ap, pad, iw, cur_y);

    int32_t footer_h = ibr_lv_sy(sh, 46);
    int32_t footer_y = ch - footer_h - ibr_lv_sy(sh, 10);
    int32_t list_h   = footer_y - cur_y - ibr_lv_sy(sh, 8);
    if (list_h < ibr_lv_sy(sh, 80)) {
        list_h = ibr_lv_sy(sh, 80);
    }

    uint32_t per_page = ibr_core_list_per_page(sh->core);
    uint32_t cur_page = ibr_core_list_page(sh->core);

    if (lv->item_count == 0u || lv->get_item == NULL) {
        lv_obj_t *empty = ibr_lv_make_label(sh, root, "暂无内容", ibr_lv_font_body(sh),
                                            LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(empty, iw);
        lv_obj_set_pos(empty, pad, cur_y + list_h / 2 - ibr_lv_sy(sh, 16));
    } else {
        void *pctx     = ibr_core_provider_ctx(sh->core, ibr_core_active_provider_index(sh->core));
        int32_t row_h  = list_h / (int32_t)per_page;
        uint32_t start = cur_page * per_page;

        for (uint32_t r = 0u; r < per_page && (start + r) < lv->item_count; r++) {
            uint32_t abs_idx = start + r;
            memset(&sh->scratch_item, 0, sizeof(sh->scratch_item));
            if (!lv->get_item(pctx, abs_idx, &sh->scratch_item)) {
                continue;
            }
            lv_obj_t *row = ibr_lv_make_box(root, pad, cur_y + (int32_t)r * row_h, iw, row_h);
            lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_user_data(row, (void *)(uintptr_t)abs_idx);
            lv_obj_add_event_cb(row, on_list_row_cb, LV_EVENT_CLICKED, sh);

            if (lv->with_covers) {
                build_list_cover_row(sh, row, &sh->scratch_item, r, abs_idx, iw, row_h);
            } else {
                build_list_compact_row(sh, row, &sh->scratch_item, iw, row_h);
            }
            ibr_lv_make_divider(sh, row, 0, row_h - 1, iw);
        }
    }

    build_list_pagination(sh, root, pad, iw, footer_y, footer_h);
}

/* -------------------------------------------------------------------------
 * View 2: IBR_VIEW_MODAL (QR Login OR Rounded Card / Progress / Conflict)
 * Matches docs/weread.png, docs/health.png, docs/wrt-start.png
 * ------------------------------------------------------------------------- */
static void build_modal_qr(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                           const ibr_modal_view_t *mv,
                           int32_t cw, int32_t ch, int32_t pad, int32_t iw,
                           int32_t top_y, uint8_t bcnt) {
    int32_t btn_h  = ibr_lv_sy(sh, 54);
    int32_t gap    = ibr_lv_sy(sh, 14);
    int32_t cur_y  = top_y + ibr_lv_sy(sh, 20);

    if (!sh->show_own_header && mv->title != NULL && mv->title[0] != '\0') {
        lv_obj_t *tl = ibr_lv_make_label(sh, root, mv->title, ibr_lv_font_emphasis(sh),
                                         LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(tl, iw);
        lv_obj_set_pos(tl, pad, cur_y);
        cur_y += (int32_t)ibr_lv_font_emphasis(sh)->line_height + ibr_lv_sy(sh, 16);
    }

    int32_t btns_h = (bcnt > 0u) ? (btn_h + gap) : 0;
    int32_t msg_h  = ibr_lv_sy(sh, 90);
    int32_t qr_max = (ch - cur_y) - btns_h - msg_h - ibr_lv_sy(sh, 48);
    if (qr_max > iw - ibr_lv_sx(sh, 40)) {
        qr_max = iw - ibr_lv_sx(sh, 40);
    }
    if (qr_max < ibr_lv_sx(sh, 120)) {
        qr_max = ibr_lv_sx(sh, 120);
    }

    if (ibr_lv_upload_l8_bitmap(sh, &sh->qr_img, mv->center_image,
                                (uint16_t)qr_max, (uint16_t)qr_max, true)) {
        int32_t qw = (int32_t)sh->qr_img.dsc.header.w;
        int32_t qh = (int32_t)sh->qr_img.dsc.header.h;
        lv_obj_t *qimg = lv_image_create(root);
        lv_image_set_src(qimg, &sh->qr_img.dsc);
        lv_obj_set_pos(qimg, (cw - qw) / 2, cur_y + (qr_max - qh) / 2);
        lv_obj_clear_flag(qimg, LV_OBJ_FLAG_CLICKABLE);
        ibr_lv_set_role(sh, qimg, IBR_LVGL_ROLE_QR);
    }
    cur_y += qr_max + ibr_lv_sy(sh, 24);

    if (mv->body != NULL && mv->body[0] != '\0') {
        lv_obj_t *bl = ibr_lv_make_label(sh, root, mv->body, ibr_lv_font_body(sh),
                                         LV_TEXT_ALIGN_CENTER, true);
        lv_obj_set_width(bl, iw);
        lv_obj_set_pos(bl, pad, cur_y);
    }

    if (bcnt > 0u) {
        int32_t by      = ch - btn_h - ibr_lv_sy(sh, 28);
        int32_t bgap    = ibr_lv_sx(sh, 12);
        int32_t bw      = (bcnt == 1u) ? (iw * 60 / 100)
                                       : ((iw - bgap * ((int32_t)bcnt - 1)) / (int32_t)bcnt);
        int32_t start_x = (bcnt == 1u) ? ((cw - bw) / 2) : pad;
        for (uint8_t i = 0u; i < bcnt; i++) {
            int32_t bx  = start_x + (int32_t)i * (bw + bgap);
            int32_t w_i = (bcnt > 1u && i + 1u == bcnt) ? (pad + iw - bx) : bw;
            lv_obj_t *b = ibr_lv_make_pill_btn(sh, root, mv->buttons[i].label,
                                               bx, by, w_i, btn_h,
                                               mv->buttons[i].selected,
                                               on_toolbar_action_cb, sh);
            lv_obj_set_user_data(b, (void *)(uintptr_t)mv->buttons[i].action_id);
        }
    }
}

static void build_modal_progress_bar(ibr_lvgl_shell_t *sh, lv_obj_t *card,
                                     int32_t card_pad, int32_t inner_w,
                                     int32_t card_h, int32_t progress_permille) {
    int32_t pm    = (progress_permille > 1000) ? 1000 : progress_permille;
    int32_t bar_h = ibr_lv_sy(sh, 20);
    int32_t bar_y = card_h - card_pad - bar_h;
    lv_obj_t *track = ibr_lv_make_box(card, card_pad, bar_y, inner_w, bar_h);
    lv_obj_set_style_bg_color(track, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(track, ibr_lv_sx(sh, 2), 0);
    lv_obj_set_style_border_color(track, ibr_lv_fg(sh), 0);
    lv_obj_set_style_radius(track, ibr_lv_sx(sh, 6), 0);

    int32_t fill_w = ((inner_w - 4) * pm) / 1000;
    if (fill_w > 0) {
        lv_obj_t *fill = ibr_lv_make_box(track, 2, 2, fill_w, bar_h - 4);
        lv_obj_set_style_bg_color(fill, ibr_lv_fg(sh), 0);
        lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(fill, ibr_lv_sx(sh, 4), 0);
    }
}

static void build_modal_card_buttons(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                                     const ibr_modal_view_t *mv,
                                     int32_t pad, int32_t iw, int32_t by,
                                     int32_t btn_h, int32_t gap, uint8_t bcnt) {
    bool any_sel = false;
    for (uint8_t i = 0u; i < bcnt; i++) {
        if (mv->buttons[i].selected) {
            any_sel = true;
            break;
        }
    }
    for (uint8_t i = 0u; i < bcnt; i++) {
        bool primary = mv->buttons[i].selected || (!any_sel && i == 0u);
        lv_obj_t *b = ibr_lv_make_pill_btn(sh, root, mv->buttons[i].label,
                                           pad, by, iw, btn_h, primary,
                                           on_toolbar_action_cb, sh);
        lv_obj_set_user_data(b, (void *)(uintptr_t)mv->buttons[i].action_id);
        by += btn_h + gap;
    }
}

static void build_modal_card(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                             const ibr_modal_view_t *mv,
                             int32_t pad, int32_t iw, int32_t top_y,
                             int32_t avail_h, uint8_t bcnt) {
    int32_t btn_h    = ibr_lv_sy(sh, 54);
    int32_t gap      = ibr_lv_sy(sh, 14);
    int32_t card_pad = ibr_lv_sx(sh, 24);
    int32_t inner_w  = iw - 2 * card_pad;
    int32_t content_h = 0;

    if (mv->title != NULL && mv->title[0] != '\0') {
        content_h += (int32_t)ibr_lv_font_emphasis(sh)->line_height + ibr_lv_sy(sh, 16);
    }
    if (mv->body != NULL && mv->body[0] != '\0') {
        lv_point_t bsz;
        lv_text_get_size(&bsz, mv->body, ibr_lv_font_body(sh),
                         0, ibr_lv_sy(sh, 8), inner_w, LV_TEXT_FLAG_NONE);
        content_h += bsz.y + ibr_lv_sy(sh, 12);
    }
    if (mv->progress_permille >= 0) {
        content_h += ibr_lv_sy(sh, 44);
    }

    int32_t stack_h = (bcnt > 0u) ? ((int32_t)bcnt * btn_h + ((int32_t)bcnt - 1) * gap) : 0;
    int32_t max_ch  = avail_h - stack_h - ibr_lv_sy(sh, 92);
    int32_t card_h  = content_h + 2 * card_pad + ibr_lv_sy(sh, 20);
    int32_t min_ch  = ibr_lv_sy(sh, 180);
    if (card_h < min_ch) card_h = min_ch;
    if (card_h > max_ch && max_ch >= min_ch) card_h = max_ch;

    int32_t total_h = card_h + ((bcnt > 0u) ? (ibr_lv_sy(sh, 28) + stack_h) : 0);
    int32_t card_y  = top_y + (avail_h - total_h) / 3;
    if (card_y < top_y + ibr_lv_sy(sh, 24)) {
        card_y = top_y + ibr_lv_sy(sh, 24);
    }

    lv_obj_t *card = ibr_lv_make_box(root, pad, card_y, iw, card_h);
    lv_obj_set_style_bg_color(card, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, ibr_lv_sx(sh, 2), 0);
    lv_obj_set_style_border_color(card, ibr_lv_fg(sh), 0);
    lv_obj_set_style_radius(card, ibr_lv_sx(sh, 12), 0);

    int32_t iy = card_pad;
    if (mv->title != NULL && mv->title[0] != '\0') {
        lv_obj_t *tl = ibr_lv_make_label(sh, card, mv->title, ibr_lv_font_emphasis(sh),
                                         LV_TEXT_ALIGN_LEFT, false);
        lv_obj_set_width(tl, inner_w);
        lv_obj_set_pos(tl, card_pad, iy);
        iy += (int32_t)ibr_lv_font_emphasis(sh)->line_height + ibr_lv_sy(sh, 16);
    }

    if (mv->body != NULL && mv->body[0] != '\0') {
        lv_obj_t *bl = ibr_lv_make_label(sh, card, mv->body, ibr_lv_font_body(sh),
                                         LV_TEXT_ALIGN_LEFT, true);
        lv_obj_set_width(bl, inner_w);
        lv_obj_set_pos(bl, card_pad, iy);
        lv_obj_set_style_text_line_space(bl, ibr_lv_sy(sh, 8), 0);
    }

    if (mv->progress_permille >= 0) {
        build_modal_progress_bar(sh, card, card_pad, inner_w, card_h, mv->progress_permille);
    }

    build_modal_card_buttons(sh, root, mv, pad, iw, card_y + card_h + ibr_lv_sy(sh, 28),
                             btn_h, gap, bcnt);
}

void ibr_lv_render_modal_view(ibr_lvgl_shell_t *sh) {
    lv_obj_t *root = sh->body_root;
    lv_obj_clean(root);
    ibr_lv_img_buf_free(sh, &sh->qr_img);

    const ibr_view_desc_t  *view = ibr_core_current_view(sh->core);
    const ibr_modal_view_t *mv   = &view->modal;

    int32_t cw    = lv_obj_get_width(root);
    int32_t ch    = lv_obj_get_height(root);
    int32_t pad   = ibr_lv_sx(sh, 24);
    int32_t iw    = (cw > 2 * pad) ? (cw - 2 * pad) : cw;
    int32_t top_y = build_standalone_header(sh, root, cw, mv->title);
    uint8_t bcnt  = (mv->buttons != NULL) ? mv->button_count : 0u;
    if (bcnt > 6u) bcnt = 6u;

    if (mv->center_image != NULL) {
        build_modal_qr(sh, root, mv, cw, ch, pad, iw, top_y, bcnt);
    } else {
        build_modal_card(sh, root, mv, pad, iw, top_y, ch - top_y, bcnt);
    }
}

/* -------------------------------------------------------------------------
 * View 3: IBR_VIEW_READER (Full-screen Page + Footer + Overlay Drawer + Notes)
 * Matches docs/reading.png & docs/reading-menu.png
 * ------------------------------------------------------------------------- */
static void build_reader_footer(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                const rd_page_info_t *pi, uint16_t fn_count) {
    int32_t fh  = ibr_lv_sy(sh, 38);
    int32_t pad = ibr_lv_sx(sh, 24);
    int32_t fy  = (int32_t)sh->disp_h - fh;
    lv_obj_t *bar = ibr_lv_make_box(chrome, 0, fy, (int32_t)sh->disp_w, fh);
    lv_obj_set_style_bg_color(bar, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    ibr_lv_make_divider(sh, bar, pad, 0, (int32_t)sh->disp_w - 2 * pad);

    int32_t right_edge = (int32_t)sh->disp_w - pad;
    if (fn_count > 0u) {
        ibr_lv_sb_t fb;
        ibr_lv_sb_init(&fb, sh->fmt_c, sizeof(sh->fmt_c));
        ibr_lv_sb_str(&fb, "注(");
        ibr_lv_sb_u32(&fb, fn_count);
        ibr_lv_sb_ch(&fb, ')');
        int32_t nw = ibr_lv_sx(sh, 64);
        int32_t nh = ibr_lv_sy(sh, 28);
        right_edge -= nw;
        (void)ibr_lv_make_pill_btn(sh, bar, sh->fmt_c, right_edge, (fh - nh) / 2,
                                   nw, nh, false, on_reader_open_footnotes_cb, sh);
        right_edge -= ibr_lv_sx(sh, 10);
    }

    ibr_lv_sb_t rb;
    ibr_lv_sb_init(&rb, sh->fmt_b, sizeof(sh->fmt_b));
    ibr_lv_sb_u32(&rb, pi->page_index + 1u);
    ibr_lv_sb_str(&rb, " / ");
    ibr_lv_sb_u32(&rb, (pi->page_count > 0u) ? pi->page_count : 1u);
    ibr_lv_sb_str(&rb, "  ·  ");
    ibr_lv_sb_u32(&rb, pi->progress_permille / 10u);
    ibr_lv_sb_ch(&rb, '.');
    ibr_lv_sb_u32(&rb, pi->progress_permille % 10u);
    ibr_lv_sb_ch(&rb, '%');

    int32_t rw = ibr_lv_sx(sh, 180);
    lv_obj_t *rl = ibr_lv_make_label(sh, bar, sh->fmt_b, ibr_lv_font_caption(sh),
                                     LV_TEXT_ALIGN_RIGHT, false);
    lv_obj_set_width(rl, rw);
    lv_obj_set_pos(rl, right_edge - rw,
                   (fh - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);

    const char *btitle = ibr_core_current_view(sh->core)->reader.book_title;
    int32_t lw = right_edge - rw - pad - ibr_lv_sx(sh, 10);
    if (btitle != NULL && lw > 40) {
        lv_obj_t *ll = ibr_lv_make_label(sh, bar, btitle, ibr_lv_font_caption(sh),
                                         LV_TEXT_ALIGN_LEFT, false);
        lv_obj_set_width(ll, lw);
        lv_obj_set_pos(ll, pad,
                       (fh - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);
    }
}

static void build_reader_top_bar(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                 const ibr_reader_doc_t *rdoc, uint16_t fn_count) {
    int32_t bar_h = ibr_lv_sy(sh, 54);
    lv_obj_t *top = ibr_lv_make_box(chrome, 0, (int32_t)sh->status_bar_h,
                                    (int32_t)sh->disp_w, bar_h);
    lv_obj_set_style_bg_color(top, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(top, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(top, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(top, ibr_lv_sx(sh, 2), 0);
    lv_obj_set_style_border_color(top, ibr_lv_fg(sh), 0);
    lv_obj_add_flag(top, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(top, stop_bubble_cb, LV_EVENT_CLICKED, NULL);

    int32_t pad   = ibr_lv_sx(sh, 18);
    int32_t gap   = ibr_lv_sx(sh, 8);
    int32_t btn_w = ibr_lv_sx(sh, 82);
    int32_t btn_h = ibr_lv_sy(sh, 38);
    int32_t btn_y = (bar_h - btn_h) / 2;

    (void)ibr_lv_make_pill_btn(sh, top, "目录", pad, btn_y, btn_w, btn_h,
                               false, on_reader_toc_cb, sh);

    int32_t right_edge = (int32_t)sh->disp_w - pad - btn_w;
    (void)ibr_lv_make_pill_btn(sh, top, "关闭", right_edge, btn_y, btn_w, btn_h,
                               false, on_reader_close_overlay_cb, sh);

    if (rdoc->menu_actions != NULL && rdoc->menu_action_count > 0u) {
        int32_t mw = ibr_lv_sx(sh, 76);
        right_edge -= mw + gap;
        (void)ibr_lv_make_pill_btn(sh, top, "更多", right_edge, btn_y, mw, btn_h,
                                   sh->overlay == IBR_LV_OVERLAY_ACTIONS,
                                   on_reader_open_actions_cb, sh);
    }

    if (fn_count > 0u) {
        int32_t nw = ibr_lv_sx(sh, 72);
        right_edge -= nw + gap;
        ibr_lv_sb_t nb;
        ibr_lv_sb_init(&nb, sh->fmt_c, sizeof(sh->fmt_c));
        ibr_lv_sb_str(&nb, "注(");
        ibr_lv_sb_u32(&nb, fn_count);
        ibr_lv_sb_ch(&nb, ')');
        (void)ibr_lv_make_pill_btn(sh, top, sh->fmt_c, right_edge, btn_y, nw, btn_h,
                                   sh->overlay == IBR_LV_OVERLAY_FOOTNOTES,
                                   on_reader_open_footnotes_cb, sh);
    }

    int32_t tx = pad + btn_w + gap;
    int32_t tw = right_edge - tx - gap;
    if (tw > 32) {
        const char *title = (rdoc->book_title != NULL) ? rdoc->book_title : "阅读";
        lv_obj_t *tl = ibr_lv_make_label(sh, top, title, ibr_lv_font_emphasis(sh),
                                         LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(tl, tw);
        lv_obj_set_pos(tl, tx, (bar_h - (int32_t)ibr_lv_font_emphasis(sh)->line_height) / 2);
    }
}

static lv_obj_t *create_bottom_sheet_card(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                          int32_t sheet_h) {
    int32_t gap     = ibr_lv_sx(sh, 8);
    int32_t sheet_w = (int32_t)sh->disp_w - 2 * gap;
    lv_obj_t *sheet = ibr_lv_make_box(chrome, gap, (int32_t)sh->disp_h - sheet_h - gap,
                                      sheet_w, sheet_h);
    lv_obj_set_style_bg_color(sheet, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(sheet, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sheet, ibr_lv_sx(sh, 2), 0);
    lv_obj_set_style_border_color(sheet, ibr_lv_fg(sh), 0);
    lv_obj_set_style_radius(sheet, ibr_lv_sx(sh, 10), 0);
    lv_obj_add_flag(sheet, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sheet, stop_bubble_cb, LV_EVENT_CLICKED, NULL);
    return sheet;
}

static void build_four_preset_row(ibr_lvgl_shell_t *sh, lv_obj_t *sheet,
                                  const char *name, const char *const labels[4],
                                  uint8_t active_val, uint8_t group,
                                  int32_t sheet_pad, int32_t label_w,
                                  int32_t ctrl_x, int32_t ctrl_w,
                                  int32_t y, int32_t row_h) {
    int32_t gap = ibr_lv_sx(sh, 8);
    lv_obj_t *nl = ibr_lv_make_label(sh, sheet, name, ibr_lv_font_caption(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(nl, label_w);
    lv_obj_set_pos(nl, sheet_pad,
                   y + (row_h - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);

    int32_t bw = (ctrl_w - 3 * gap) / 4;
    for (uint8_t i = 0u; i < 4u; i++) {
        int32_t bx = ctrl_x + (int32_t)i * (bw + gap);
        int32_t w  = (i == 3u) ? (ctrl_x + ctrl_w - bx) : bw;
        lv_obj_t *b = ibr_lv_make_pill_btn(sh, sheet, labels[i], bx, y, w, row_h,
                                           active_val == i, on_pref_preset_cb, sh);
        lv_obj_set_user_data(b, (void *)(uintptr_t)(((uint32_t)group << 8) | i));
    }
}

static void build_drawer_nav_row(ibr_lvgl_shell_t *sh, lv_obj_t *sheet,
                                 const rd_page_info_t *pi, const rd_session_t *sess,
                                 int32_t sheet_pad, int32_t inner_w,
                                 int32_t y, int32_t row_h) {
    int32_t gap   = ibr_lv_sx(sh, 8);
    int32_t nav_w = ibr_lv_sx(sh, 110);
    if (pi->chapter_index > 0u) {
        lv_obj_t *pb = ibr_lv_make_pill_btn(sh, sheet, "上一章", sheet_pad, y,
                                            nav_w, row_h, false, on_chapter_nav_cb, sh);
        lv_obj_set_user_data(pb, (void *)(uintptr_t)0u);
    }
    if (sess != NULL && pi->chapter_index + 1u < sess->chapter_count) {
        lv_obj_t *nb = ibr_lv_make_pill_btn(sh, sheet, "下一章", sheet_pad + inner_w - nav_w, y,
                                            nav_w, row_h, false, on_chapter_nav_cb, sh);
        lv_obj_set_user_data(nb, (void *)(uintptr_t)1u);
    } else {
        lv_obj_t *eb = ibr_lv_make_pill_btn(sh, sheet, "读完", sheet_pad + inner_w - nav_w, y,
                                            nav_w, row_h, false, on_chapter_nav_cb, sh);
        lv_obj_set_user_data(eb, (void *)(uintptr_t)2u);
    }
    ibr_lv_sb_t sb;
    ibr_lv_sb_init(&sb, sh->fmt_a, sizeof(sh->fmt_a));
    ibr_lv_sb_u32(&sb, pi->page_index + 1u);
    ibr_lv_sb_str(&sb, " / ");
    ibr_lv_sb_u32(&sb, (pi->page_count > 0u) ? pi->page_count : 1u);
    ibr_lv_sb_str(&sb, "  ·  ");
    ibr_lv_sb_u32(&sb, pi->progress_permille / 10u);
    ibr_lv_sb_ch(&sb, '.');
    ibr_lv_sb_u32(&sb, pi->progress_permille % 10u);
    ibr_lv_sb_ch(&sb, '%');
    lv_obj_t *st = ibr_lv_make_label(sh, sheet, sh->fmt_a, ibr_lv_font_caption(sh),
                                     LV_TEXT_ALIGN_CENTER, false);
    lv_obj_set_width(st, inner_w - 2 * (nav_w + gap));
    lv_obj_set_pos(st, sheet_pad + nav_w + gap,
                   y + (row_h - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);
}

static void build_drawer_font_row(ibr_lvgl_shell_t *sh, lv_obj_t *sheet,
                                  const ibr_reader_prefs_t *prefs,
                                  int32_t sheet_pad, int32_t label_w,
                                  int32_t ctrl_x, int32_t ctrl_w,
                                  int32_t y, int32_t row_h) {
    int32_t gap = ibr_lv_sx(sh, 8);
    lv_obj_t *fl = ibr_lv_make_label(sh, sheet, "字体", ibr_lv_font_caption(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(fl, label_w);
    lv_obj_set_pos(fl, sheet_pad, y + (row_h - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);

    int32_t size_area = ibr_lv_sx(sh, 180);
    int32_t font_w    = ctrl_w - size_area - gap;
    const char *fsummary = NULL;
    if (sh->get_font_summary != NULL) {
        fsummary = sh->get_font_summary(sh->host_ctx, sh->fmt_b, sizeof(sh->fmt_b));
    }
    if (fsummary == NULL || fsummary[0] == '\0') {
        ibr_lv_sb_t fsb;
        ibr_lv_sb_init(&fsb, sh->fmt_b, sizeof(sh->fmt_b));
        ibr_lv_sb_str(&fsb, "字号 ");
        ibr_lv_sb_u32(&fsb, prefs->font_size_px);
        ibr_lv_sb_str(&fsb, "px");
        fsummary = sh->fmt_b;
    }

    if (sh->on_open_font_picker != NULL) {
        (void)ibr_lv_make_pill_btn(sh, sheet, fsummary, ctrl_x, y, font_w, row_h,
                                   false, on_open_font_picker_cb, sh);
    } else {
        int32_t qw = (font_w - gap) / 2;
        lv_obj_t *s25 = ibr_lv_make_pill_btn(sh, sheet, "小 25", ctrl_x, y, qw, row_h,
                                             prefs->font_size_px <= 25u, on_font_step_cb, sh);
        lv_obj_set_user_data(s25, (void *)(uintptr_t)25u);
        lv_obj_t *s30 = ibr_lv_make_pill_btn(sh, sheet, "大 30", ctrl_x + qw + gap, y,
                                             font_w - qw - gap, row_h,
                                             prefs->font_size_px >= 28u && prefs->font_size_px <= 32u,
                                             on_font_step_cb, sh);
        lv_obj_set_user_data(s30, (void *)(uintptr_t)30u);
    }

    int32_t sx = ctrl_x + font_w + gap;
    int32_t bw = ibr_lv_sx(sh, 54);
    lv_obj_t *bm = ibr_lv_make_pill_btn(sh, sheet, "A-", sx, y, bw, row_h,
                                        false, on_font_step_cb, sh);
    lv_obj_set_user_data(bm, (void *)(uintptr_t)1u);

    ibr_lv_sb_t nsb;
    ibr_lv_sb_init(&nsb, sh->fmt_c, sizeof(sh->fmt_c));
    ibr_lv_sb_u32(&nsb, prefs->font_size_px);
    lv_obj_t *sz_lbl = ibr_lv_make_label(sh, sheet, sh->fmt_c, ibr_lv_font_caption(sh),
                                         LV_TEXT_ALIGN_CENTER, false);
    lv_obj_set_width(sz_lbl, size_area - 2 * bw);
    lv_obj_set_pos(sz_lbl, sx + bw,
                   y + (row_h - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);

    lv_obj_t *bp = ibr_lv_make_pill_btn(sh, sheet, "A+", sx + size_area - bw, y, bw, row_h,
                                        false, on_font_step_cb, sh);
    lv_obj_set_user_data(bp, (void *)(uintptr_t)2u);
}

static void build_drawer_toggle_rows(ibr_lvgl_shell_t *sh, lv_obj_t *sheet,
                                     const ibr_reader_prefs_t *prefs,
                                     int32_t sheet_pad, int32_t inner_w,
                                     int32_t y, int32_t row_h, int32_t row_gap) {
    int32_t gap = ibr_lv_sx(sh, 8);
    int32_t tw  = (inner_w - 3 * gap) / 4;
    bool img_on = (prefs->image_mode != (uint8_t)RD_IMAGE_HIDDEN);

    lv_obj_t *t0 = ibr_lv_make_pill_btn(sh, sheet, prefs->indent_enabled ? "缩进:开" : "缩进:关",
                                        sheet_pad, y, tw, row_h, prefs->indent_enabled,
                                        on_pref_preset_cb, sh);
    lv_obj_set_user_data(t0, (void *)(uintptr_t)((4u << 8) | 0u));

    lv_obj_t *t1 = ibr_lv_make_pill_btn(sh, sheet, prefs->justify_enabled ? "两端对齐" : "左对齐",
                                        sheet_pad + tw + gap, y, tw, row_h, prefs->justify_enabled,
                                        on_pref_preset_cb, sh);
    lv_obj_set_user_data(t1, (void *)(uintptr_t)((4u << 8) | 1u));

    lv_obj_t *t2 = ibr_lv_make_pill_btn(sh, sheet, img_on ? "插图:开" : "插图:关",
                                        sheet_pad + 2 * (tw + gap), y, tw, row_h, img_on,
                                        on_pref_preset_cb, sh);
    lv_obj_set_user_data(t2, (void *)(uintptr_t)((4u << 8) | 2u));

    lv_obj_t *t3 = ibr_lv_make_pill_btn(sh, sheet, prefs->antialias ? "抗锯齿" : "黑白字",
                                        sheet_pad + 3 * (tw + gap), y,
                                        inner_w - 3 * (tw + gap), row_h, prefs->antialias,
                                        on_pref_preset_cb, sh);
    lv_obj_set_user_data(t3, (void *)(uintptr_t)((4u << 8) | 3u));
    y += row_h + row_gap;

    int32_t half = (inner_w - gap) / 2;
    lv_obj_t *m0 = ibr_lv_make_pill_btn(sh, sheet, prefs->show_footer ? "页脚已显示" : "沉浸阅读",
                                        sheet_pad, y, half, row_h, !prefs->show_footer,
                                        on_pref_preset_cb, sh);
    lv_obj_set_user_data(m0, (void *)(uintptr_t)((4u << 8) | 4u));

    lv_obj_t *m1 = ibr_lv_make_pill_btn(sh, sheet,
                                        prefs->prefetch_next ? "下一章预载已开" : "下一章预载已关",
                                        sheet_pad + half + gap, y, inner_w - half - gap, row_h,
                                        prefs->prefetch_next, on_pref_preset_cb, sh);
    lv_obj_set_user_data(m1, (void *)(uintptr_t)((4u << 8) | 5u));
}

static void build_reader_settings_drawer(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                         const rd_page_info_t *pi) {
    static const char *const kSpacingLabels[4] = {"紧凑", "标准", "宽松", "特宽"};
    static const char *const kParaLabels[4]    = {"无", "标准", "宽松", "特宽"};
    static const char *const kMarginLabels[4]  = {"窄", "标准", "宽", "特宽"};

    int32_t gap       = ibr_lv_sx(sh, 8);
    int32_t sheet_pad = ibr_lv_sx(sh, 16);
    int32_t sheet_w   = (int32_t)sh->disp_w - 2 * gap;
    int32_t inner_w   = sheet_w - 2 * sheet_pad;
    int32_t row_h     = ibr_lv_sy(sh, 44);
    int32_t row_gap   = ibr_lv_sy(sh, 12);
    int32_t label_w   = ibr_lv_sx(sh, 64);
    int32_t ctrl_x    = sheet_pad + label_w;
    int32_t ctrl_w    = inner_w - label_w;
    int32_t sheet_h   = 2 * sheet_pad + 7 * row_h + 6 * row_gap;

    lv_obj_t *sheet = create_bottom_sheet_card(sh, chrome, sheet_h);
    const rd_session_t *sess = ibr_core_reader_session(sh->core);
    ibr_reader_prefs_t *prefs = &sh->scratch_prefs;
    ibr_core_get_reader_prefs(sh->core, prefs);

    int32_t y = sheet_pad;
    build_drawer_nav_row(sh, sheet, pi, sess, sheet_pad, inner_w, y, row_h);
    y += row_h + row_gap;

    build_drawer_font_row(sh, sheet, prefs, sheet_pad, label_w, ctrl_x, ctrl_w, y, row_h);
    y += row_h + row_gap;

    build_four_preset_row(sh, sheet, "行距", kSpacingLabels, prefs->line_gap_preset, 1u,
                          sheet_pad, label_w, ctrl_x, ctrl_w, y, row_h);
    y += row_h + row_gap;

    build_four_preset_row(sh, sheet, "段距", kParaLabels, prefs->para_gap_preset, 2u,
                          sheet_pad, label_w, ctrl_x, ctrl_w, y, row_h);
    y += row_h + row_gap;

    build_four_preset_row(sh, sheet, "边距", kMarginLabels, prefs->margin_preset, 3u,
                          sheet_pad, label_w, ctrl_x, ctrl_w, y, row_h);
    y += row_h + row_gap;

    build_drawer_toggle_rows(sh, sheet, prefs, sheet_pad, inner_w, y, row_h, row_gap);
}

static void build_reader_actions_drawer(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                        const ibr_reader_doc_t *rdoc) {
    uint8_t cnt = (rdoc->menu_actions != NULL) ? rdoc->menu_action_count : 0u;
    if (cnt > 8u) cnt = 8u;
    int32_t sheet_pad = ibr_lv_sx(sh, 16);
    int32_t row_h     = ibr_lv_sy(sh, 46);
    int32_t row_gap   = ibr_lv_sy(sh, 10);
    int32_t sheet_w   = (int32_t)sh->disp_w - 2 * ibr_lv_sx(sh, 8);
    int32_t inner_w   = sheet_w - 2 * sheet_pad;
    int32_t sheet_h   = 2 * sheet_pad + ((int32_t)cnt + 1) * row_h + (int32_t)cnt * row_gap;

    lv_obj_t *sheet = create_bottom_sheet_card(sh, chrome, sheet_h);
    int32_t y = sheet_pad;

    (void)ibr_lv_make_pill_btn(sh, sheet, "返回", sheet_pad, y, ibr_lv_sx(sh, 86), row_h,
                               false, on_reader_open_actions_cb, sh);
    lv_obj_t *tl = ibr_lv_make_label(sh, sheet, "书籍与离线操作", ibr_lv_font_emphasis(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(tl, inner_w - ibr_lv_sx(sh, 98));
    lv_obj_set_pos(tl, sheet_pad + ibr_lv_sx(sh, 98),
                   y + (row_h - (int32_t)ibr_lv_font_emphasis(sh)->line_height) / 2);
    y += row_h + row_gap;

    for (uint8_t i = 0u; i < cnt; i++) {
        lv_obj_t *b = ibr_lv_make_pill_btn(sh, sheet, rdoc->menu_actions[i].label,
                                           sheet_pad, y, inner_w, row_h,
                                           rdoc->menu_actions[i].selected,
                                           on_toolbar_action_cb, sh);
        lv_obj_set_user_data(b, (void *)(uintptr_t)rdoc->menu_actions[i].action_id);
        y += row_h + row_gap;
    }
}

static void build_reader_footnotes_popup(ibr_lvgl_shell_t *sh, lv_obj_t *chrome) {
    uint16_t got = ibr_core_reader_footnotes(sh->core, sh->scratch_notes, IBR_LVGL_MAX_NOTES);
    uint16_t tot = ibr_core_reader_footnotes(sh->core, NULL, 0u);

    int32_t sheet_pad = ibr_lv_sx(sh, 18);
    int32_t row_h     = ibr_lv_sy(sh, 44);
    int32_t sheet_h   = ibr_lv_sy(sh, 380);
    int32_t sheet_w   = (int32_t)sh->disp_w - 2 * ibr_lv_sx(sh, 8);
    int32_t inner_w   = sheet_w - 2 * sheet_pad;

    lv_obj_t *sheet = create_bottom_sheet_card(sh, chrome, sheet_h);
    int32_t y = sheet_pad;

    ibr_lv_sb_t hb;
    ibr_lv_sb_init(&hb, sh->fmt_a, sizeof(sh->fmt_a));
    ibr_lv_sb_str(&hb, "本页脚注 (");
    ibr_lv_sb_u32(&hb, tot);
    ibr_lv_sb_ch(&hb, ')');
    lv_obj_t *hl = ibr_lv_make_label(sh, sheet, sh->fmt_a, ibr_lv_font_emphasis(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(hl, inner_w - ibr_lv_sx(sh, 92));
    lv_obj_set_pos(hl, sheet_pad, y + (row_h - (int32_t)ibr_lv_font_emphasis(sh)->line_height) / 2);

    (void)ibr_lv_make_pill_btn(sh, sheet, "关闭", sheet_pad + inner_w - ibr_lv_sx(sh, 84), y,
                               ibr_lv_sx(sh, 84), row_h, false, on_reader_close_overlay_cb, sh);
    y += row_h + ibr_lv_sy(sh, 10);
    ibr_lv_make_divider(sh, sheet, sheet_pad, y, inner_w);
    y += ibr_lv_sy(sh, 14);

    if (got == 0u) {
        lv_obj_t *empty = ibr_lv_make_label(sh, sheet, "本页无脚注", ibr_lv_font_body(sh),
                                            LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(empty, inner_w);
        lv_obj_set_pos(empty, sheet_pad, y + ibr_lv_sy(sh, 40));
        return;
    }

    if (sh->fn_index >= got) {
        sh->fn_index = 0u;
    }
    ibr_lv_sb_t nb;
    ibr_lv_sb_init(&nb, sh->fmt_b, sizeof(sh->fmt_b));
    ibr_lv_sb_str(&nb, "[");
    ibr_lv_sb_u32(&nb, (uint32_t)sh->scratch_notes[sh->fn_index].footnote_index + 1u);
    ibr_lv_sb_str(&nb, "] ");
    ibr_lv_sb_slice(&nb, sh->scratch_notes[sh->fn_index].text,
                    sh->scratch_notes[sh->fn_index].text_len);

    lv_obj_t *nl = ibr_lv_make_label(sh, sheet, sh->fmt_b, ibr_lv_font_body(sh),
                                     LV_TEXT_ALIGN_LEFT, true);
    lv_obj_set_width(nl, inner_w);
    lv_obj_set_pos(nl, sheet_pad, y);

    if (got > 1u) {
        int32_t by = sheet_h - sheet_pad - row_h;
        int32_t bw = ibr_lv_sx(sh, 104);
        if (sh->fn_index > 0u) {
            lv_obj_t *pb = ibr_lv_make_pill_btn(sh, sheet, "上一条", sheet_pad, by,
                                                bw, row_h, false, on_fn_step_cb, sh);
            lv_obj_set_user_data(pb, (void *)(uintptr_t)(sh->fn_index - 1u));
        }
        if (sh->fn_index + 1u < got) {
            lv_obj_t *nb2 = ibr_lv_make_pill_btn(sh, sheet, "下一条", sheet_pad + inner_w - bw, by,
                                                 bw, row_h, false, on_fn_step_cb, sh);
            lv_obj_set_user_data(nb2, (void *)(uintptr_t)(sh->fn_index + 1u));
        }
    }
}

void ibr_lv_render_reader_view(ibr_lvgl_shell_t *sh, bool re_raster) {
    const ibr_view_desc_t  *view = ibr_core_current_view(sh->core);
    const ibr_reader_doc_t *rdoc = &view->reader;

    ibr_core_get_reader_prefs(sh->core, &sh->scratch_prefs);
    bool show_footer  = sh->scratch_prefs.show_footer;
    bool antialias    = sh->scratch_prefs.antialias;
    bool overlay_open = (sh->overlay != IBR_LV_OVERLAY_NONE);

    /* Ensure reader viewport matches fullscreen dimensions + footer reserve */
    uint16_t reserve = show_footer ? (uint16_t)ibr_lv_sy(sh, 44) : 0u;
    (void)ibr_core_set_reader_viewport(sh->core, sh->disp_w, sh->disp_h, reserve);

    if (re_raster || sh->page_dirty || sh->page_w != sh->disp_w || sh->page_h != sh->disp_h) {
        const rd_fb_t *fb = NULL;
        ibr_waveform_t wave = IBR_WAVE_FAST_MONO;
        if (ibr_core_render_reader_page(sh->core, overlay_open, &fb,
                                        &sh->scratch_pinfo, &wave) == IKB_OK
            && fb != NULL) {
            bool want_gray = sh->scratch_pinfo.has_images || antialias;
            const lv_image_dsc_t *dsc = NULL;
            bool has_mid = false;
            if (ibr_lv_upload_page_fb(sh, fb, want_gray, &dsc, &has_mid) && dsc != NULL) {
                lv_image_set_src(sh->page_img, dsc);
                lv_obj_set_size(sh->page_img, fb->width, fb->height);
                lv_obj_invalidate(sh->page_img);
                sh->page_w     = fb->width;
                sh->page_h     = fb->height;
                sh->page_dirty = false;

                ibr_lvgl_content_role_t role = IBR_LVGL_ROLE_UI_MONO;
                if (sh->scratch_pinfo.has_images && has_mid) {
                    role = IBR_LVGL_ROLE_ILLUSTRATION;
                } else if (antialias && has_mid) {
                    role = IBR_LVGL_ROLE_UI_AA;
                } else if (wave == IBR_WAVE_FAST_MONO) {
                    role = IBR_LVGL_ROLE_FAST_MONO;
                }
                ibr_lv_set_role(sh, sh->page_img, role);
                if (sh->on_request_refresh != NULL) {
                    sh->on_request_refresh(sh->host_ctx, wave);
                }
            }
        }
    } else {
        const rd_session_t *sess = ibr_core_reader_session(sh->core);
        if (sess != NULL) {
            (void)rd_session_get_page_info(sess, &sh->scratch_pinfo);
        }
    }

    lv_obj_clean(sh->reader_chrome);
    lv_obj_remove_event_cb(sh->reader_root, on_reader_bg_click_cb);
    lv_obj_add_event_cb(sh->reader_root, on_reader_bg_click_cb, LV_EVENT_CLICKED, sh);

    uint16_t fn_count = ibr_core_reader_footnotes(sh->core, NULL, 0u);

    /* Friendly centered notice if current chapter is still downloading/missing */
    if (sh->scratch_pinfo.missing_chapter && !overlay_open) {
        int32_t card_w = (int32_t)sh->disp_w - 2 * ibr_lv_sx(sh, 48);
        int32_t card_h = ibr_lv_sy(sh, 190);
        lv_obj_t *card = ibr_lv_make_box(sh->reader_chrome,
                                         ((int32_t)sh->disp_w - card_w) / 2,
                                         ((int32_t)sh->disp_h - card_h) / 2,
                                         card_w, card_h);
        lv_obj_set_style_bg_color(card, ibr_lv_bg(sh), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(card, ibr_lv_sx(sh, 2), 0);
        lv_obj_set_style_border_color(card, ibr_lv_fg(sh), 0);
        lv_obj_set_style_radius(card, ibr_lv_sx(sh, 12), 0);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(card, stop_bubble_cb, LV_EVENT_CLICKED, NULL);

        ibr_lv_sb_t mb;
        ibr_lv_sb_init(&mb, sh->fmt_a, sizeof(sh->fmt_a));
        ibr_lv_sb_str(&mb, "正在加载第 ");
        ibr_lv_sb_u32(&mb, sh->scratch_pinfo.chapter_index + 1u);
        ibr_lv_sb_str(&mb, " 章…");
        lv_obj_t *ml = ibr_lv_make_label(sh, card, sh->fmt_a, ibr_lv_font_emphasis(sh),
                                         LV_TEXT_ALIGN_CENTER, true);
        lv_obj_set_width(ml, card_w - ibr_lv_sx(sh, 32));
        lv_obj_set_pos(ml, ibr_lv_sx(sh, 16), ibr_lv_sy(sh, 32));

        int32_t bw = ibr_lv_sx(sh, 140);
        int32_t bh = ibr_lv_sy(sh, 44);
        (void)ibr_lv_make_pill_btn(sh, card, "返回目录", (card_w - bw) / 2,
                                   card_h - bh - ibr_lv_sy(sh, 24), bw, bh,
                                   false, on_reader_toc_cb, sh);
    }

    if (sh->overlay == IBR_LV_OVERLAY_NONE) {
        if (show_footer) {
            build_reader_footer(sh, sh->reader_chrome, &sh->scratch_pinfo, fn_count);
        }
        ibr_core_schedule_prerender(sh->core);
    } else if (sh->overlay == IBR_LV_OVERLAY_SETTINGS) {
        build_reader_top_bar(sh, sh->reader_chrome, rdoc, fn_count);
        build_reader_settings_drawer(sh, sh->reader_chrome, &sh->scratch_pinfo);
    } else if (sh->overlay == IBR_LV_OVERLAY_ACTIONS) {
        build_reader_top_bar(sh, sh->reader_chrome, rdoc, fn_count);
        build_reader_actions_drawer(sh, sh->reader_chrome, rdoc);
    } else if (sh->overlay == IBR_LV_OVERLAY_FOOTNOTES) {
        build_reader_top_bar(sh, sh->reader_chrome, rdoc, fn_count);
        build_reader_footnotes_popup(sh, sh->reader_chrome);
    }
}
