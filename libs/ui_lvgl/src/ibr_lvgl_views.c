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
    sh->list_menu_open = false;
    sh->overlay        = IBR_LV_OVERLAY_NONE;
    if (act_id == IBR_LV_SWITCH_ACT_ID) {
        uint32_t pcnt = ibr_core_provider_count(sh->core);
        if (pcnt > 1u) {
            uint32_t next = (ibr_core_active_provider_index(sh->core) + 1u) % pcnt;
            (void)ibr_core_switch_provider(sh->core, next);
            ibr_lv_request_sync(sh, true);
        }
        return;
    }
    (void)ibr_core_trigger_action(sh->core, act_id);
    ibr_lv_request_sync(sh, false);
}

static void on_list_menu_toggle_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    sh->list_menu_open = !sh->list_menu_open;
    ibr_lv_request_sync(sh, false);
}

static void on_list_menu_close_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL || !sh->list_menu_open) {
        return;
    }
    sh->list_menu_open = false;
    ibr_lv_request_sync(sh, false);
}

static void on_list_row_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *target     = (lv_obj_t *)lv_event_get_current_target(e);
    if (sh == NULL || target == NULL) {
        return;
    }
    sh->list_menu_open = false;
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

static void on_reader_exit_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    sh->overlay = IBR_LV_OVERLAY_NONE;
    (void)ibr_core_reader_exit(sh->core);
    ibr_lv_request_sync(sh, true);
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

static void on_reader_sheet_back_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    if (sh->overlay == IBR_LV_OVERLAY_TYPO_MORE) {
        sh->overlay = IBR_LV_OVERLAY_TYPO;
    } else if (sh->overlay == IBR_LV_OVERLAY_FOOTNOTES) {
        sh->overlay = IBR_LV_OVERLAY_PROGRESS;
    } else {
        sh->overlay = IBR_LV_OVERLAY_NONE;
    }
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

static void on_reader_tab_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    lv_obj_t *target     = (lv_obj_t *)lv_event_get_current_target(e);
    if (sh == NULL || target == NULL) {
        return;
    }
    uint32_t tab = (uint32_t)(uintptr_t)lv_obj_get_user_data(target);
    if (tab == 0u) {
        on_reader_toc_cb(e);
        return;
    }
    ibr_lv_overlay_t next = IBR_LV_OVERLAY_PROGRESS;
    if (tab == 2u) {
        next = IBR_LV_OVERLAY_TYPO;
    } else if (tab == 3u) {
        next = IBR_LV_OVERLAY_ACTIONS;
    }
    if (sh->overlay != next) {
        sh->overlay = next;
        ibr_lv_request_sync(sh, false);
    }
}

static void on_reader_open_typo_more_cb(lv_event_t *e) {
    lv_event_stop_bubbling(e);
    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)lv_event_get_user_data(e);
    if (sh == NULL) {
        return;
    }
    sh->overlay = IBR_LV_OVERLAY_TYPO_MORE;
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
    uint16_t reserve = p->show_footer ? (uint16_t)ibr_lv_sy(sh, 50) : 0u;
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
        sh->overlay = IBR_LV_OVERLAY_PROGRESS;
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
 * Optional Standalone Header (large native-style back chevron + title)
 * ------------------------------------------------------------------------- */
