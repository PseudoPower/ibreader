#include "ibr_ui_internal.h"

static void *shell_fast_alloc(const ibr_pal_t *pal, size_t sz) {
    if (pal != NULL && pal->fast_alloc.alloc != NULL) {
        return pal->fast_alloc.alloc(pal->fast_alloc.ctx, sz);
    }
    return NULL;
}

static void shell_fast_free(const ibr_pal_t *pal, void *ptr) {
    if (ptr != NULL && pal != NULL && pal->fast_alloc.free != NULL) {
        pal->fast_alloc.free(pal->fast_alloc.ctx, ptr);
    }
}

static void shell_prime_logical_toolbar(ibr_shell_t *sh) {
    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    if (view == NULL || view->kind != IBR_VIEW_LIST) {
        sh->hit_toolbar_count = 0u;
        return;
    }
    const ibr_list_view_t *lv = &view->list;
    uint8_t base_cnt = (lv->toolbar_actions != NULL) ? lv->toolbar_count : 0u;
    uint8_t total    = base_cnt + ((ibr_core_provider_count(sh->core) > 1u) ? 1u : 0u);
    if (total > IBR_MAX_TOOLBAR_BTNS) {
        total = IBR_MAX_TOOLBAR_BTNS;
    }
    sh->hit_toolbar_count = total;
    for (uint8_t i = 0u; i < total; i++) {
        memset(&sh->hit_toolbar[i], 0, sizeof(sh->hit_toolbar[i]));
        sh->hit_toolbar_act[i] = (i < base_cnt)
                               ? lv->toolbar_actions[i].action_id
                               : IBR_SYNTH_SWITCH_ACT_ID;
    }
}

static ikb_err_t shell_sync_view(ibr_shell_t *sh) {
    bool was_reader = ibr_core_in_reader(sh->core);
    ikb_err_t err = ibr_core_sync_view(sh->core);
    if (err != IKB_OK) {
        return err;
    }
    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    if (was_reader && !ibr_core_in_reader(sh->core)) {
        sh->sheet_mode = IBR_SHEET_CLOSED;
    }
    if (view != NULL && view->kind != IBR_VIEW_LIST) {
        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
    } else if (ibr_core_list_changed_since_sync(sh->core)) {
        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
        shell_prime_logical_toolbar(sh);
    }
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * SW-Wireframe Rendering & Present
 * ------------------------------------------------------------------------- */
ikb_err_t ibr_shell_force_present(ibr_shell_t *sh) {
    if (sh == NULL || ibr_core_is_suspended(sh->core)) {
        return IKB_ERR_INVALID_ARG;
    }
    ibr_core_quiesce_prerender(sh->core);

    ikb_err_t err = shell_sync_view(sh);
    if (err != IKB_OK) {
        return err;
    }

    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    const rd_fb_t *fb = ibr_core_work_fb(sh->core);
    ibr_waveform_t wave = IBR_WAVE_FAST_MONO;

    if (view->kind == IBR_VIEW_READER && ibr_core_in_reader(sh->core)) {
        bool overlay = (sh->sheet_mode != IBR_SHEET_CLOSED);
        err = ibr_core_render_reader_page(sh->core, overlay, &fb,
                                          &sh->scratch_pinfo, &wave);
        if (err != IKB_OK) {
            return err;
        }
        ibr_ui_render_reader_chrome(sh);
        if (overlay) {
            ibr_ui_render_sheet_overlay(sh);
        }
    } else if (view->kind == IBR_VIEW_MODAL) {
        ibr_ui_render_modal_view(sh);
        wave = ibr_core_select_waveform(sh->core, view->modal.center_image != NULL);
    } else {
        ibr_ui_render_list_view(sh);
        wave = ibr_core_select_waveform(sh->core, view->list.with_covers);
    }

    ibr_core_clear_redraw(sh->core);
    if (sh->pal.display.present != NULL) {
        err = sh->pal.display.present(sh->pal.display.ctx, fb, wave);
        if (err != IKB_OK) {
            return err;
        }
    }

    if (ibr_core_in_reader(sh->core) && sh->sheet_mode == IBR_SHEET_CLOSED) {
        ibr_core_schedule_prerender(sh->core);
    }
    return IKB_OK;
}

ikb_err_t ibr_shell_present_if_needed(ibr_shell_t *sh) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (ibr_core_is_suspended(sh->core) || !ibr_core_needs_redraw(sh->core)) {
        return IKB_OK;
    }
    return ibr_shell_force_present(sh);
}

