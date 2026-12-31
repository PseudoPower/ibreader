#include "ibr_lvgl_internal.h"

void ibr_lvgl_cfg_default(ibr_lvgl_cfg_t *out_cfg) {
    if (out_cfg == NULL) {
        return;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->show_own_header = true;
}

static void update_chrome_visibility(ibr_lvgl_shell_t *sh, bool fullscreen_reader,
                                     bool show_status_bar) {
    if (!sh->chrome_initialized
        || sh->last_fullscreen != fullscreen_reader
        || sh->last_status_bar != show_status_bar) {
        sh->chrome_initialized = true;
        sh->last_fullscreen    = fullscreen_reader;
        sh->last_status_bar    = show_status_bar;
        if (sh->on_chrome_visibility != NULL) {
            sh->on_chrome_visibility(sh->host_ctx, fullscreen_reader, show_status_bar);
        }
    }

    if (fullscreen_reader) {
        lv_obj_add_flag(sh->body_root, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(sh->reader_root, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(sh->reader_root, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(sh->body_root, LV_OBJ_FLAG_HIDDEN);
    }
}

void ibr_lv_request_sync(ibr_lvgl_shell_t *sh, bool full_clean) {
    if (sh == NULL) {
        return;
    }
    ibr_core_mark_redraw(sh->core, full_clean);
    (void)ibr_lvgl_shell_sync(sh, true);
}

ikb_err_t ibr_lvgl_shell_create(ibr_lvgl_shell_t **out_shell, const ibr_lvgl_cfg_t *cfg) {
    if (out_shell == NULL || cfg == NULL || cfg->core == NULL || cfg->parent == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_shell = NULL;

    const ibr_pal_t *pal = ibr_core_pal(cfg->core);
    if (pal == NULL || pal->fast_alloc.alloc == NULL || pal->fast_alloc.free == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    ibr_lvgl_shell_t *sh = (ibr_lvgl_shell_t *)pal->fast_alloc.alloc(
        pal->fast_alloc.ctx, sizeof(*sh));
    if (sh == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(sh, 0, sizeof(*sh));
    sh->core                 = cfg->core;
    sh->owns_core            = cfg->owns_core;
    sh->pal                  = *pal;
    sh->parent               = cfg->parent;
    sh->reader_parent        = (cfg->reader_parent != NULL) ? cfg->reader_parent : cfg->parent;
    sh->disp_w               = (cfg->disp_w > 0u) ? cfg->disp_w
                             : (uint16_t)lv_display_get_horizontal_resolution(NULL);
    sh->disp_h               = (cfg->disp_h > 0u) ? cfg->disp_h
                             : (uint16_t)lv_display_get_vertical_resolution(NULL);
    sh->status_bar_h         = cfg->status_bar_h;
    sh->show_own_header      = cfg->show_own_header;
    sh->theme                = cfg->theme;
    sh->on_chrome_visibility = cfg->on_chrome_visibility;
    sh->on_request_refresh   = cfg->on_request_refresh;
    sh->on_set_content_role  = cfg->on_set_content_role;
    sh->on_exit_requested    = cfg->on_exit_requested;
    sh->on_open_font_picker  = cfg->on_open_font_picker;
    sh->get_font_summary     = cfg->get_font_summary;
    sh->on_reader_tap        = cfg->on_reader_tap;
    sh->on_attach_haptic     = cfg->on_attach_haptic;
    sh->host_ctx             = cfg->host_ctx;
    sh->page_dirty           = true;

    lv_obj_update_layout(sh->parent);
    int32_t pw = lv_obj_get_content_width(sh->parent);
    int32_t ph = lv_obj_get_content_height(sh->parent);
    if (pw <= 0) pw = (int32_t)sh->disp_w;
    if (ph <= 0) ph = (int32_t)sh->disp_h;

    sh->body_root = ibr_lv_make_box(sh->parent, 0, 0, pw, ph);
    lv_obj_set_style_bg_color(sh->body_root, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(sh->body_root, LV_OPA_COVER, 0);

    sh->reader_root = ibr_lv_make_box(sh->reader_parent, 0, 0,
                                      (int32_t)sh->disp_w, (int32_t)sh->disp_h);
    lv_obj_set_style_bg_color(sh->reader_root, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_opa(sh->reader_root, LV_OPA_COVER, 0);
    lv_obj_add_flag(sh->reader_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(sh->reader_root, LV_OBJ_FLAG_HIDDEN);

    sh->page_img = lv_image_create(sh->reader_root);
    lv_obj_set_pos(sh->page_img, 0, 0);
    lv_obj_set_size(sh->page_img, (int32_t)sh->disp_w, (int32_t)sh->disp_h);
    lv_obj_clear_flag(sh->page_img, LV_OBJ_FLAG_CLICKABLE);

    sh->reader_chrome = ibr_lv_make_box(sh->reader_root, 0, 0,
                                        (int32_t)sh->disp_w, (int32_t)sh->disp_h);
    lv_obj_set_style_bg_opa(sh->reader_chrome, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(sh->reader_chrome, LV_OBJ_FLAG_CLICKABLE);

    /* Pre-configure reader viewport before the first book opens so rd_session_open()
     * lays out the chapter once with the exact fullscreen + footer reserve geometry. */
    ibr_core_get_reader_prefs(sh->core, &sh->scratch_prefs);
    uint16_t init_reserve = sh->scratch_prefs.show_footer ? (uint16_t)ibr_lv_sy(sh, 50) : 0u;
    (void)ibr_core_set_reader_viewport(sh->core, sh->disp_w, sh->disp_h, init_reserve);

    *out_shell = sh;
    return IKB_OK;
}

void ibr_lvgl_shell_destroy(ibr_lvgl_shell_t *sh) {
    if (sh == NULL) {
        return;
    }
    ibr_core_quiesce_prerender(sh->core);

    if (sh->reader_root != NULL && lv_obj_is_valid(sh->reader_root)) {
        lv_obj_delete(sh->reader_root);
    }
    if (sh->body_root != NULL && lv_obj_is_valid(sh->body_root)) {
        lv_obj_delete(sh->body_root);
    }
    sh->reader_root   = NULL;
    sh->reader_chrome = NULL;
    sh->page_img      = NULL;
    sh->body_root     = NULL;

    ibr_lv_img_buf_free(sh, &sh->page_l8);
    ibr_lv_img_buf_free(sh, &sh->page_i1);
    ibr_lv_img_buf_free(sh, &sh->qr_img);
    for (uint32_t i = 0u; i < IBR_LVGL_MAX_COVERS; i++) {
        ibr_lv_img_buf_free(sh, &sh->cover_imgs[i]);
    }

    ibr_pal_t pal = sh->pal;
    if (sh->owns_core && sh->core != NULL) {
        ibr_core_destroy(sh->core);
    }
    sh->core = NULL;
    if (pal.fast_alloc.free != NULL) {
        pal.fast_alloc.free(pal.fast_alloc.ctx, sh);
    }
}

ikb_err_t ibr_lvgl_shell_sync(ibr_lvgl_shell_t *sh, bool force) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (ibr_core_is_suspended(sh->core)) {
        return IKB_OK;
    }
    if (!force && !ibr_core_needs_redraw(sh->core)) {
        return IKB_OK;
    }

    bool was_reader = ibr_core_in_reader(sh->core);
    ikb_err_t err   = ibr_core_sync_view(sh->core);
    if (err != IKB_OK) {
        return err;
    }

    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    bool now_reader = (view != NULL && view->kind == IBR_VIEW_READER
                       && ibr_core_in_reader(sh->core));

    if (!now_reader) {
        sh->overlay = IBR_LV_OVERLAY_NONE;
    }
    if (view == NULL || view->kind != IBR_VIEW_LIST) {
        sh->list_menu_open = false;
    }
    if (now_reader && !was_reader) {
        sh->page_dirty = true;
    }

    bool show_status = (!now_reader) || (sh->overlay != IBR_LV_OVERLAY_NONE);
    update_chrome_visibility(sh, now_reader, show_status);

    /* Ensure body_root tracks any parent resize before layout */
    if (!now_reader) {
        lv_obj_update_layout(sh->parent);
        int32_t pw = lv_obj_get_content_width(sh->parent);
        int32_t ph = lv_obj_get_content_height(sh->parent);
        if (pw > 0 && ph > 0) {
            lv_obj_set_size(sh->body_root, pw, ph);
        }
    }

    if (now_reader) {
        bool re_raster = sh->page_dirty || ibr_core_needs_redraw(sh->core);
        ibr_lv_render_reader_view(sh, re_raster);
    } else if (view != NULL && view->kind == IBR_VIEW_MODAL) {
        ibr_lv_render_modal_view(sh);
        if (sh->on_request_refresh != NULL) {
            ibr_waveform_t w = ibr_core_select_waveform(sh->core,
                                                        view->modal.center_image != NULL);
            sh->on_request_refresh(sh->host_ctx, w);
        }
    } else {
        ibr_lv_render_list_view(sh);
        if (sh->on_request_refresh != NULL) {
            bool covers = (view != NULL && view->list.with_covers);
            ibr_waveform_t w = ibr_core_select_waveform(sh->core, covers);
            sh->on_request_refresh(sh->host_ctx, w);
        }
    }

    ibr_core_clear_redraw(sh->core);
    return IKB_OK;
}

ikb_err_t ibr_lvgl_shell_poll(ibr_lvgl_shell_t *sh) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    /* Periodic UI-thread poll: never stall LVGL behind the pre-render batch. */
    bool deferred = false;
    ikb_err_t err = ibr_core_poll_providers_deferrable(sh->core, &deferred);
    if (err != IKB_OK) {
        return err;
    }
    if (ibr_core_needs_redraw(sh->core)) {
        sh->page_dirty = true;
        return ibr_lvgl_shell_sync(sh, false);
    }
    return IKB_OK;
}

bool ibr_lvgl_shell_handle_back(ibr_lvgl_shell_t *sh) {
    if (sh == NULL || ibr_core_is_suspended(sh->core)) {
        return false;
    }
    if (sh->list_menu_open) {
        sh->list_menu_open = false;
        ibr_lv_request_sync(sh, false);
        return true;
    }
    if (sh->overlay == IBR_LV_OVERLAY_TYPO_MORE) {
        sh->overlay = IBR_LV_OVERLAY_TYPO;
        ibr_lv_request_sync(sh, false);
        return true;
    }
    if (sh->overlay == IBR_LV_OVERLAY_FOOTNOTES) {
        sh->overlay = IBR_LV_OVERLAY_PROGRESS;
        ibr_lv_request_sync(sh, false);
        return true;
    }
    if (sh->overlay != IBR_LV_OVERLAY_NONE) {
        sh->overlay = IBR_LV_OVERLAY_NONE;
        ibr_lv_request_sync(sh, false);
        return true;
    }
    if (ibr_core_go_back(sh->core)) {
        sh->page_dirty = true;
        ibr_lv_request_sync(sh, true);
        return true;
    }
    return false;
}

bool ibr_lvgl_shell_handle_key(ibr_lvgl_shell_t *sh, ibr_key_t key) {
    if (sh == NULL || ibr_core_is_suspended(sh->core)) {
        return false;
    }
    if (key == IBR_KEY_BACK) {
        return ibr_lvgl_shell_handle_back(sh);
    }

    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    if (ibr_core_in_reader(sh->core)) {
        if (key == IBR_KEY_MENU) {
            ibr_lvgl_shell_toggle_menu(sh);
            return true;
        }
        if (sh->overlay == IBR_LV_OVERLAY_FOOTNOTES) {
            uint16_t tot = ibr_core_reader_footnotes(sh->core, NULL, 0u);
            if (key == IBR_KEY_NEXT && sh->fn_index + 1u < tot) {
                sh->fn_index++;
                ibr_lv_request_sync(sh, false);
            } else if (key == IBR_KEY_PREV && sh->fn_index > 0u) {
                sh->fn_index--;
                ibr_lv_request_sync(sh, false);
            }
            return true;
        }
        if (sh->overlay != IBR_LV_OVERLAY_NONE) {
            return true;
        }
        if (key == IBR_KEY_NEXT) {
            if (ibr_core_reader_next_page(sh->core) == IKB_OK) {
                sh->page_dirty = true;
                ibr_lv_request_sync(sh, false);
            }
            return true;
        }
        if (key == IBR_KEY_PREV) {
            if (ibr_core_reader_prev_page(sh->core) == IKB_OK) {
                sh->page_dirty = true;
                ibr_lv_request_sync(sh, false);
            }
            return true;
        }
        return false;
    }

    if (view != NULL && view->kind == IBR_VIEW_LIST) {
        uint32_t page = ibr_core_list_page(sh->core);
        if (key == IBR_KEY_NEXT && ibr_core_list_set_page(sh->core, page + 1u)) {
            ibr_lv_request_sync(sh, false);
            return true;
        }
        if (key == IBR_KEY_PREV && page > 0u && ibr_core_list_set_page(sh->core, page - 1u)) {
            ibr_lv_request_sync(sh, false);
            return true;
        }
    }
    return false;
}

void ibr_lvgl_shell_toggle_menu(ibr_lvgl_shell_t *sh) {
    if (sh == NULL || !ibr_core_in_reader(sh->core)) {
        return;
    }
    sh->overlay = (sh->overlay == IBR_LV_OVERLAY_NONE)
                ? IBR_LV_OVERLAY_PROGRESS
                : IBR_LV_OVERLAY_NONE;
    ibr_lv_request_sync(sh, false);
}

void ibr_lvgl_shell_close_overlays(ibr_lvgl_shell_t *sh) {
    if (sh == NULL) {
        return;
    }
    if (sh->overlay == IBR_LV_OVERLAY_NONE && !sh->list_menu_open) {
        return;
    }
    sh->overlay        = IBR_LV_OVERLAY_NONE;
    sh->list_menu_open = false;
    ibr_lv_request_sync(sh, false);
}

void ibr_lvgl_shell_set_theme(ibr_lvgl_shell_t *sh, const ibr_lvgl_theme_t *theme) {
    if (sh == NULL || theme == NULL) {
        return;
    }
    sh->theme      = *theme;
    sh->page_dirty = true;
    lv_obj_set_style_bg_color(sh->body_root, ibr_lv_bg(sh), 0);
    lv_obj_set_style_bg_color(sh->reader_root, ibr_lv_bg(sh), 0);
    ibr_lv_request_sync(sh, true);
}

void ibr_lvgl_shell_suspend(ibr_lvgl_shell_t *sh) {
    if (sh != NULL) {
        ibr_core_suspend(sh->core);
    }
}

ikb_err_t ibr_lvgl_shell_resume(ibr_lvgl_shell_t *sh) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ikb_err_t err = ibr_core_resume(sh->core);
    if (err != IKB_OK) {
        return err;
    }
    sh->page_dirty = true;
    return ibr_lvgl_shell_sync(sh, true);
}

ibr_core_t *ibr_lvgl_shell_core(const ibr_lvgl_shell_t *sh) {
    return (sh != NULL) ? sh->core : NULL;
}

bool ibr_lvgl_shell_is_menu_open(const ibr_lvgl_shell_t *sh) {
    return (sh != NULL) && (sh->overlay != IBR_LV_OVERLAY_NONE
                            && sh->overlay != IBR_LV_OVERLAY_FOOTNOTES);
}

bool ibr_lvgl_shell_is_footnotes_open(const ibr_lvgl_shell_t *sh) {
    return (sh != NULL) && (sh->overlay == IBR_LV_OVERLAY_FOOTNOTES);
}