static int32_t build_standalone_header(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                                       int32_t cw, const char *title) {
    if (!sh->show_own_header) {
        return 0;
    }
    int32_t hdr_h = ibr_lv_sy(sh, 84);
    lv_obj_t *hdr = ibr_lv_make_box(root, 0, 0, cw, hdr_h);
    lv_obj_set_style_bg_color(hdr, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(hdr, ibr_lv_sx(sh, 2), 0);
    lv_obj_set_style_border_color(hdr, ibr_lv_fg(sh), 0);

    int32_t back_w = ibr_lv_sx(sh, 100);
    (void)ibr_lv_make_chevron_btn(sh, hdr, IBR_LV_CHEVRON_LEFT,
                                  0, 0, back_w, hdr_h - 2, on_back_btn_cb, sh);

    lv_obj_t *tl = ibr_lv_make_label(sh, hdr, (title != NULL) ? title : "ibreader",
                                     ibr_lv_font_emphasis(sh), LV_TEXT_ALIGN_CENTER, false);
    int32_t tw = (cw > 2 * back_w) ? (cw - 2 * back_w) : cw;
    lv_obj_set_width(tl, tw);
    lv_obj_center(tl);
    return hdr_h;
}

/* -------------------------------------------------------------------------
 * View 1: IBR_VIEW_LIST (Bookshelf w/ Covers OR Compact Catalog/TOC)
 * Unified 4.7" design: clean header + single large "管理" action button,
 * full-width rows, 96 px docked pagination bar, full-width bottom action sheet.
 * ------------------------------------------------------------------------- */
static uint8_t count_list_toolbar(const ibr_lvgl_shell_t *sh, const ibr_list_view_t *lv,
                                  uint8_t *out_base_cnt) {
    uint8_t base_cnt = (lv->toolbar_actions != NULL) ? lv->toolbar_count : 0u;
    uint32_t pcnt    = ibr_core_provider_count(sh->core);
    uint8_t total    = (uint8_t)(base_cnt + ((pcnt > 1u) ? 1u : 0u));
    if (total > IBR_LVGL_MAX_TB_BTNS) {
        total = IBR_LVGL_MAX_TB_BTNS;
    }
    if (out_base_cnt != NULL) {
        *out_base_cnt = base_cnt;
    }
    return total;
}

static int32_t build_list_header(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                                 const ibr_list_view_t *lv, const ibr_provider_t *ap,
                                 int32_t cw, int32_t pad, int32_t cur_y) {
    uint8_t base_cnt = 0u;
    uint8_t total_tb = count_list_toolbar(sh, lv, &base_cnt);
    bool has_status  = (lv->status_text != NULL && lv->status_text[0] != '\0');

    int32_t btn_h = ibr_lv_sy(sh, 74);
    int32_t hdr_h = has_status ? ibr_lv_sy(sh, 108) : ibr_lv_sy(sh, 92);
    int32_t btn_w = (total_tb == 1u) ? ibr_lv_sx(sh, 160)
                  : (total_tb > 1u)  ? ibr_lv_sx(sh, 144)
                  : 0;
    int32_t iw = cw - 2 * pad;
    int32_t text_w = (btn_w > 0) ? (iw - btn_w - ibr_lv_sx(sh, 16)) : iw;
    if (text_w < ibr_lv_sx(sh, 80)) {
        text_w = iw;
    }

    const char *heading = (lv->heading != NULL && lv->heading[0] != '\0')
                        ? lv->heading
                        : ((ap != NULL) ? ap->display_name : "书架");
    int32_t lh1 = (int32_t)ibr_lv_font_emphasis(sh)->line_height;
    int32_t lh2 = (int32_t)ibr_lv_font_caption(sh)->line_height;
    int32_t gap = ibr_lv_sy(sh, 6);
    int32_t text_h = lh1 + (has_status ? (gap + lh2) : 0);
    int32_t ty = cur_y + (hdr_h - text_h) / 2;

    lv_obj_t *hl = ibr_lv_make_label(sh, root, heading, ibr_lv_font_emphasis(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(hl, text_w);
    lv_obj_set_pos(hl, pad, ty);

    if (has_status) {
        lv_obj_t *sl = ibr_lv_make_label(sh, root, lv->status_text, ibr_lv_font_caption(sh),
                                         LV_TEXT_ALIGN_LEFT, false);
        lv_obj_set_width(sl, text_w);
        lv_obj_set_pos(sl, pad, ty + lh1 + gap);
    }

    if (total_tb == 1u) {
        const char *lbl = NULL;
        uint32_t act_id = IBR_LV_SWITCH_ACT_ID;
        bool active     = false;
        if (base_cnt >= 1u) {
            lbl    = lv->toolbar_actions[0].label;
            act_id = lv->toolbar_actions[0].action_id;
            active = lv->toolbar_actions[0].selected;
        } else {
            lbl = "切换书源";
        }
        lv_obj_t *b = ibr_lv_make_pill_btn(sh, root, lbl, cw - pad - btn_w,
                                           cur_y + (hdr_h - btn_h) / 2, btn_w, btn_h,
                                           active, on_toolbar_action_cb, sh);
        lv_obj_set_user_data(b, (void *)(uintptr_t)act_id);
    } else if (total_tb > 1u) {
        (void)ibr_lv_make_pill_btn(sh, root, "管理", cw - pad - btn_w,
                                   cur_y + (hdr_h - btn_h) / 2, btn_w, btn_h,
                                   sh->list_menu_open, on_list_menu_toggle_cb, sh);
    }

    int32_t rule_y = cur_y + hdr_h;
    lv_obj_t *rule = ibr_lv_make_box(root, 0, rule_y, cw, ibr_lv_sy(sh, 2));
    lv_obj_set_style_bg_color(rule, ibr_lv_fg(sh), 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
    lv_obj_clear_flag(rule, LV_OBJ_FLAG_CLICKABLE);
    return rule_y + ibr_lv_sy(sh, 2);
}

static void build_cover_thumb(ibr_lvgl_shell_t *sh, lv_obj_t *row,
                              const ibr_list_item_t *it, uint32_t r,
                              uint32_t abs_idx, int32_t pad, int32_t left_w, int32_t row_h) {
    int32_t cov_h = row_h - ibr_lv_sy(sh, 24);
    if (cov_h < ibr_lv_sy(sh, 54)) cov_h = ibr_lv_sy(sh, 54);
    int32_t cov_w = (cov_h * 3) / 4;
    if (cov_w > left_w - ibr_lv_sx(sh, 12)) {
        cov_w = left_w - ibr_lv_sx(sh, 12);
    }

    if (r < IBR_LVGL_MAX_COVERS && it->cover != NULL
        && ibr_lv_upload_l8_bitmap(sh, &sh->cover_imgs[r], it->cover,
                                   (uint16_t)cov_w, (uint16_t)cov_h, false)) {
        lv_obj_t *img = lv_image_create(row);
        lv_image_set_src(img, &sh->cover_imgs[r].dsc);
        int32_t iw_c = (int32_t)sh->cover_imgs[r].dsc.header.w;
        int32_t ih_c = (int32_t)sh->cover_imgs[r].dsc.header.h;
        lv_obj_set_pos(img, pad + (left_w - iw_c) / 2, (row_h - ih_c) / 2);
        lv_obj_set_style_border_width(img, 1, 0);
        lv_obj_set_style_border_color(img, ibr_lv_fg(sh), 0);
        lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
        ibr_lv_set_role(sh, img, IBR_LVGL_ROLE_COVER);
        return;
    }

    lv_obj_t *ph = ibr_lv_make_box(row, pad + (left_w - cov_w) / 2,
                                   (row_h - cov_h) / 2, cov_w, cov_h);
    lv_obj_set_style_bg_color(ph, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(ph, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ph, 1, 0);
    lv_obj_set_style_border_color(ph, ibr_lv_fg(sh), 0);
    lv_obj_set_style_radius(ph, ibr_lv_sx(sh, 6), 0);
    lv_obj_clear_flag(ph, LV_OBJ_FLAG_CLICKABLE);

    ibr_lv_sb_t nb;
    ibr_lv_sb_init(&nb, sh->fmt_a, sizeof(sh->fmt_a));
    ibr_lv_sb_u32(&nb, abs_idx + 1u);
    lv_obj_t *nl = ibr_lv_make_label(sh, ph, sh->fmt_a, ibr_lv_font_body(sh),
                                     LV_TEXT_ALIGN_CENTER, false);
    lv_obj_set_width(nl, (cov_w > 4) ? (cov_w - 4) : cov_w);
    lv_obj_clear_flag(nl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(nl);
}

static void build_list_cover_row(ibr_lvgl_shell_t *sh, lv_obj_t *row,
                                 const ibr_list_item_t *it, uint32_t r,
                                 uint32_t abs_idx, int32_t pad, int32_t cw, int32_t row_h) {
    int32_t left_w = ibr_lv_sx(sh, 112);
    build_cover_thumb(sh, row, it, r, abs_idx, pad, left_w, row_h);

    int32_t tx       = pad + left_w + ibr_lv_sx(sh, 14);
    int32_t tw       = (cw - pad > tx) ? (cw - pad - tx) : ibr_lv_sx(sh, 40);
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
    lv_obj_clear_flag(tl, LV_OBJ_FLAG_CLICKABLE);
    ty += lh1 + line_gap;

    if (has_sub) {
        lv_obj_t *sub = ibr_lv_make_label(sh, row, it->subtitle, ibr_lv_font_caption(sh),
                                          LV_TEXT_ALIGN_LEFT, false);
        lv_obj_set_width(sub, tw);
        lv_obj_set_pos(sub, tx, ty);
        lv_obj_clear_flag(sub, LV_OBJ_FLAG_CLICKABLE);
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
        lv_obj_clear_flag(ml, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void build_list_compact_row(ibr_lvgl_shell_t *sh, lv_obj_t *row,
                                   const ibr_list_item_t *it, int32_t pad,
                                   int32_t cw, int32_t row_h) {
    int32_t iw     = cw - 2 * pad;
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
        lv_obj_set_pos(rl, cw - pad - rw_lbl,
                       (row_h - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);
        lv_obj_clear_flag(rl, LV_OBJ_FLAG_CLICKABLE);
        right_res = rw_lbl + ibr_lv_sx(sh, 12);
    }

    lv_obj_t *tl = ibr_lv_make_label(sh, row, it->title, ibr_lv_font_body(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    int32_t tw = iw - indent - right_res;
    lv_obj_set_width(tl, (tw > 20) ? tw : 20);
    lv_obj_set_pos(tl, pad + indent, ty);
    lv_obj_clear_flag(tl, LV_OBJ_FLAG_CLICKABLE);
}

static void build_list_pagination(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                                  int32_t cw, int32_t footer_y, int32_t footer_h) {
    lv_obj_t *bar = ibr_lv_make_box(root, 0, footer_y, cw, footer_h);
    lv_obj_set_style_bg_color(bar, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(bar, ibr_lv_sy(sh, 2), 0);
    lv_obj_set_style_border_color(bar, ibr_lv_fg(sh), 0);

    uint32_t cur_page    = ibr_core_list_page(sh->core);
    uint32_t total_pages = ibr_core_list_page_count(sh->core);
    int32_t side_w       = (cw * 36) / 100;
    int32_t inner_h      = footer_h - ibr_lv_sy(sh, 2);
    int32_t pad_h        = ibr_lv_sx(sh, 18);

    if (cur_page > 0u) {
        lv_obj_t *pb = ibr_lv_make_pill_btn(sh, bar, "上一页", pad_h,
                                            (inner_h - ibr_lv_sy(sh, 76)) / 2,
                                            side_w - pad_h, ibr_lv_sy(sh, 76),
                                            false, on_list_page_cb, sh);
        lv_obj_set_user_data(pb, (void *)(uintptr_t)(cur_page - 1u));
    }
    if (cur_page + 1u < total_pages) {
        lv_obj_t *nb = ibr_lv_make_pill_btn(sh, bar, "下一页", cw - side_w,
                                            (inner_h - ibr_lv_sy(sh, 76)) / 2,
                                            side_w - pad_h, ibr_lv_sy(sh, 76),
                                            false, on_list_page_cb, sh);
        lv_obj_set_user_data(nb, (void *)(uintptr_t)(cur_page + 1u));
    }

    ibr_lv_sb_t psb;
    ibr_lv_sb_init(&psb, sh->fmt_a, sizeof(sh->fmt_a));
    ibr_lv_sb_u32(&psb, cur_page + 1u);
    ibr_lv_sb_str(&psb, " / ");
    ibr_lv_sb_u32(&psb, total_pages);
    lv_obj_t *pl = ibr_lv_make_label(sh, bar, sh->fmt_a, ibr_lv_font_body(sh),
                                     LV_TEXT_ALIGN_CENTER, false);
    lv_obj_set_width(pl, cw - 2 * side_w);
    lv_obj_set_pos(pl, side_w, (inner_h - (int32_t)ibr_lv_font_body(sh)->line_height) / 2);
}

static void build_list_action_sheet(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                                    const ibr_list_view_t *lv, int32_t cw, int32_t ch) {
    uint8_t base_cnt = 0u;
    uint8_t total_tb = count_list_toolbar(sh, lv, &base_cnt);
    if (total_tb == 0u) {
        sh->list_menu_open = false;
        return;
    }

    lv_obj_t *scrim = ibr_lv_make_box(root, 0, 0, cw, ch);
    lv_obj_set_style_bg_opa(scrim, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scrim, on_list_menu_close_cb, LV_EVENT_CLICKED, sh);

    int32_t sheet_w = cw;
    int32_t hdr_h   = ibr_lv_sy(sh, 84);
    int32_t row_h   = ibr_lv_sy(sh, 86);
    int32_t max_sh  = ch - ibr_lv_sy(sh, 48);
    int32_t bot_pad = ibr_lv_sy(sh, 10);
    int32_t top_bw  = ibr_lv_sy(sh, 2);
    if (top_bw + hdr_h + (int32_t)total_tb * row_h + bot_pad > max_sh) {
        row_h = (max_sh - top_bw - hdr_h - bot_pad) / (int32_t)total_tb;
        if (row_h < ibr_lv_sy(sh, 72)) {
            row_h = ibr_lv_sy(sh, 72);
        }
    }
    int32_t sheet_h = top_bw + hdr_h + (int32_t)total_tb * row_h + bot_pad;
    if (sheet_h > ch) {
        sheet_h = ch;
    }

    lv_obj_t *sheet = ibr_lv_make_box(scrim, 0, ch - sheet_h, sheet_w, sheet_h);
    lv_obj_set_style_bg_color(sheet, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(sheet, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sheet, top_bw, 0);
    lv_obj_set_style_border_color(sheet, ibr_lv_fg(sh), 0);
    lv_obj_set_style_border_side(sheet, LV_BORDER_SIDE_TOP, 0);
    lv_obj_add_flag(sheet, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sheet, stop_bubble_cb, LV_EVENT_CLICKED, NULL);

    int32_t inner_w = sheet_w;
    int32_t chev_w  = ibr_lv_sx(sh, 96);
    (void)ibr_lv_make_chevron_btn(sh, sheet, IBR_LV_CHEVRON_DOWN,
                                  0, 0, chev_w, hdr_h, on_list_menu_close_cb, sh);
    const char *stitle = lv->with_covers ? "书架与账号管理" : "目录与离线管理";
    lv_obj_t *tl = ibr_lv_make_label(sh, sheet, stitle, ibr_lv_font_emphasis(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(tl, inner_w - chev_w - ibr_lv_sx(sh, 16));
    lv_obj_set_pos(tl, chev_w, (hdr_h - (int32_t)ibr_lv_font_emphasis(sh)->line_height) / 2);

    lv_obj_t *hrule = ibr_lv_make_box(sheet, 0, hdr_h - ibr_lv_sy(sh, 2), inner_w, ibr_lv_sy(sh, 2));
    lv_obj_set_style_bg_color(hrule, ibr_lv_fg(sh), 0);
    lv_obj_set_style_bg_opa(hrule, LV_OPA_COVER, 0);
    lv_obj_clear_flag(hrule, LV_OBJ_FLAG_CLICKABLE);

    int32_t y = hdr_h;
    uint32_t pcnt = ibr_core_provider_count(sh->core);
    for (uint8_t i = 0u; i < total_tb; i++) {
        const char *lbl = NULL;
        uint32_t act_id = IBR_LV_SWITCH_ACT_ID;
        bool active     = false;
        if (i < base_cnt) {
            lbl    = lv->toolbar_actions[i].label;
            act_id = lv->toolbar_actions[i].action_id;
            active = lv->toolbar_actions[i].selected;
        } else {
            ibr_lv_sb_t sb;
            ibr_lv_sb_init(&sb, sh->fmt_c, sizeof(sh->fmt_c));
            ibr_lv_sb_str(&sb, "切换书源 (");
            ibr_lv_sb_u32(&sb, ibr_core_active_provider_index(sh->core) + 1u);
            ibr_lv_sb_ch(&sb, '/');
            ibr_lv_sb_u32(&sb, pcnt);
            ibr_lv_sb_ch(&sb, ')');
            lbl = sh->fmt_c;
        }
        lv_obj_t *row = ibr_lv_make_row_btn(sh, sheet, lbl, NULL, 0, y, inner_w, row_h,
                                            true, active, (i + 1u < total_tb),
                                            on_toolbar_action_cb, sh);
        lv_obj_set_user_data(row, (void *)(uintptr_t)act_id);
        y += row_h;
    }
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
    int32_t pad = ibr_lv_sx(sh, 24);

    const ibr_provider_t *ap = ibr_core_provider_desc(
        sh->core, ibr_core_active_provider_index(sh->core));
    int32_t cur_y = build_standalone_header(sh, root, cw,
                                            (ap != NULL) ? ap->display_name : "阅读");
    cur_y = build_list_header(sh, root, lv, ap, cw, pad, cur_y);

    int32_t footer_h = ibr_lv_sy(sh, 96);
    int32_t footer_y = ch - footer_h;
    int32_t list_h   = footer_y - cur_y;
    if (list_h < ibr_lv_sy(sh, 100)) {
        list_h = ibr_lv_sy(sh, 100);
    }

    uint32_t per_page = ibr_core_list_per_page(sh->core);
    uint32_t cur_page = ibr_core_list_page(sh->core);

    if (lv->item_count == 0u || lv->get_item == NULL) {
        lv_obj_t *empty = ibr_lv_make_label(sh, root, "暂无内容", ibr_lv_font_body(sh),
                                            LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(empty, cw - 2 * pad);
        lv_obj_set_pos(empty, pad, cur_y + list_h / 2 - ibr_lv_sy(sh, 18));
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
            lv_obj_t *row = ibr_lv_make_box(root, 0, cur_y + (int32_t)r * row_h, cw, row_h);
            lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            ibr_lv_attach_haptic(sh, row);
            lv_obj_set_user_data(row, (void *)(uintptr_t)abs_idx);
            lv_obj_add_event_cb(row, on_list_row_cb, LV_EVENT_CLICKED, sh);

            if (lv->with_covers) {
                build_list_cover_row(sh, row, &sh->scratch_item, r, abs_idx, pad, cw, row_h);
            } else {
                build_list_compact_row(sh, row, &sh->scratch_item, pad, cw, row_h);
            }
            ibr_lv_make_divider(sh, row, pad, row_h - 1, cw - 2 * pad);
        }
    }

    build_list_pagination(sh, root, cw, footer_y, footer_h);

    if (sh->list_menu_open) {
        build_list_action_sheet(sh, root, lv, cw, ch);
    }
}

/* -------------------------------------------------------------------------
 * View 2: IBR_VIEW_MODAL (QR Login OR Rounded Card / Progress / Conflict)
 * Large 84-86 px thumb-friendly action buttons.
 * ------------------------------------------------------------------------- */
static void build_modal_qr(ibr_lvgl_shell_t *sh, lv_obj_t *root,
                           const ibr_modal_view_t *mv,
                           int32_t cw, int32_t ch, int32_t pad, int32_t iw,
                           int32_t top_y, uint8_t bcnt) {
    int32_t btn_h = ibr_lv_sy(sh, 84);
    int32_t gap   = ibr_lv_sy(sh, 18);
    int32_t cur_y = top_y + ibr_lv_sy(sh, 24);

    if (!sh->show_own_header && mv->title != NULL && mv->title[0] != '\0') {
        lv_obj_t *tl = ibr_lv_make_label(sh, root, mv->title, ibr_lv_font_emphasis(sh),
                                         LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(tl, iw);
        lv_obj_set_pos(tl, pad, cur_y);
        cur_y += (int32_t)ibr_lv_font_emphasis(sh)->line_height + ibr_lv_sy(sh, 16);
    }

    int32_t btns_h = (bcnt > 0u) ? (btn_h + gap) : 0;
    int32_t msg_h  = ibr_lv_sy(sh, 92);
    int32_t qr_max = (ch - cur_y) - btns_h - msg_h - ibr_lv_sy(sh, 52);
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
        int32_t bgap    = ibr_lv_sx(sh, 16);
        int32_t bw      = (bcnt == 1u) ? (iw * 72 / 100)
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
    int32_t bw    = ibr_lv_sx(sh, 2);
    int32_t bar_h = ibr_lv_sy(sh, 24);
    int32_t bar_y = card_h - card_pad - bar_h;
    lv_obj_t *track = ibr_lv_make_box(card, card_pad, bar_y, inner_w, bar_h);
    lv_obj_set_style_bg_color(track, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(track, bw, 0);
    lv_obj_set_style_border_color(track, ibr_lv_fg(sh), 0);
    lv_obj_set_style_radius(track, ibr_lv_sx(sh, 6), 0);

    int32_t track_iw = (inner_w > 2 * bw) ? (inner_w - 2 * bw) : 0;
    int32_t track_ih = (bar_h > 2 * bw) ? (bar_h - 2 * bw) : 0;
    int32_t fill_w   = (track_iw * pm) / 1000;
    if (fill_w > 0 && track_ih > 0) {
        lv_obj_t *fill = ibr_lv_make_box(track, 0, 0, fill_w, track_ih);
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
    int32_t btn_h     = ibr_lv_sy(sh, 86);
    int32_t gap       = ibr_lv_sy(sh, 18);
    int32_t card_pad  = ibr_lv_sx(sh, 26);
    int32_t inner_w   = iw - 2 * card_pad;
    int32_t content_h = 0;

    if (mv->title != NULL && mv->title[0] != '\0') {
        content_h += (int32_t)ibr_lv_font_emphasis(sh)->line_height + ibr_lv_sy(sh, 18);
    }
    if (mv->body != NULL && mv->body[0] != '\0') {
        lv_point_t bsz;
        lv_text_get_size(&bsz, mv->body, ibr_lv_font_body(sh),
                         0, ibr_lv_sy(sh, 10), inner_w, LV_TEXT_FLAG_NONE);
        content_h += bsz.y + ibr_lv_sy(sh, 14);
    }
    if (mv->progress_permille >= 0) {
        content_h += ibr_lv_sy(sh, 48);
    }

    int32_t stack_h = (bcnt > 0u) ? ((int32_t)bcnt * btn_h + ((int32_t)bcnt - 1) * gap) : 0;
    int32_t max_ch  = avail_h - stack_h - ibr_lv_sy(sh, 84);
    int32_t card_h  = content_h + 2 * card_pad + ibr_lv_sy(sh, 20);
    int32_t min_ch  = ibr_lv_sy(sh, 190);
    if (card_h < min_ch) card_h = min_ch;
    if (card_h > max_ch && max_ch >= min_ch) card_h = max_ch;

    int32_t total_h = card_h + ((bcnt > 0u) ? (ibr_lv_sy(sh, 32) + stack_h) : 0);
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
        iy += (int32_t)ibr_lv_font_emphasis(sh)->line_height + ibr_lv_sy(sh, 18);
    }

    if (mv->body != NULL && mv->body[0] != '\0') {
        lv_obj_t *bl = ibr_lv_make_label(sh, card, mv->body, ibr_lv_font_body(sh),
                                         LV_TEXT_ALIGN_LEFT, true);
        lv_obj_set_width(bl, inner_w);
        lv_obj_set_pos(bl, card_pad, iy);
        lv_obj_set_style_text_line_space(bl, ibr_lv_sy(sh, 10), 0);
    }

    if (mv->progress_permille >= 0) {
        build_modal_progress_bar(sh, card, card_pad, inner_w, card_h, mv->progress_permille);
    }

    build_modal_card_buttons(sh, root, mv, pad, iw, card_y + card_h + ibr_lv_sy(sh, 32),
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
 * View 3: IBR_VIEW_READER (BookSettingsSheet Unified Design Language)
 * - Fullscreen reading + optional tappable footer
 * - Large top bar (148x80 back chevron + book title + large close button)
 * - Docked bottom sheet (2 px top border, sharp native BookSettingsSheet style)
 *   with 100 px 4-tab bar: 目录 | 进度 | 排版 | 更多
 * ------------------------------------------------------------------------- */
static void build_reader_footer(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                const rd_page_info_t *pi, uint16_t fn_count) {
    int32_t fh  = ibr_lv_sy(sh, 50);
    int32_t pad = ibr_lv_sx(sh, 24);
    int32_t fy  = (int32_t)sh->disp_h - fh;
    lv_obj_t *bar = ibr_lv_make_box(chrome, 0, fy, (int32_t)sh->disp_w, fh);
    lv_obj_set_style_bg_color(bar, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    ibr_lv_make_divider(sh, bar, pad, 0, (int32_t)sh->disp_w - 2 * pad);

    if (fn_count > 0u) {
        lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(bar, ibr_lv_sy(sh, 16));
        ibr_lv_attach_haptic(sh, bar);
        lv_obj_add_event_cb(bar, on_reader_open_footnotes_cb, LV_EVENT_CLICKED, sh);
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
    if (fn_count > 0u) {
        ibr_lv_sb_str(&rb, "  [注");
        ibr_lv_sb_u32(&rb, fn_count);
        ibr_lv_sb_ch(&rb, ']');
    }

    int32_t rw = ibr_lv_sx(sh, 260);
    lv_obj_t *rl = ibr_lv_make_label(sh, bar, sh->fmt_b, ibr_lv_font_caption(sh),
                                     LV_TEXT_ALIGN_RIGHT, false);
    lv_obj_set_width(rl, rw);
    lv_obj_set_pos(rl, (int32_t)sh->disp_w - pad - rw,
                   (fh - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);
    lv_obj_clear_flag(rl, LV_OBJ_FLAG_CLICKABLE);

    const char *btitle = ibr_core_current_view(sh->core)->reader.book_title;
    int32_t lw = (int32_t)sh->disp_w - 2 * pad - rw - ibr_lv_sx(sh, 12);
    if (btitle != NULL && lw > 40) {
        lv_obj_t *ll = ibr_lv_make_label(sh, bar, btitle, ibr_lv_font_caption(sh),
                                         LV_TEXT_ALIGN_LEFT, false);
        lv_obj_set_width(ll, lw);
        lv_obj_set_pos(ll, pad, (fh - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);
        lv_obj_clear_flag(ll, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void build_reader_top_bar(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                 const ibr_reader_doc_t *rdoc) {
    int32_t bar_h = ibr_lv_sy(sh, 84);
    lv_obj_t *top = ibr_lv_make_box(chrome, 0, (int32_t)sh->status_bar_h,
                                    (int32_t)sh->disp_w, bar_h);
    lv_obj_set_style_bg_color(top, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(top, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(top, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(top, ibr_lv_sx(sh, 2), 0);
    lv_obj_set_style_border_color(top, ibr_lv_fg(sh), 0);
    lv_obj_add_flag(top, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(top, stop_bubble_cb, LV_EVENT_CLICKED, NULL);

    /* Large top-left back button (chevron + "返回", 148x80 px + ext_click_area) */
    int32_t back_w = ibr_lv_sx(sh, 148);
    int32_t chev_w = ibr_lv_sx(sh, 64);
    lv_obj_t *back = ibr_lv_make_chevron_btn(sh, top, IBR_LV_CHEVRON_LEFT,
                                             0, 0, chev_w, bar_h - 2,
                                             on_reader_exit_cb, sh);
    lv_obj_set_size(back, back_w, bar_h - 2);
    lv_obj_t *blbl = ibr_lv_make_label(sh, back, "返回", ibr_lv_font_body(sh),
                                       LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(blbl, back_w - chev_w);
    lv_obj_set_pos(blbl, chev_w - ibr_lv_sx(sh, 8),
                   (bar_h - 2 - (int32_t)ibr_lv_font_body(sh)->line_height) / 2);
    lv_obj_clear_flag(blbl, LV_OBJ_FLAG_CLICKABLE);

    int32_t pad     = ibr_lv_sx(sh, 18);
    int32_t close_w = ibr_lv_sx(sh, 120);
    int32_t close_h = ibr_lv_sy(sh, 68);
    (void)ibr_lv_make_pill_btn(sh, top, "关闭",
                               (int32_t)sh->disp_w - pad - close_w,
                               (bar_h - 2 - close_h) / 2,
                               close_w, close_h, false,
                               on_reader_close_overlay_cb, sh);

    int32_t tx = back_w + ibr_lv_sx(sh, 8);
    int32_t tw = (int32_t)sh->disp_w - pad - close_w - ibr_lv_sx(sh, 12) - tx;
    if (tw > 40) {
        const char *title = (rdoc->book_title != NULL) ? rdoc->book_title : "阅读";
        lv_obj_t *tl = ibr_lv_make_label(sh, top, title, ibr_lv_font_emphasis(sh),
                                         LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(tl, tw);
        lv_obj_set_pos(tl, tx, (bar_h - 2 - (int32_t)ibr_lv_font_emphasis(sh)->line_height) / 2);
    }
}

static void draw_tab_icon(const ibr_lvgl_shell_t *sh, lv_obj_t *btn,
                          uint8_t tab_idx, int32_t tab_w, int32_t top_y) {
    lv_color_t fg = ibr_lv_fg(sh);
    int32_t iw    = ibr_lv_sx(sh, 36);
    int32_t ih    = ibr_lv_sy(sh, 28);
    int32_t ix    = (tab_w - iw) / 2;

    if (tab_idx == 0u) {
        /* TOC: 3 crisp horizontal bars with leading dots */
        int32_t bh = ibr_lv_sy(sh, 4);
        int32_t dw = ibr_lv_sx(sh, 5);
        int32_t lw = iw - dw - ibr_lv_sx(sh, 6);
        for (int32_t k = 0; k < 3; k++) {
            int32_t ky = top_y + k * ((ih - bh) / 2);
            lv_obj_t *dot = ibr_lv_make_box(btn, ix, ky, dw, bh);
            lv_obj_set_style_bg_color(dot, fg, 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
            lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_t *bar = ibr_lv_make_box(btn, ix + dw + ibr_lv_sx(sh, 6), ky, lw, bh);
            lv_obj_set_style_bg_color(bar, fg, 0);
            lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
            lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        }
    } else if (tab_idx == 1u) {
        /* Progress: slider rail + circular knob */
        int32_t rh = ibr_lv_sy(sh, 4);
        lv_obj_t *rail = ibr_lv_make_box(btn, ix, top_y + (ih - rh) / 2, iw, rh);
        lv_obj_set_style_bg_color(rail, fg, 0);
        lv_obj_set_style_bg_opa(rail, LV_OPA_COVER, 0);
        lv_obj_clear_flag(rail, LV_OBJ_FLAG_CLICKABLE);

        int32_t kd = ibr_lv_sy(sh, 14);
        lv_obj_t *knob = ibr_lv_make_box(btn, ix + (iw * 6) / 10 - kd / 2,
                                         top_y + (ih - kd) / 2, kd, kd);
        lv_obj_set_style_bg_color(knob, fg, 0);
        lv_obj_set_style_bg_opa(knob, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(knob, LV_RADIUS_CIRCLE, 0);
        lv_obj_clear_flag(knob, LV_OBJ_FLAG_CLICKABLE);
    } else if (tab_idx == 2u) {
        /* Typography: crisp "Aa" glyph */
        const lv_font_t *f = ibr_lv_font_caption(sh);
        lv_obj_t *aa = ibr_lv_make_label(sh, btn, "Aa", f, LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(aa, tab_w);
        lv_obj_set_pos(aa, 0, top_y + (ih - (int32_t)f->line_height) / 2);
        lv_obj_clear_flag(aa, LV_OBJ_FLAG_CLICKABLE);
    } else {
        /* More: 3 solid dots */
        int32_t dd  = ibr_lv_sy(sh, 8);
        int32_t gap = ibr_lv_sx(sh, 7);
        int32_t sx  = (tab_w - (3 * dd + 2 * gap)) / 2;
        for (int32_t k = 0; k < 3; k++) {
            lv_obj_t *dot = ibr_lv_make_box(btn, sx + k * (dd + gap),
                                            top_y + (ih - dd) / 2, dd, dd);
            lv_obj_set_style_bg_color(dot, fg, 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
            lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        }
    }
}

static void build_reader_sheet_nav(ibr_lvgl_shell_t *sh, lv_obj_t *sheet,
                                   int32_t inner_w, int32_t nav_y, int32_t nav_h) {
    lv_obj_t *nav = ibr_lv_make_box(sheet, 0, nav_y, inner_w, nav_h);
    lv_obj_set_style_bg_color(nav, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(nav, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(nav, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(nav, ibr_lv_sy(sh, 2), 0);
    lv_obj_set_style_border_color(nav, ibr_lv_fg(sh), 0);

    static const char *const kTabLabels[4] = {"目录", "进度", "排版", "更多"};
    uint8_t active_tab = 1u;
    if (sh->overlay == IBR_LV_OVERLAY_TYPO || sh->overlay == IBR_LV_OVERLAY_TYPO_MORE) {
        active_tab = 2u;
    } else if (sh->overlay == IBR_LV_OVERLAY_ACTIONS) {
        active_tab = 3u;
    }

    int32_t tab_w = inner_w / 4;
    int32_t tab_h = nav_h - ibr_lv_sy(sh, 2);
    for (uint8_t t = 0u; t < 4u; t++) {
        int32_t tx   = (int32_t)t * tab_w;
        int32_t tw_t = (t == 3u) ? (inner_w - tx) : tab_w;
        bool sel     = (t == active_tab);
        lv_obj_t *tb = ibr_lv_make_box(nav, tx, 0, tw_t, tab_h);
        lv_obj_set_style_bg_opa(tb, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(tb, LV_OBJ_FLAG_CLICKABLE);
        ibr_lv_attach_haptic(sh, tb);
        lv_obj_set_user_data(tb, (void *)(uintptr_t)t);
        lv_obj_add_event_cb(tb, on_reader_tab_cb, LV_EVENT_CLICKED, sh);

        draw_tab_icon(sh, tb, t, tw_t, ibr_lv_sy(sh, 12));

        const lv_font_t *tf = sel ? ibr_lv_font_emphasis(sh) : ibr_lv_font_body(sh);
        lv_obj_t *lbl = ibr_lv_make_label(sh, tb, kTabLabels[t], tf,
                                          LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(lbl, tw_t - 4);
        lv_obj_set_pos(lbl, 2, tab_h - (int32_t)tf->line_height - ibr_lv_sy(sh, 14));
        lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

        if (sel) {
            int32_t ind_w = ibr_lv_sx(sh, 84);
            if (ind_w > tw_t - ibr_lv_sx(sh, 16)) {
                ind_w = tw_t - ibr_lv_sx(sh, 16);
            }
            int32_t ind_h = ibr_lv_sy(sh, 4);
            lv_obj_t *ind = ibr_lv_make_box(tb, (tw_t - ind_w) / 2,
                                            tab_h - ind_h - ibr_lv_sy(sh, 4), ind_w, ind_h);
            lv_obj_set_style_bg_color(ind, ibr_lv_fg(sh), 0);
            lv_obj_set_style_bg_opa(ind, LV_OPA_COVER, 0);
            lv_obj_clear_flag(ind, LV_OBJ_FLAG_CLICKABLE);
        }
    }
}

static lv_obj_t *create_reader_sheet_frame(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                           int32_t body_h, const char *title,
                                           const char *header_right, bool subpage_back,
                                           int32_t *out_inner_w, int32_t *out_body_y) {
    int32_t sheet_w = (int32_t)sh->disp_w;
    int32_t inner_w = sheet_w;
    int32_t top_bw  = ibr_lv_sy(sh, 2);
    int32_t hdr_h   = ibr_lv_sy(sh, 78);
    int32_t nav_h   = ibr_lv_sy(sh, 100);
    int32_t max_h   = (int32_t)sh->disp_h - (int32_t)sh->status_bar_h - ibr_lv_sy(sh, 86);
    int32_t sheet_h = top_bw + hdr_h + body_h + nav_h;
    if (sheet_h > max_h && max_h > top_bw + hdr_h + nav_h + ibr_lv_sy(sh, 80)) {
        sheet_h = max_h;
    }

    lv_obj_t *sheet = ibr_lv_make_box(chrome, 0, (int32_t)sh->disp_h - sheet_h,
                                      sheet_w, sheet_h);
    lv_obj_set_style_bg_color(sheet, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(sheet, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sheet, top_bw, 0);
    lv_obj_set_style_border_color(sheet, ibr_lv_fg(sh), 0);
    lv_obj_set_style_border_side(sheet, LV_BORDER_SIDE_TOP, 0);
    lv_obj_add_flag(sheet, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sheet, stop_bubble_cb, LV_EVENT_CLICKED, NULL);

    /* Native BookSettingsSheet header: left large chevron (< or v) + title */
    int32_t chev_w = ibr_lv_sx(sh, 96);
    (void)ibr_lv_make_chevron_btn(sh, sheet,
                                  subpage_back ? IBR_LV_CHEVRON_LEFT : IBR_LV_CHEVRON_DOWN,
                                  0, 0, chev_w, hdr_h, on_reader_sheet_back_cb, sh);

    int32_t right_res = ibr_lv_sx(sh, 24);
    if (header_right != NULL && header_right[0] != '\0') {
        int32_t rw = ibr_lv_sx(sh, 240);
        lv_obj_t *rl = ibr_lv_make_label(sh, sheet, header_right, ibr_lv_font_caption(sh),
                                         LV_TEXT_ALIGN_RIGHT, false);
        lv_obj_set_width(rl, rw);
        lv_obj_set_pos(rl, inner_w - ibr_lv_sx(sh, 24) - rw,
                       (hdr_h - (int32_t)ibr_lv_font_caption(sh)->line_height) / 2);
        right_res = rw + ibr_lv_sx(sh, 32);
    }

    lv_obj_t *tl = ibr_lv_make_label(sh, sheet, title, ibr_lv_font_emphasis(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    int32_t tw = inner_w - chev_w - right_res;
    lv_obj_set_width(tl, (tw > 40) ? tw : 40);
    lv_obj_set_pos(tl, chev_w, (hdr_h - (int32_t)ibr_lv_font_emphasis(sh)->line_height) / 2);
    ibr_lv_make_divider(sh, sheet, 0, hdr_h - 1, inner_w);

    build_reader_sheet_nav(sh, sheet, inner_w, sheet_h - top_bw - nav_h, nav_h);

    *out_inner_w = inner_w;
    *out_body_y  = hdr_h;
    return sheet;
}

static int32_t build_progress_summary_block(ibr_lvgl_shell_t *sh, lv_obj_t *sheet,
                                            const rd_page_info_t *pi, uint32_t ch_cnt,
                                            int32_t pad, int32_t cw, int32_t y) {
    y += ibr_lv_sy(sh, 18);
    ibr_lv_sb_t cb;
    ibr_lv_sb_init(&cb, sh->fmt_b, sizeof(sh->fmt_b));
    ibr_lv_sb_str(&cb, "第 ");
    ibr_lv_sb_u32(&cb, pi->chapter_index + 1u);
    ibr_lv_sb_str(&cb, " / ");
    ibr_lv_sb_u32(&cb, ch_cnt);
    ibr_lv_sb_str(&cb, " 章");
    lv_obj_t *cl = ibr_lv_make_label(sh, sheet, sh->fmt_b, ibr_lv_font_body(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(cl, cw);
    lv_obj_set_pos(cl, pad, y);
    y += (int32_t)ibr_lv_font_body(sh)->line_height + ibr_lv_sy(sh, 18);

    int32_t bw    = ibr_lv_sx(sh, 2);
    int32_t bar_h = ibr_lv_sy(sh, 16);
    lv_obj_t *track = ibr_lv_make_box(sheet, pad, y, cw, bar_h);
    lv_obj_set_style_bg_color(track, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(track, bw, 0);
    lv_obj_set_style_border_color(track, ibr_lv_fg(sh), 0);
    lv_obj_set_style_radius(track, ibr_lv_sx(sh, 6), 0);
    int32_t pm       = (pi->progress_permille > 1000u) ? 1000 : (int32_t)pi->progress_permille;
    int32_t track_iw = (cw > 2 * bw) ? (cw - 2 * bw) : 0;
    int32_t track_ih = (bar_h > 2 * bw) ? (bar_h - 2 * bw) : 0;
    int32_t fw       = (track_iw * pm) / 1000;
    if (fw > 0 && track_ih > 0) {
        lv_obj_t *fill = ibr_lv_make_box(track, 0, 0, fw, track_ih);
        lv_obj_set_style_bg_color(fill, ibr_lv_fg(sh), 0);
        lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(fill, ibr_lv_sx(sh, 4), 0);
    }
    return y + bar_h + ibr_lv_sy(sh, 24);
}

static void build_reader_progress_sheet(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                        const rd_page_info_t *pi, uint16_t fn_count) {
    const rd_session_t *sess = ibr_core_reader_session(sh->core);
    uint32_t ch_cnt = (sess != NULL && sess->chapter_count > 0u) ? sess->chapter_count : 1u;

    ibr_lv_sb_t hb;
    ibr_lv_sb_init(&hb, sh->fmt_a, sizeof(sh->fmt_a));
    ibr_lv_sb_u32(&hb, pi->page_index + 1u);
    ibr_lv_sb_str(&hb, " / ");
    ibr_lv_sb_u32(&hb, (pi->page_count > 0u) ? pi->page_count : 1u);
    ibr_lv_sb_str(&hb, "  ·  ");
    ibr_lv_sb_u32(&hb, pi->progress_permille / 10u);
    ibr_lv_sb_ch(&hb, '.');
    ibr_lv_sb_u32(&hb, pi->progress_permille % 10u);
    ibr_lv_sb_ch(&hb, '%');

    int32_t pad    = ibr_lv_sx(sh, 24);
    int32_t fn_row = (fn_count > 0u) ? ibr_lv_sy(sh, 86) : 0;
    int32_t body_h = ibr_lv_sy(sh, 214) + fn_row;

    int32_t inner_w = 0;
    int32_t y       = 0;
    lv_obj_t *sheet = create_reader_sheet_frame(sh, chrome, body_h, "阅读进度",
                                                sh->fmt_a, false, &inner_w, &y);
    int32_t cw = inner_w - 2 * pad;
    y = build_progress_summary_block(sh, sheet, pi, ch_cnt, pad, cw, y);

    /* Giant side-by-side Prev/Next Chapter buttons (304 x 84 px each) */
    int32_t gap = ibr_lv_sx(sh, 20);
    int32_t bw  = (cw - gap) / 2;
    int32_t bh  = ibr_lv_sy(sh, 84);
    if (pi->chapter_index > 0u) {
        lv_obj_t *pb = ibr_lv_make_pill_btn(sh, sheet, "上一章", pad, y, bw, bh,
                                            false, on_chapter_nav_cb, sh);
        lv_obj_set_user_data(pb, (void *)(uintptr_t)0u);
    } else {
        lv_obj_t *pb = ibr_lv_make_pill_btn(sh, sheet, "已是首章", pad, y, bw, bh,
                                            false, NULL, NULL);
        lv_obj_clear_flag(pb, LV_OBJ_FLAG_CLICKABLE);
    }

    if (sess != NULL && pi->chapter_index + 1u < sess->chapter_count) {
        lv_obj_t *nb = ibr_lv_make_pill_btn(sh, sheet, "下一章", pad + bw + gap, y,
                                            cw - bw - gap, bh, false, on_chapter_nav_cb, sh);
        lv_obj_set_user_data(nb, (void *)(uintptr_t)1u);
    } else {
        lv_obj_t *eb = ibr_lv_make_pill_btn(sh, sheet, "读完 · 目录", pad + bw + gap, y,
                                            cw - bw - gap, bh, true, on_chapter_nav_cb, sh);
        lv_obj_set_user_data(eb, (void *)(uintptr_t)2u);
    }
    y += bh + ibr_lv_sy(sh, 16);

    if (fn_count > 0u) {
        ibr_lv_make_divider(sh, sheet, pad, y, cw);
        ibr_lv_sb_t fb;
        ibr_lv_sb_init(&fb, sh->fmt_c, sizeof(sh->fmt_c));
        ibr_lv_sb_str(&fb, "查看本页脚注 (");
        ibr_lv_sb_u32(&fb, fn_count);
        ibr_lv_sb_ch(&fb, ')');
        (void)ibr_lv_make_row_btn(sh, sheet, sh->fmt_c, NULL, 0, y + 2,
                                  inner_w, ibr_lv_sy(sh, 84), true, false, false,
                                  on_reader_open_footnotes_cb, sh);
    }
}

static void build_four_preset_row(ibr_lvgl_shell_t *sh, lv_obj_t *sheet,
                                  const char *name, const char *const labels[4],
                                  uint8_t active_val, uint8_t group,
                                  int32_t pad, int32_t label_w,
                                  int32_t ctrl_x, int32_t ctrl_w,
                                  int32_t y, int32_t btn_h) {
    int32_t gap = ibr_lv_sx(sh, 10);
    lv_obj_t *nl = ibr_lv_make_label(sh, sheet, name, ibr_lv_font_body(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(nl, label_w);
    lv_obj_set_pos(nl, pad, y + (btn_h - (int32_t)ibr_lv_font_body(sh)->line_height) / 2);

    int32_t bw = (ctrl_w - 3 * gap) / 4;
    for (uint8_t i = 0u; i < 4u; i++) {
        int32_t bx = ctrl_x + (int32_t)i * (bw + gap);
        int32_t w  = (i == 3u) ? (ctrl_x + ctrl_w - bx) : bw;
        lv_obj_t *b = ibr_lv_make_pill_btn(sh, sheet, labels[i], bx, y, w, btn_h,
                                           active_val == i, on_pref_preset_cb, sh);
        lv_obj_set_user_data(b, (void *)(uintptr_t)(((uint32_t)group << 8) | i));
    }
}

static void build_reader_typo_sheet(ibr_lvgl_shell_t *sh, lv_obj_t *chrome) {
    static const char *const kSpacingLabels[4] = {"紧凑", "标准", "宽松", "特宽"};
    static const char *const kParaLabels[4]    = {"无", "标准", "宽松", "特宽"};
    static const char *const kMarginLabels[4]  = {"窄", "标准", "宽", "特宽"};

    ibr_reader_prefs_t *prefs = &sh->scratch_prefs;
    ibr_core_get_reader_prefs(sh->core, prefs);

    bool has_picker = (sh->on_open_font_picker != NULL);
    int32_t pad     = ibr_lv_sx(sh, 24);
    int32_t fbtn_h  = ibr_lv_sy(sh, 80);
    int32_t btn_h   = ibr_lv_sy(sh, 76);
    int32_t row_gap = ibr_lv_sy(sh, 18);
    int32_t more_h  = ibr_lv_sy(sh, 84);
    int32_t pick_h  = has_picker ? ibr_lv_sy(sh, 84) : 0;
    int32_t body_h  = ibr_lv_sy(sh, 20) + fbtn_h + 3 * btn_h + 3 * row_gap
                    + ibr_lv_sy(sh, 19) + pick_h + more_h;

    int32_t inner_w = 0;
    int32_t y       = 0;
    lv_obj_t *sheet = create_reader_sheet_frame(sh, chrome, body_h, "字体与排版",
                                                NULL, false, &inner_w, &y);

    int32_t cw      = inner_w - 2 * pad;
    int32_t label_w = ibr_lv_sx(sh, 88);
    int32_t ctrl_x  = pad + label_w;
    int32_t ctrl_w  = cw - label_w;
    y += ibr_lv_sy(sh, 20);

    /* Row 1: Giant A- / size / A+ font size stepper (140 x 80 px buttons!) */
    int32_t step_w = ibr_lv_sx(sh, 140);
    lv_obj_t *fl = ibr_lv_make_label(sh, sheet, "字号", ibr_lv_font_body(sh),
                                     LV_TEXT_ALIGN_LEFT, false);
    lv_obj_set_width(fl, label_w);
    lv_obj_set_pos(fl, pad, y + (fbtn_h - (int32_t)ibr_lv_font_body(sh)->line_height) / 2);

    lv_obj_t *bm = ibr_lv_make_pill_btn(sh, sheet, "A-", ctrl_x, y, step_w, fbtn_h,
                                        false, on_font_step_cb, sh);
    lv_obj_set_user_data(bm, (void *)(uintptr_t)1u);

    ibr_lv_sb_t nsb;
    ibr_lv_sb_init(&nsb, sh->fmt_c, sizeof(sh->fmt_c));
    ibr_lv_sb_u32(&nsb, prefs->font_size_px);
    ibr_lv_sb_str(&nsb, " px");
    lv_obj_t *sz_lbl = ibr_lv_make_label(sh, sheet, sh->fmt_c, ibr_lv_font_emphasis(sh),
                                         LV_TEXT_ALIGN_CENTER, false);
    lv_obj_set_width(sz_lbl, ctrl_w - 2 * step_w);
    lv_obj_set_pos(sz_lbl, ctrl_x + step_w,
                   y + (fbtn_h - (int32_t)ibr_lv_font_emphasis(sh)->line_height) / 2);

    lv_obj_t *bp = ibr_lv_make_pill_btn(sh, sheet, "A+", ctrl_x + ctrl_w - step_w, y,
                                        step_w, fbtn_h, false, on_font_step_cb, sh);
    lv_obj_set_user_data(bp, (void *)(uintptr_t)2u);
    y += fbtn_h + row_gap;

    /* Rows 2-4: Line gap, Para gap, Margin */
    build_four_preset_row(sh, sheet, "行距", kSpacingLabels, prefs->line_gap_preset, 1u,
                          pad, label_w, ctrl_x, ctrl_w, y, btn_h);
    y += btn_h + row_gap;

    build_four_preset_row(sh, sheet, "段距", kParaLabels, prefs->para_gap_preset, 2u,
                          pad, label_w, ctrl_x, ctrl_w, y, btn_h);
    y += btn_h + row_gap;

    build_four_preset_row(sh, sheet, "边距", kMarginLabels, prefs->margin_preset, 3u,
                          pad, label_w, ctrl_x, ctrl_w, y, btn_h);
    y += btn_h + ibr_lv_sy(sh, 18);

    ibr_lv_make_divider(sh, sheet, pad, y, cw);
    y += 1;

    if (has_picker) {
        const char *fsummary = NULL;
        if (sh->get_font_summary != NULL) {
            fsummary = sh->get_font_summary(sh->host_ctx, sh->fmt_b, sizeof(sh->fmt_b));
        }
        (void)ibr_lv_make_row_btn(sh, sheet, "选择字体", fsummary, 0, y,
                                  inner_w, pick_h, true, false, true,
                                  on_open_font_picker_cb, sh);
        y += pick_h;
    }

    (void)ibr_lv_make_row_btn(sh, sheet, "更多排版与显示", NULL, 0, y,
                              inner_w, more_h, true, false, false,
                              on_reader_open_typo_more_cb, sh);
}

static void build_reader_typo_more_sheet(ibr_lvgl_shell_t *sh, lv_obj_t *chrome) {
    ibr_reader_prefs_t *prefs = &sh->scratch_prefs;
    ibr_core_get_reader_prefs(sh->core, prefs);

    int32_t row_h  = ibr_lv_sy(sh, 84);
    int32_t body_h = 6 * row_h;
    int32_t inner_w = 0;
    int32_t y       = 0;
    lv_obj_t *sheet = create_reader_sheet_frame(sh, chrome, body_h, "更多排版与显示",
                                                NULL, true, &inner_w, &y);

    bool img_on = (prefs->image_mode != (uint8_t)RD_IMAGE_HIDDEN);
    static const char *const kLabels[6] = {
        "首行缩进",
        "两端对齐",
        "显示插图",
        "字体抗锯齿",
        "沉浸阅读（隐藏页脚）",
        "下一章预载"
    };
    const bool states[6] = {
        prefs->indent_enabled,
        prefs->justify_enabled,
        img_on,
        prefs->antialias,
        !prefs->show_footer,
        prefs->prefetch_next
    };

    for (uint8_t i = 0u; i < 6u; i++) {
        lv_obj_t *r = ibr_lv_make_switch_row(sh, sheet, kLabels[i], 0, y, inner_w, row_h,
                                             states[i], (i + 1u < 6u),
                                             on_pref_preset_cb, sh);
        lv_obj_set_user_data(r, (void *)(uintptr_t)((4u << 8) | i));
        y += row_h;
    }
}

static void build_reader_actions_sheet(ibr_lvgl_shell_t *sh, lv_obj_t *chrome,
                                       const ibr_reader_doc_t *rdoc) {
    uint8_t cnt = (rdoc->menu_actions != NULL) ? rdoc->menu_action_count : 0u;
    if (cnt > 8u) cnt = 8u;

    int32_t max_body = (int32_t)sh->disp_h - (int32_t)sh->status_bar_h
                     - ibr_lv_sy(sh, 86) - ibr_lv_sy(sh, 78) - ibr_lv_sy(sh, 104);
    int32_t row_h = ibr_lv_sy(sh, 84);
    if (cnt > 0u && (int32_t)cnt * row_h > max_body) {
        row_h = max_body / (int32_t)cnt;
        if (row_h < ibr_lv_sy(sh, 72)) {
            row_h = ibr_lv_sy(sh, 72);
        }
    }
    int32_t body_h  = (cnt > 0u) ? ((int32_t)cnt * row_h) : ibr_lv_sy(sh, 120);
    int32_t inner_w = 0;
    int32_t y       = 0;
    lv_obj_t *sheet = create_reader_sheet_frame(sh, chrome, body_h, "书籍与离线操作",
                                                NULL, false, &inner_w, &y);

    if (cnt == 0u) {
        lv_obj_t *empty = ibr_lv_make_label(sh, sheet, "暂无可用操作", ibr_lv_font_body(sh),
                                            LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(empty, inner_w);
        lv_obj_set_pos(empty, 0, y + ibr_lv_sy(sh, 40));
        return;
    }

    for (uint8_t i = 0u; i < cnt; i++) {
        lv_obj_t *r = ibr_lv_make_row_btn(sh, sheet, rdoc->menu_actions[i].label, NULL,
                                          0, y, inner_w, row_h, true,
                                          rdoc->menu_actions[i].selected, (i + 1u < cnt),
                                          on_toolbar_action_cb, sh);
        lv_obj_set_user_data(r, (void *)(uintptr_t)rdoc->menu_actions[i].action_id);
        y += row_h;
    }
}

static void build_reader_footnotes_sheet(ibr_lvgl_shell_t *sh, lv_obj_t *chrome) {
    uint16_t got = ibr_core_reader_footnotes(sh->core, sh->scratch_notes, IBR_LVGL_MAX_NOTES);
    uint16_t tot = ibr_core_reader_footnotes(sh->core, NULL, 0u);

    ibr_lv_sb_t hb;
    ibr_lv_sb_init(&hb, sh->fmt_a, sizeof(sh->fmt_a));
    ibr_lv_sb_str(&hb, "本页脚注 (");
    ibr_lv_sb_u32(&hb, tot);
    ibr_lv_sb_ch(&hb, ')');

    int32_t pad     = ibr_lv_sx(sh, 24);
    int32_t btn_h   = ibr_lv_sy(sh, 80);
    int32_t body_h  = ibr_lv_sy(sh, 380);
    int32_t inner_w = 0;
    int32_t y       = 0;
    lv_obj_t *sheet = create_reader_sheet_frame(sh, chrome, body_h, sh->fmt_a,
                                                NULL, true, &inner_w, &y);
    int32_t cw = inner_w - 2 * pad;

    if (got == 0u) {
        lv_obj_t *empty = ibr_lv_make_label(sh, sheet, "本页无脚注", ibr_lv_font_body(sh),
                                            LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(empty, cw);
        lv_obj_set_pos(empty, pad, y + ibr_lv_sy(sh, 80));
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
    lv_obj_set_width(nl, cw);
    lv_obj_set_pos(nl, pad, y + ibr_lv_sy(sh, 20));
    lv_obj_set_style_text_line_space(nl, ibr_lv_sy(sh, 10), 0);

    if (got > 1u) {
        int32_t by = y + body_h - btn_h - ibr_lv_sy(sh, 20);
        int32_t bw = (cw * 36) / 100;
        if (sh->fn_index > 0u) {
            lv_obj_t *pb = ibr_lv_make_pill_btn(sh, sheet, "上一条", pad, by,
                                                bw, btn_h, false, on_fn_step_cb, sh);
            lv_obj_set_user_data(pb, (void *)(uintptr_t)(sh->fn_index - 1u));
        }
        if (sh->fn_index + 1u < got) {
            lv_obj_t *nb2 = ibr_lv_make_pill_btn(sh, sheet, "下一条", pad + cw - bw, by,
                                                 bw, btn_h, false, on_fn_step_cb, sh);
            lv_obj_set_user_data(nb2, (void *)(uintptr_t)(sh->fn_index + 1u));
        }
        ibr_lv_sb_t csb;
        ibr_lv_sb_init(&csb, sh->fmt_c, sizeof(sh->fmt_c));
        ibr_lv_sb_u32(&csb, (uint32_t)sh->fn_index + 1u);
        ibr_lv_sb_str(&csb, " / ");
        ibr_lv_sb_u32(&csb, got);
        lv_obj_t *cl = ibr_lv_make_label(sh, sheet, sh->fmt_c, ibr_lv_font_body(sh),
                                         LV_TEXT_ALIGN_CENTER, false);
        lv_obj_set_width(cl, cw - 2 * bw);
        lv_obj_set_pos(cl, pad + bw,
                       by + (btn_h - (int32_t)ibr_lv_font_body(sh)->line_height) / 2);
    }
}

void ibr_lv_render_reader_view(ibr_lvgl_shell_t *sh, bool re_raster) {
    const ibr_view_desc_t  *view = ibr_core_current_view(sh->core);
    const ibr_reader_doc_t *rdoc = &view->reader;

    ibr_core_get_reader_prefs(sh->core, &sh->scratch_prefs);
    bool show_footer  = sh->scratch_prefs.show_footer;
    bool antialias    = sh->scratch_prefs.antialias;
    bool overlay_open = (sh->overlay != IBR_LV_OVERLAY_NONE);

    uint16_t reserve = show_footer ? (uint16_t)ibr_lv_sy(sh, 50) : 0u;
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

    /* Centered loading notice with large thumb-friendly back button */
    if (sh->scratch_pinfo.missing_chapter && !overlay_open) {
        int32_t card_w = (int32_t)sh->disp_w - 2 * ibr_lv_sx(sh, 44);
        int32_t card_h = ibr_lv_sy(sh, 260);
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
        lv_obj_set_width(ml, card_w - ibr_lv_sx(sh, 40));
        lv_obj_set_pos(ml, ibr_lv_sx(sh, 20), ibr_lv_sy(sh, 48));

        int32_t bw = ibr_lv_sx(sh, 320);
        int32_t bh = ibr_lv_sy(sh, 84);
        (void)ibr_lv_make_pill_btn(sh, card, "返回目录", (card_w - bw) / 2,
                                   card_h - bh - ibr_lv_sy(sh, 32), bw, bh,
                                   false, on_reader_toc_cb, sh);
    }

    if (sh->overlay == IBR_LV_OVERLAY_NONE) {
        if (show_footer) {
            build_reader_footer(sh, sh->reader_chrome, &sh->scratch_pinfo, fn_count);
        }
        ibr_core_schedule_prerender(sh->core);
    } else {
        build_reader_top_bar(sh, sh->reader_chrome, rdoc);
        if (sh->overlay == IBR_LV_OVERLAY_PROGRESS) {
            build_reader_progress_sheet(sh, sh->reader_chrome, &sh->scratch_pinfo, fn_count);
        } else if (sh->overlay == IBR_LV_OVERLAY_TYPO) {
            build_reader_typo_sheet(sh, sh->reader_chrome);
        } else if (sh->overlay == IBR_LV_OVERLAY_TYPO_MORE) {
            build_reader_typo_more_sheet(sh, sh->reader_chrome);
        } else if (sh->overlay == IBR_LV_OVERLAY_ACTIONS) {
            build_reader_actions_sheet(sh, sh->reader_chrome, rdoc);
        } else if (sh->overlay == IBR_LV_OVERLAY_FOOTNOTES) {
            build_reader_footnotes_sheet(sh, sh->reader_chrome);
        }
    }
}