/* -------------------------------------------------------------------------
 * Input Dispatch (SW 5-View Wireframe + 9-Grid Touch + Hardware Keys)
 * ------------------------------------------------------------------------- */
static void execute_sheet_item(ibr_shell_t *sh, uint8_t idx) {
    ibr_ui_populate_sheet_items(sh);
    if (idx >= sh->sheet_count) {
        return;
    }
    uint8_t kind = sh->sheet_kinds[idx];
    uint16_t cur_px = ibr_core_get_font_size(sh->core);
    if (kind == (uint8_t)IBR_SITEM_FONT_DEC) {
        uint16_t next_px = (cur_px > IBR_SHELL_MIN_FONT_PX + IBR_SHELL_FONT_STEP_PX)
                         ? (uint16_t)(cur_px - IBR_SHELL_FONT_STEP_PX)
                         : (uint16_t)IBR_SHELL_MIN_FONT_PX;
        (void)ibr_core_set_font_size(sh->core, next_px);
    } else if (kind == (uint8_t)IBR_SITEM_FONT_INC) {
        uint16_t next_px = (cur_px + IBR_SHELL_FONT_STEP_PX <= IBR_SHELL_MAX_FONT_PX)
                         ? (uint16_t)(cur_px + IBR_SHELL_FONT_STEP_PX)
                         : (uint16_t)IBR_SHELL_MAX_FONT_PX;
        (void)ibr_core_set_font_size(sh->core, next_px);
    } else if (kind == (uint8_t)IBR_SITEM_IMG_MODE) {
        uint8_t next_m = (uint8_t)((ibr_core_get_image_mode(sh->core) + 1u) & 3u);
        (void)ibr_core_set_image_mode(sh->core, next_m);
    } else if (kind == (uint8_t)IBR_SITEM_FOOTNOTES) {
        sh->sheet_mode = IBR_SHEET_FOOTNOTES;
        sh->fn_scroll  = 0u;
        ibr_core_mark_redraw(sh->core, false);
    } else if (kind == (uint8_t)IBR_SITEM_PROVIDER) {
        uint32_t act_id = sh->sheet_act_ids[idx];
        sh->sheet_mode  = IBR_SHEET_CLOSED;
        (void)ibr_core_trigger_action(sh->core, act_id);
    } else if (kind == (uint8_t)IBR_SITEM_EXIT_BOOK) {
        sh->sheet_mode = IBR_SHEET_CLOSED;
        (void)ibr_core_reader_exit(sh->core);
    } else {
        sh->sheet_mode = IBR_SHEET_CLOSED;
        ibr_core_mark_redraw(sh->core, false);
    }
}

static void handle_reader_key(ibr_shell_t *sh, ibr_key_t key) {
    if (sh->sheet_mode == IBR_SHEET_FOOTNOTES) {
        uint16_t tot = ibr_core_reader_footnotes(sh->core, NULL, 0u);
        if (key == IBR_KEY_NEXT && sh->fn_scroll + 1u < tot) {
            sh->fn_scroll++;
            ibr_core_mark_redraw(sh->core, false);
        } else if (key == IBR_KEY_PREV && sh->fn_scroll > 0u) {
            sh->fn_scroll--;
            ibr_core_mark_redraw(sh->core, false);
        } else if (key == IBR_KEY_BACK || key == IBR_KEY_MENU || key == IBR_KEY_SELECT) {
            sh->sheet_mode = IBR_SHEET_MAIN;
            ibr_core_mark_redraw(sh->core, false);
        }
        return;
    }

    if (sh->sheet_mode == IBR_SHEET_MAIN) {
        ibr_ui_populate_sheet_items(sh);
        if (key == IBR_KEY_NEXT) {
            sh->sheet_focus = (uint8_t)((sh->sheet_focus + 1u) % sh->sheet_count);
            ibr_core_mark_redraw(sh->core, false);
        } else if (key == IBR_KEY_PREV) {
            sh->sheet_focus = (uint8_t)((sh->sheet_focus + sh->sheet_count - 1u) % sh->sheet_count);
            ibr_core_mark_redraw(sh->core, false);
        } else if (key == IBR_KEY_SELECT) {
            execute_sheet_item(sh, sh->sheet_focus);
        } else if (key == IBR_KEY_BACK || key == IBR_KEY_MENU) {
            sh->sheet_mode = IBR_SHEET_CLOSED;
            ibr_core_mark_redraw(sh->core, false);
        }
        return;
    }

    if (key == IBR_KEY_NEXT) {
        (void)ibr_core_reader_next_page(sh->core);
    } else if (key == IBR_KEY_PREV) {
        (void)ibr_core_reader_prev_page(sh->core);
    } else if (key == IBR_KEY_MENU || key == IBR_KEY_SELECT) {
        sh->sheet_mode  = IBR_SHEET_MAIN;
        sh->sheet_focus = 0u;
        ibr_core_mark_redraw(sh->core, false);
    } else if (key == IBR_KEY_BACK) {
        sh->sheet_mode = IBR_SHEET_CLOSED;
        (void)ibr_core_reader_exit(sh->core);
    } else if (key == IBR_KEY_HOME && ibr_core_provider_count(sh->core) > 1u) {
        uint32_t next = (ibr_core_active_provider_index(sh->core) + 1u)
                      % ibr_core_provider_count(sh->core);
        (void)ibr_shell_switch_provider(sh, next);
    }
}

static void handle_reader_tap(ibr_shell_t *sh, int16_t x, int16_t y) {
    if (sh->sheet_mode == IBR_SHEET_FOOTNOTES) {
        sh->sheet_mode = ibr_rect_contains(&sh->hit_sheet_card, x, y)
                       ? IBR_SHEET_MAIN : IBR_SHEET_CLOSED;
        ibr_core_mark_redraw(sh->core, false);
        return;
    }
    if (sh->sheet_mode == IBR_SHEET_MAIN) {
        if (!ibr_rect_contains(&sh->hit_sheet_card, x, y)) {
            sh->sheet_mode = IBR_SHEET_CLOSED;
            ibr_core_mark_redraw(sh->core, false);
            return;
        }
        for (uint8_t i = 0u; i < sh->sheet_count; i++) {
            if (ibr_rect_contains(&sh->hit_sheet_rows[i], x, y)) {
                sh->sheet_focus = i;
                execute_sheet_item(sh, i);
                return;
            }
        }
        return;
    }

    const ibr_display_caps_t *caps = ibr_core_display_caps(sh->core);
    int32_t w   = (int32_t)caps->width;
    int32_t h   = (int32_t)caps->height;
    int32_t col = ((int32_t)x * 3) / (w > 0 ? w : 1);
    int32_t row = ((int32_t)y * 3) / (h > 0 ? h : 1);
    if (col == 1 && row == 1) {
        handle_reader_key(sh, IBR_KEY_MENU);
    } else if (col <= 0 || (col == 1 && row <= 0)) {
        handle_reader_key(sh, IBR_KEY_PREV);
    } else {
        handle_reader_key(sh, IBR_KEY_NEXT);
    }
}

static void trigger_toolbar_action(ibr_shell_t *sh, uint32_t act_id) {
    if (act_id == IBR_SYNTH_SWITCH_ACT_ID) {
        uint32_t cnt = ibr_core_provider_count(sh->core);
        if (cnt > 1u) {
            uint32_t next = (ibr_core_active_provider_index(sh->core) + 1u) % cnt;
            (void)ibr_shell_switch_provider(sh, next);
        }
        return;
    }
    (void)ibr_core_trigger_action(sh->core, act_id);
}

static void handle_list_key(ibr_shell_t *sh, ibr_key_t key, bool *out_quit) {
    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    uint32_t count = view->list.item_count;
    uint8_t tb_cnt = sh->hit_toolbar_count;

    if (tb_cnt == 0u) {
        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
    } else if (sh->list_toolbar_focus >= tb_cnt) {
        sh->list_toolbar_focus = (uint8_t)(tb_cnt - 1u);
    }

    if (key == IBR_KEY_HOME && ibr_core_provider_count(sh->core) > 1u) {
        uint32_t next = (ibr_core_active_provider_index(sh->core) + 1u)
                      % ibr_core_provider_count(sh->core);
        (void)ibr_shell_switch_provider(sh, next);
        return;
    }
    if (key == IBR_KEY_MENU && tb_cnt > 0u) {
        sh->list_focus_toolbar = !sh->list_focus_toolbar;
        ibr_core_mark_redraw(sh->core, false);
        return;
    }
    if (key == IBR_KEY_BACK) {
        if (sh->list_focus_toolbar && count > 0u) {
            sh->list_focus_toolbar = false;
            ibr_core_mark_redraw(sh->core, false);
            return;
        }
        if (ibr_core_go_back(sh->core)) {
            return;
        }
        if (out_quit != NULL) {
            *out_quit = false;
        }
        return;
    }

    if (tb_cnt > 0u && (sh->list_focus_toolbar || count == 0u)) {
        sh->list_focus_toolbar = true;
        if (key == IBR_KEY_NEXT) {
            sh->list_toolbar_focus = (uint8_t)((sh->list_toolbar_focus + 1u) % tb_cnt);
            ibr_core_mark_redraw(sh->core, false);
        } else if (key == IBR_KEY_PREV) {
            sh->list_toolbar_focus = (uint8_t)((sh->list_toolbar_focus + tb_cnt - 1u) % tb_cnt);
            ibr_core_mark_redraw(sh->core, false);
        } else if (key == IBR_KEY_SELECT && sh->list_toolbar_focus < tb_cnt) {
            trigger_toolbar_action(sh, sh->hit_toolbar_act[sh->list_toolbar_focus]);
        }
        return;
    }

    if (count == 0u) {
        return;
    }
    uint32_t sel = ibr_core_list_selected(sh->core);
    if (key == IBR_KEY_NEXT) {
        if (sel + 1u < count) {
            ibr_core_list_set_selected(sh->core, sel + 1u);
        }
    } else if (key == IBR_KEY_PREV) {
        if (sel > 0u) {
            ibr_core_list_set_selected(sh->core, sel - 1u);
        }
    } else if (key == IBR_KEY_SELECT) {
        (void)ibr_core_select_item(sh->core, sel);
    }
}

static void handle_list_tap(ibr_shell_t *sh, int16_t x, int16_t y) {
    for (uint8_t i = 0u; i < sh->hit_toolbar_count; i++) {
        if (ibr_rect_contains(&sh->hit_toolbar[i], x, y)) {
            sh->list_focus_toolbar = true;
            sh->list_toolbar_focus = i;
            trigger_toolbar_action(sh, sh->hit_toolbar_act[i]);
            return;
        }
    }

    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    uint32_t per_page = ibr_core_list_per_page(sh->core);
    uint32_t cur_page = ibr_core_list_page(sh->core);
    uint32_t count    = view->list.item_count;
    for (uint8_t r = 0u; r < sh->hit_row_count; r++) {
        if (ibr_rect_contains(&sh->hit_rows[r], x, y)) {
            uint32_t idx = cur_page * per_page + (uint32_t)r;
            if (idx < count) {
                sh->list_focus_toolbar = false;
                (void)ibr_core_select_item(sh->core, idx);
            }
            return;
        }
    }

    if (ibr_rect_contains(&sh->hit_prev_page, x, y) && cur_page > 0u) {
        (void)ibr_core_list_set_page(sh->core, cur_page - 1u);
    } else if (ibr_rect_contains(&sh->hit_next_page, x, y)) {
        (void)ibr_core_list_set_page(sh->core, cur_page + 1u);
    }
}

static void handle_modal_key(ibr_shell_t *sh, ibr_key_t key) {
    const ibr_modal_view_t *mv = &ibr_core_current_view(sh->core)->modal;
    uint8_t bcnt = (mv->buttons != NULL) ? mv->button_count : 0u;
    if (key == IBR_KEY_HOME && ibr_core_provider_count(sh->core) > 1u) {
        uint32_t next = (ibr_core_active_provider_index(sh->core) + 1u)
                      % ibr_core_provider_count(sh->core);
        (void)ibr_shell_switch_provider(sh, next);
        return;
    }
    if (key == IBR_KEY_BACK) {
        (void)ibr_core_go_back(sh->core);
        return;
    }
    if (bcnt == 0u) {
        return;
    }
    if (key == IBR_KEY_NEXT) {
        sh->modal_btn_focus = (uint8_t)((sh->modal_btn_focus + 1u) % bcnt);
        ibr_core_mark_redraw(sh->core, false);
    } else if (key == IBR_KEY_PREV) {
        sh->modal_btn_focus = (uint8_t)((sh->modal_btn_focus + bcnt - 1u) % bcnt);
        ibr_core_mark_redraw(sh->core, false);
    } else if (key == IBR_KEY_SELECT && sh->modal_btn_focus < bcnt) {
        (void)ibr_core_trigger_action(sh->core, mv->buttons[sh->modal_btn_focus].action_id);
    }
}

static void handle_modal_tap(ibr_shell_t *sh, int16_t x, int16_t y) {
    if (ibr_core_provider_count(sh->core) > 1u
        && ibr_rect_contains(&sh->hit_switch_pill, x, y)) {
        uint32_t next = (ibr_core_active_provider_index(sh->core) + 1u)
                      % ibr_core_provider_count(sh->core);
        (void)ibr_shell_switch_provider(sh, next);
        return;
    }
    const ibr_modal_view_t *mv = &ibr_core_current_view(sh->core)->modal;
    for (uint8_t i = 0u; i < sh->hit_modal_count; i++) {
        if (ibr_rect_contains(&sh->hit_modal_btns[i], x, y)) {
            sh->modal_btn_focus = i;
            if (mv->buttons != NULL) {
                (void)ibr_core_trigger_action(sh->core, mv->buttons[i].action_id);
            }
            return;
        }
    }
}

/* -------------------------------------------------------------------------
 * Public Shell API (100% Backwards-Compatible SW Wireframe Shell)
 * ------------------------------------------------------------------------- */
void ibr_shell_cfg_default(ibr_shell_cfg_t *out_cfg) {
    if (out_cfg == NULL) {
        return;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->default_font_size_px  = 28u;
    out_cfg->full_refresh_interval = 12u;
    out_cfg->enable_prerender      = true;
}

ikb_err_t ibr_shell_create(ibr_shell_t **out_shell, const ibr_shell_cfg_t *cfg) {
    if (out_shell == NULL || cfg == NULL || cfg->pal == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_shell = NULL;

    ibr_core_cfg_t ccfg;
    ibr_core_cfg_default(&ccfg);
    ccfg.pal                   = cfg->pal;
    ccfg.books_dir             = cfg->books_dir;
    ccfg.cache_dir             = cfg->cache_dir;
    ccfg.full_refresh_interval = cfg->full_refresh_interval;
    ccfg.reader_bottom_reserve = 44u;
    ccfg.enable_prerender      = cfg->enable_prerender;
    if (cfg->default_font_size_px >= IBR_SHELL_MIN_FONT_PX
        && cfg->default_font_size_px <= IBR_SHELL_MAX_FONT_PX) {
        ccfg.initial_prefs.font_size_px = cfg->default_font_size_px;
    }

    ibr_shell_t *sh = (ibr_shell_t *)shell_fast_alloc(cfg->pal, sizeof(*sh));
    if (sh == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(sh, 0, sizeof(*sh));
    sh->pal = *cfg->pal;

    ikb_err_t err = ibr_core_create(&sh->core, &ccfg);
    if (err != IKB_OK) {
        shell_fast_free(cfg->pal, sh);
        return err;
    }

    *out_shell = sh;
    return IKB_OK;
}

void ibr_shell_destroy(ibr_shell_t *sh) {
    if (sh == NULL) {
        return;
    }
    ibr_pal_t pal = sh->pal;
    ibr_core_destroy(sh->core);
    sh->core = NULL;
    shell_fast_free(&pal, sh);
}

ikb_err_t ibr_shell_add_provider(ibr_shell_t *sh,
                                 const ibr_provider_t *provider,
                                 void **out_provider_ctx) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    return ibr_core_add_provider(sh->core, provider, out_provider_ctx);
}

ikb_err_t ibr_shell_remove_provider(ibr_shell_t *sh,
                                    const ibr_provider_t *provider) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ikb_err_t err = ibr_core_remove_provider(sh->core, provider);
    if (err == IKB_OK) {
        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
        sh->sheet_mode         = IBR_SHEET_CLOSED;
    }
    return err;
}

ikb_err_t ibr_shell_switch_provider(ibr_shell_t *sh, uint32_t provider_index) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ikb_err_t err = ibr_core_switch_provider(sh->core, provider_index);
    if (err == IKB_OK) {
        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
        sh->modal_last_count   = 0u;
        sh->sheet_mode         = IBR_SHEET_CLOSED;
    }
    return err;
}

uint32_t ibr_shell_provider_count(const ibr_shell_t *sh) {
    return (sh != NULL) ? ibr_core_provider_count(sh->core) : 0u;
}

void *ibr_shell_provider_ctx(const ibr_shell_t *sh, uint32_t provider_index) {
    return (sh != NULL) ? ibr_core_provider_ctx(sh->core, provider_index) : NULL;
}

const ibr_host_t *ibr_shell_host(const ibr_shell_t *sh) {
    return (sh != NULL) ? ibr_core_host(sh->core) : NULL;
}

void ibr_shell_suspend(ibr_shell_t *sh) {
    if (sh != NULL) {
        ibr_core_suspend(sh->core);
    }
}

ikb_err_t ibr_shell_resume(ibr_shell_t *sh) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ikb_err_t err = ibr_core_resume(sh->core);
    if (err != IKB_OK) {
        return err;
    }
    return ibr_shell_present_if_needed(sh);
}

ikb_err_t ibr_shell_poll_providers(ibr_shell_t *sh) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ikb_err_t err = ibr_core_poll_providers(sh->core);
    if (err != IKB_OK) {
        return err;
    }
    return ibr_shell_present_if_needed(sh);
}

ikb_err_t ibr_shell_handle_event(ibr_shell_t *sh, const ibr_event_t *evt,
                                 bool *out_quit) {
    if (out_quit != NULL) {
        *out_quit = false;
    }
    if (sh == NULL || evt == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (evt->type == IBR_EVT_QUIT) {
        if (out_quit != NULL) {
            *out_quit = true;
        }
        return IKB_OK;
    }
    if (evt->type == IBR_EVT_SUSPEND) {
        ibr_shell_suspend(sh);
        return IKB_OK;
    }
    if (evt->type == IBR_EVT_RESUME) {
        return ibr_shell_resume(sh);
    }
    if (ibr_core_is_suspended(sh->core)) {
        return IKB_OK;
    }

    ibr_core_quiesce_prerender(sh->core);

    if (evt->type == IBR_EVT_WAKE) {
        return ibr_shell_poll_providers(sh);
    }

    ikb_err_t err = shell_sync_view(sh);
    if (err != IKB_OK) {
        return err;
    }

    const ibr_view_desc_t *view = ibr_core_current_view(sh->core);
    if (view->kind == IBR_VIEW_READER && ibr_core_in_reader(sh->core)) {
        if (evt->type == IBR_EVT_KEY) {
            handle_reader_key(sh, evt->key);
        } else if (evt->type == IBR_EVT_TAP) {
            handle_reader_tap(sh, evt->x, evt->y);
        }
    } else if (view->kind == IBR_VIEW_MODAL) {
        if (evt->type == IBR_EVT_KEY) {
            handle_modal_key(sh, evt->key);
        } else if (evt->type == IBR_EVT_TAP) {
            handle_modal_tap(sh, evt->x, evt->y);
        }
    } else {
        if (evt->type == IBR_EVT_KEY) {
            handle_list_key(sh, evt->key, out_quit);
        } else if (evt->type == IBR_EVT_TAP) {
            handle_list_tap(sh, evt->x, evt->y);
        }
    }

    return ibr_shell_present_if_needed(sh);
}

ikb_err_t ibr_shell_step(ibr_shell_t *sh, int32_t timeout_ms, bool *out_quit) {
    if (out_quit != NULL) {
        *out_quit = false;
    }
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ikb_err_t err = ibr_shell_present_if_needed(sh);
    if (err != IKB_OK) {
        return err;
    }
    if (sh->pal.input.poll_event == NULL) {
        return IKB_OK;
    }
    ibr_event_t ev;
    memset(&ev, 0, sizeof(ev));
    if (!sh->pal.input.poll_event(sh->pal.input.ctx, timeout_ms, &ev)) {
        return IKB_OK;
    }
    return ibr_shell_handle_event(sh, &ev, out_quit);
}

ikb_err_t ibr_shell_run(ibr_shell_t *sh) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    bool quit = false;
    while (!quit) {
        ikb_err_t err = ibr_shell_step(sh, -1, &quit);
        if (err != IKB_OK) {
            return err;
        }
        if (sh->pal.input.poll_event == NULL) {
            break;
        }
    }
    return IKB_OK;
}

ikb_err_t ibr_shell_set_font_size(ibr_shell_t *sh, uint16_t size_px) {
    return (sh != NULL) ? ibr_core_set_font_size(sh->core, size_px) : IKB_ERR_INVALID_ARG;
}

uint16_t ibr_shell_get_font_size(const ibr_shell_t *sh) {
    return (sh != NULL) ? ibr_core_get_font_size(sh->core) : 0u;
}

ikb_err_t ibr_shell_set_image_mode(ibr_shell_t *sh, uint8_t image_mode) {
    return (sh != NULL) ? ibr_core_set_image_mode(sh->core, image_mode) : IKB_ERR_INVALID_ARG;
}

uint8_t ibr_shell_get_image_mode(const ibr_shell_t *sh) {
    return (sh != NULL) ? ibr_core_get_image_mode(sh->core) : 0u;
}

ibr_view_kind_t ibr_shell_active_view_kind(const ibr_shell_t *sh) {
    if (sh == NULL) {
        return IBR_VIEW_LIST;
    }
    const ibr_view_desc_t *v = ibr_core_current_view(sh->core);
    return (v != NULL) ? v->kind : IBR_VIEW_LIST;
}

const rd_session_t *ibr_shell_reader_session(const ibr_shell_t *sh) {
    return (sh != NULL) ? ibr_core_reader_session(sh->core) : NULL;
}

void ibr_shell_get_stats(const ibr_shell_t *sh, ibr_shell_stats_t *out_stats) {
    if (out_stats == NULL) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    if (sh == NULL) {
        return;
    }
    ibr_core_stats_t cs;
    ibr_core_get_stats(sh->core, &cs);
    out_stats->provider_count              = cs.provider_count;
    out_stats->active_provider_index       = cs.active_provider_index;
    out_stats->active_doc_generation       = cs.active_doc_generation;
    out_stats->total_docs_opened           = cs.total_docs_opened;
    out_stats->stale_notifications_dropped = cs.stale_notifications_dropped;
    out_stats->chapter_reloads_ok          = cs.chapter_reloads_ok;
    out_stats->chapter_reloads_failed      = cs.chapter_reloads_failed;
    out_stats->prerender_hits              = cs.prerender_hits;
    out_stats->prerender_jobs_done         = cs.prerender_jobs_done;
    out_stats->last_reload_err             = cs.last_reload_err;
    out_stats->in_reader                   = cs.in_reader;
    out_stats->sheet_open                  = (sh->sheet_mode != IBR_SHEET_CLOSED);
    out_stats->suspended                   = cs.suspended;
}
