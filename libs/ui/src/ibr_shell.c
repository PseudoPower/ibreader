#include "ibr_ui_internal.h"

#define IBR_PRERENDER_MIN_HEADROOM (256u * 1024u)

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

static void *shell_large_alloc(const ibr_pal_t *pal, size_t sz) {
    if (pal != NULL && pal->large_alloc.alloc != NULL) {
        return pal->large_alloc.alloc(pal->large_alloc.ctx, sz);
    }
    return NULL;
}

static void shell_large_free(const ibr_pal_t *pal, void *ptr) {
    if (ptr != NULL && pal != NULL && pal->large_alloc.free != NULL) {
        pal->large_alloc.free(pal->large_alloc.ctx, ptr);
    }
}

static char *shell_dup_str(const ibr_pal_t *pal, const char *s) {
    if (s == NULL) {
        return NULL;
    }
    size_t n = strlen(s) + 1u;
    char *out = (char *)shell_fast_alloc(pal, n);
    if (out != NULL) {
        memcpy(out, s, n);
    }
    return out;
}

static uint64_t shell_now_us(const ibr_shell_t *sh) {
    if (sh->pal.task.clock_us != NULL) {
        return sh->pal.task.clock_us(sh->pal.task.ctx);
    }
    return 0ull;
}

static void shell_quiesce_prerender(ibr_shell_t *sh) {
    if (sh == NULL) {
        return;
    }
    if (sh->pal.task.wait_prerender != NULL) {
        sh->pal.task.wait_prerender(sh->pal.task.ctx);
    } else if (sh->pal.task.wait_idle != NULL) {
        sh->pal.task.wait_idle(sh->pal.task.ctx);
    }
    sh->prerender_busy = false;
}

static void shell_quiesce_all_tasks(ibr_shell_t *sh) {
    if (sh == NULL) {
        return;
    }
    if (sh->pal.task.wait_idle != NULL) {
        sh->pal.task.wait_idle(sh->pal.task.ctx);
    } else if (sh->pal.task.wait_prerender != NULL) {
        sh->pal.task.wait_prerender(sh->pal.task.ctx);
    }
    sh->prerender_busy = false;
}

static void shell_invalidate_prerender(ibr_shell_t *sh) {
    for (uint32_t i = 0u; i < IBR_PRERENDER_SLOTS; i++) {
        sh->prerender[i].valid  = false;
        sh->prerender[i].queued = false;
    }
}

static void shell_free_prerender_buffers(ibr_shell_t *sh) {
    shell_quiesce_prerender(sh);
    for (uint32_t i = 0u; i < IBR_PRERENDER_SLOTS; i++) {
        if (sh->prerender[i].allocated && sh->prerender[i].fb.pixels != NULL) {
            shell_large_free(&sh->pal, sh->prerender[i].fb.pixels);
        }
        memset(&sh->prerender[i], 0, sizeof(sh->prerender[i]));
    }
}

/* -------------------------------------------------------------------------
 * Background -1 / +1 / +2 Page Framebuffer Pre-Render Worker Job
 * ------------------------------------------------------------------------- */
static void shell_prerender_worker_fn(void *arg) {
    ibr_shell_t *sh = (ibr_shell_t *)arg;
    if (sh == NULL || !sh->in_reader || !sh->session.active
        || sh->session.cur.missing || sh->suspended) {
        return;
    }
    const rd_image_decoder_t *dec = sh->session.has_image_decoder
                                  ? &sh->session.image_decoder
                                  : NULL;

    for (uint32_t i = 0u; i < IBR_PRERENDER_SLOTS; i++) {
        ibr_prerender_slot_t *sl = &sh->prerender[i];
        if (!sl->allocated || !sl->queued) {
            continue;
        }
        sl->queued = false;
        if (sl->doc_gen != sh->active_doc_gen
            || sl->layout_epoch != sh->layout_epoch
            || sl->chapter_index != sh->session.cur.chapter_index
            || sl->page_index >= sh->session.cur.layout.page_count) {
            sl->valid = false;
            continue;
        }
        uint32_t img_us = 0u;
        ikb_err_t err = rd_raster_page(&sh->session.cur.layout,
                                       sl->page_index,
                                       &sh->session.cur.reader,
                                       &sh->session.font,
                                       dec,
                                       &sh->session.image_cache,
                                       &sh->session.scratch_alloc,
                                       &sl->fb,
                                       &img_us,
                                       sh->session.clock_fn,
                                       sh->session.clock_ctx);
        sl->valid = (err == IKB_OK);
        if (sl->valid) {
            (void)atomic_fetch_add_explicit(&sh->prerender_jobs_done, 1u,
                                            memory_order_relaxed);
        }
    }
}

static const ibr_prerender_slot_t *shell_find_prerender_hit(const ibr_shell_t *sh,
                                                            uint32_t ch_idx,
                                                            uint32_t page_idx) {
    for (uint32_t i = 0u; i < IBR_PRERENDER_SLOTS; i++) {
        const ibr_prerender_slot_t *sl = &sh->prerender[i];
        if (sl->allocated && sl->valid
            && sl->doc_gen == sh->active_doc_gen
            && sl->layout_epoch == sh->layout_epoch
            && sl->chapter_index == ch_idx
            && sl->page_index == page_idx
            && sl->fmt == sh->work_fb.fmt) {
            return sl;
        }
    }
    return NULL;
}

static void shell_schedule_prerender(ibr_shell_t *sh) {
    if (!sh->enable_prerender || sh->suspended || !sh->in_reader
        || !sh->session.active || sh->session.cur.missing
        || sh->sheet_mode != IBR_SHEET_CLOSED
        || sh->pal.task.submit_prerender == NULL) {
        return;
    }

    uint32_t pcnt = sh->session.cur.layout.page_count;
    uint32_t cur  = sh->session.cur_page;
    uint32_t ch   = sh->session.cur.chapter_index;
    if (pcnt <= 1u) {
        return;
    }

    uint32_t targets[3];
    uint32_t tcnt = 0u;
    if (cur + 1u < pcnt) targets[tcnt++] = cur + 1u;
    if (cur + 2u < pcnt) targets[tcnt++] = cur + 2u;
    if (cur > 0u)        targets[tcnt++] = cur - 1u;
    if (tcnt == 0u) {
        return;
    }

    bool any_queued = false;
    for (uint32_t t = 0u; t < tcnt; t++) {
        uint32_t want_p = targets[t];
        if (shell_find_prerender_hit(sh, ch, want_p) != NULL) {
            continue;
        }

        /* Find free or evictable slot not holding one of the active 3 neighbors */
        int32_t chosen = -1;
        for (uint32_t i = 0u; i < IBR_PRERENDER_SLOTS; i++) {
            const ibr_prerender_slot_t *sl = &sh->prerender[i];
            if (!sl->valid && !sl->queued) {
                chosen = (int32_t)i;
                break;
            }
        }
        if (chosen < 0) {
            for (uint32_t i = 0u; i < IBR_PRERENDER_SLOTS; i++) {
                const ibr_prerender_slot_t *sl = &sh->prerender[i];
                bool keep = false;
                for (uint32_t k = 0u; k < tcnt; k++) {
                    if (sl->valid && sl->doc_gen == sh->active_doc_gen
                        && sl->layout_epoch == sh->layout_epoch
                        && sl->chapter_index == ch
                        && sl->page_index == targets[k]) {
                        keep = true;
                        break;
                    }
                }
                if (!keep && !sl->queued) {
                    chosen = (int32_t)i;
                    break;
                }
            }
        }
        if (chosen < 0) {
            continue;
        }

        ibr_prerender_slot_t *sl = &sh->prerender[(uint32_t)chosen];
        if (!sl->allocated) {
            size_t need = sh->work_fb_bytes;
            if (sh->pal.large_free_bytes != NULL) {
                size_t free_b = sh->pal.large_free_bytes(sh->pal.mem_ctx);
                if (free_b < need + IBR_PRERENDER_MIN_HEADROOM) {
                    continue; /* Degrade gracefully when PSRAM quota is tight */
                }
            }
            uint8_t *buf = (uint8_t *)shell_large_alloc(&sh->pal, need);
            if (buf == NULL) {
                continue;
            }
            sl->allocated = true;
            sl->buf_bytes = need;
            sl->fb        = sh->work_fb;
            sl->fb.pixels = buf;
        }

        sl->valid         = false;
        sl->queued        = true;
        sl->doc_gen       = sh->active_doc_gen;
        sl->layout_epoch  = sh->layout_epoch;
        sl->chapter_index = ch;
        sl->page_index    = want_p;
        sl->fmt           = sh->work_fb.fmt;
        any_queued        = true;
    }

    if (any_queued) {
        sh->prerender_busy = true;
        if (sh->pal.task.submit_prerender(sh->pal.task.ctx,
                                          shell_prerender_worker_fn, sh) != IKB_OK) {
            sh->prerender_busy = false;
            for (uint32_t i = 0u; i < IBR_PRERENDER_SLOTS; i++) {
                sh->prerender[i].queued = false;
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * Reader Document Hooks & Strict Lifecycle Ordering (docs/architecture.md §4)
 * ------------------------------------------------------------------------- */
static void on_session_missing_chapter(void *ctx, uint32_t chapter_index, uint32_t chapter_uid) {
    ibr_shell_t *sh = (ibr_shell_t *)ctx;
    if (sh != NULL && sh->has_doc_hooks && sh->doc_hooks.on_missing_chapter != NULL) {
        sh->doc_hooks.on_missing_chapter(sh->doc_ctx, chapter_index, chapter_uid);
    }
}

static void shell_notify_reading_state(ibr_shell_t *sh, bool chapter_just_opened) {
    if (!sh->in_reader || !sh->session.active || !sh->session.cur.valid
        || sh->session.cur.missing) {
        return;
    }

    if (chapter_just_opened && sh->has_doc_hooks && sh->doc_hooks.on_chapter_opened != NULL) {
        sh->doc_hooks.on_chapter_opened(sh->doc_ctx,
                                        sh->session.cur.chapter_uid,
                                        sh->session.cur.view.flags);
    }

    uint64_t now_us = shell_now_us(sh);
    uint32_t delta_sec = 0u;
    if (sh->last_turn_us > 0ull && now_us > sh->last_turn_us) {
        uint64_t d = (now_us - sh->last_turn_us) / 1000000ull;
        delta_sec = (d > 300ull) ? 300u : (uint32_t)d;
    }
    sh->last_turn_us = now_us;

    if (sh->has_doc_hooks && sh->doc_hooks.on_position_changed != NULL) {
        rd_position_t pos;
        if (rd_session_get_position(&sh->session, &pos) == IKB_OK) {
            uint32_t pcnt = sh->session.cur.layout.page_count;
            sh->doc_hooks.on_position_changed(sh->doc_ctx,
                                              sh->session.cur.chapter_index,
                                              pos,
                                              sh->session.cur_page,
                                              pcnt,
                                              delta_sec);
        }
    }

    /* Prefetch next chapter once when entering the last 2 pages of current chapter */
    if (sh->has_doc_hooks && sh->doc_hooks.on_prefetch_next != NULL) {
        uint32_t cur_ch = sh->session.cur.chapter_index;
        uint32_t pcnt   = sh->session.cur.layout.page_count;
        if (cur_ch + 1u < sh->session.chapter_count
            && sh->prefetched_for_chapter != cur_ch
            && (pcnt <= 2u || sh->session.cur_page + 2u >= pcnt)) {
            sh->prefetched_for_chapter = cur_ch;
            uint32_t next_idx = cur_ch + 1u;
            uint32_t next_uid = sh->session.chapter_uids[next_idx];
            sh->doc_hooks.on_prefetch_next(sh->doc_ctx, next_idx, next_uid);
        }
    }
}

/* Teardown ordering:
 * 1) Drain active pre-render jobs so worker no longer reads shell state;
 * 2) Invalidate active_doc_gen = 0 BEFORE closing session/source;
 * 3) Free pre-render buffers and rd_session_close(&sh->session);
 * 4) hooks->on_close_doc(doc_ctx). */
static void shell_close_active_reader(ibr_shell_t *sh) {
    if (!sh->in_reader) {
        return;
    }
    ibr_doc_hooks_t hooks = sh->doc_hooks;
    bool has_hooks        = sh->has_doc_hooks;
    void *dctx            = sh->doc_ctx;

    shell_quiesce_prerender(sh);
    sh->active_doc_gen = 0ull;
    sh->layout_epoch++;
    shell_free_prerender_buffers(sh);

    if (sh->session.active) {
        rd_session_close(&sh->session);
    }

    sh->in_reader          = false;
    sh->sheet_mode         = IBR_SHEET_CLOSED;
    sh->has_doc_hooks      = false;
    sh->doc_ctx            = NULL;
    sh->doc_source_ctx     = NULL;
    sh->provider_doc_token = 0ull;
    memset(&sh->doc_hooks, 0, sizeof(sh->doc_hooks));

    if (has_hooks && hooks.on_close_doc != NULL) {
        hooks.on_close_doc(dctx);
    }
}

static ikb_err_t shell_open_reader_from_view(ibr_shell_t *sh) {
    const ibr_reader_doc_t *rdoc = &sh->cur_view.reader;
    uint64_t gen = ++sh->next_doc_gen;

    sh->in_reader              = true;
    sh->active_doc_gen         = gen;
    sh->layout_epoch++;
    sh->provider_doc_token     = rdoc->doc_generation;
    sh->doc_ctx                = rdoc->doc_ctx;
    sh->doc_source_ctx         = rdoc->source.ctx;
    sh->has_doc_hooks          = (rdoc->hooks != NULL);
    sh->sheet_mode             = IBR_SHEET_CLOSED;
    sh->prefetched_for_chapter = UINT32_MAX;
    sh->last_turn_us           = shell_now_us(sh);
    sh->last_reload_err        = IKB_OK;

    if (rdoc->hooks != NULL) {
        sh->doc_hooks = *rdoc->hooks;
    } else {
        memset(&sh->doc_hooks, 0, sizeof(sh->doc_hooks));
    }

    /* Deliver newly minted doc_generation BEFORE rd_session_open can trigger
     * synchronous on_missing_chapter! */
    if (sh->has_doc_hooks && sh->doc_hooks.on_doc_opened != NULL) {
        sh->doc_hooks.on_doc_opened(sh->doc_ctx, gen);
    }

    rd_session_cfg_default(&sh->scratch_scfg);
    sh->scratch_scfg.source                = &rdoc->source;
    sh->scratch_scfg.font                  = &sh->pal.book_font;
    sh->scratch_scfg.image_decoder         = &sh->pal.image_decoder;
    sh->scratch_scfg.alloc                 = &sh->pal.large_alloc;
    sh->scratch_scfg.scratch_alloc         = &sh->pal.large_alloc;
    sh->scratch_scfg.keep_adjacent_layouts = true;
    sh->scratch_scfg.full_refresh_interval = sh->full_refresh_interval;
    sh->scratch_scfg.on_missing_chapter    = on_session_missing_chapter;
    sh->scratch_scfg.missing_ctx           = sh;
    sh->scratch_scfg.clock_fn              = sh->pal.task.clock_us;
    sh->scratch_scfg.clock_ctx             = sh->pal.task.ctx;

    sh->scratch_scfg.layout_cfg.viewport_w   = sh->caps.width;
    sh->scratch_scfg.layout_cfg.viewport_h   = sh->caps.height;
    sh->scratch_scfg.layout_cfg.base_size_px = sh->font_size_px;
    sh->scratch_scfg.layout_cfg.image_mode   = sh->image_mode;
    if (sh->caps.width < 480u) {
        sh->scratch_scfg.layout_cfg.margin_left  = 18u;
        sh->scratch_scfg.layout_cfg.margin_right = 18u;
    }
    if (sh->scratch_scfg.layout_cfg.margin_bottom < 44u) {
        sh->scratch_scfg.layout_cfg.margin_bottom = 44u;
    }

    ikb_err_t err = rd_session_open(&sh->session, &sh->scratch_scfg, &rdoc->initial_pos);
    if (err != IKB_OK) {
        sh->last_reload_err = err;
        shell_close_active_reader(sh);
        return err;
    }

    shell_invalidate_prerender(sh);
    shell_notify_reading_state(sh, true);
    sh->force_full_clean = true;
    return IKB_OK;
}

static uint64_t fnv1a_mix_u64(uint64_t h, uint64_t v) {
    for (unsigned i = 0u; i < 8u; i++) {
        h ^= (v & 0xFFull);
        h *= 1099511628211ull;
        v >>= 8u;
    }
    return h;
}

static uint64_t shell_compute_list_sig(const ibr_shell_t *sh) {
    const ibr_list_view_t *lv = &sh->cur_view.list;
    uint64_t h = 14695981039346656037ull;
    h = fnv1a_mix_u64(h, (uint64_t)sh->active_prov);
    h = fnv1a_mix_u64(h, (uint64_t)(uintptr_t)lv->get_item);
    h = fnv1a_mix_u64(h, lv->with_covers ? 1ull : 0ull);
    h = fnv1a_mix_u64(h, (uint64_t)(uintptr_t)lv->toolbar_actions);
    h = fnv1a_mix_u64(h, (uint64_t)lv->toolbar_count);
    if (lv->heading != NULL) {
        for (const unsigned char *p = (const unsigned char *)lv->heading; *p != 0u; p++) {
            h ^= (uint64_t)(*p);
            h *= 1099511628211ull;
        }
    }
    return h;
}

static void shell_prime_logical_toolbar(ibr_shell_t *sh) {
    const ibr_list_view_t *lv = &sh->cur_view.list;
    uint8_t base_cnt = (lv->toolbar_actions != NULL) ? lv->toolbar_count : 0u;
    uint8_t total    = base_cnt + ((sh->provider_count > 1u) ? 1u : 0u);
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

static void shell_sync_list_navigation_state(ibr_shell_t *sh) {
    uint32_t pidx = (sh->active_prov < IBR_SHELL_MAX_PROVIDERS) ? sh->active_prov : 0u;

    if (sh->cur_view.kind != IBR_VIEW_LIST) {
        if (sh->has_last_view && sh->last_view_kind == IBR_VIEW_LIST
            && sh->last_list_was_shelf) {
            sh->has_saved_shelf[pidx]      = true;
            sh->saved_shelf_sig[pidx]      = sh->active_list_sig;
            sh->saved_shelf_selected[pidx] = sh->list_selected;
        }
        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
        sh->has_last_view      = true;
        sh->last_view_kind     = sh->cur_view.kind;
        return;
    }

    const ibr_list_view_t *lv = &sh->cur_view.list;
    uint64_t sig = shell_compute_list_sig(sh);
    bool is_primary_shelf = lv->with_covers
                         && (lv->toolbar_actions != NULL)
                         && (lv->toolbar_count > 0u);
    bool changed_list = (!sh->has_last_view)
                     || (sh->last_view_kind != IBR_VIEW_LIST)
                     || (sh->active_list_sig != sig);

    if (changed_list) {
        if (sh->has_last_view && sh->last_view_kind == IBR_VIEW_LIST
            && sh->last_list_was_shelf) {
            sh->has_saved_shelf[pidx]      = true;
            sh->saved_shelf_sig[pidx]      = sh->active_list_sig;
            sh->saved_shelf_selected[pidx] = sh->list_selected;
        }

        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
        shell_prime_logical_toolbar(sh);

        if (is_primary_shelf && sh->has_saved_shelf[pidx]
            && sh->saved_shelf_sig[pidx] == sig) {
            uint32_t cnt = lv->item_count;
            uint32_t sel = sh->saved_shelf_selected[pidx];
            if (cnt == 0u) {
                sel = 0u;
            } else if (sel >= cnt) {
                sel = cnt - 1u;
            }
            sh->list_selected = sel;
            sh->list_page     = sel / 5u;
        } else {
            sh->list_selected = 0u;
            sh->list_page     = 0u;
        }

        sh->active_list_sig     = sig;
        sh->last_list_was_shelf = is_primary_shelf;
    } else {
        uint32_t per_page = lv->with_covers ? 5u : 10u;
        if (lv->item_count == 0u) {
            sh->list_selected = 0u;
            sh->list_page     = 0u;
        } else if (sh->list_selected >= lv->item_count) {
            sh->list_selected = lv->item_count - 1u;
            sh->list_page     = sh->list_selected / per_page;
        }
        if (is_primary_shelf) {
            sh->has_saved_shelf[pidx]      = true;
            sh->saved_shelf_sig[pidx]      = sig;
            sh->saved_shelf_selected[pidx] = sh->list_selected;
        }
    }

    sh->has_last_view  = true;
    sh->last_view_kind = IBR_VIEW_LIST;
}

static ikb_err_t shell_recover_failed_reader_open(ibr_shell_t *sh,
                                                  const ibr_mounted_prov_t *mp) {
    memset(&sh->cur_view, 0, sizeof(sh->cur_view));
    ikb_err_t err = mp->prov->describe_view(mp->ctx, &sh->cur_view);
    if (err != IKB_OK) {
        return err;
    }
    if (sh->cur_view.kind == IBR_VIEW_READER && mp->prov->on_back != NULL) {
        (void)mp->prov->on_back(mp->ctx);
        memset(&sh->cur_view, 0, sizeof(sh->cur_view));
        err = mp->prov->describe_view(mp->ctx, &sh->cur_view);
        if (err != IKB_OK) {
            return err;
        }
    }
    if (sh->cur_view.kind == IBR_VIEW_READER) {
        memset(&sh->cur_view, 0, sizeof(sh->cur_view));
        sh->cur_view.kind         = IBR_VIEW_LIST;
        sh->cur_view.list.heading = mp->prov->display_name;
    }
    shell_sync_list_navigation_state(sh);
    sh->force_full_clean = true;
    sh->needs_redraw     = true;
    return IKB_OK;
}

static ikb_err_t shell_sync_provider_view(ibr_shell_t *sh) {
    if (sh->provider_count == 0u || sh->active_prov >= sh->provider_count) {
        memset(&sh->cur_view, 0, sizeof(sh->cur_view));
        sh->cur_view.kind         = IBR_VIEW_LIST;
        sh->cur_view.list.heading = "ibreader";
        if (sh->in_reader) {
            shell_close_active_reader(sh);
        }
        shell_sync_list_navigation_state(sh);
        return IKB_OK;
    }

    const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
    memset(&sh->cur_view, 0, sizeof(sh->cur_view));
    ikb_err_t err = mp->prov->describe_view(mp->ctx, &sh->cur_view);
    if (err != IKB_OK) {
        return err;
    }

    if (sh->cur_view.kind == IBR_VIEW_READER) {
        shell_sync_list_navigation_state(sh);
        bool same_doc = sh->in_reader
                     && sh->session.active
                     && sh->doc_ctx == sh->cur_view.reader.doc_ctx
                     && sh->doc_source_ctx == sh->cur_view.reader.source.ctx
                     && (sh->cur_view.reader.doc_generation == 0ull
                         || sh->cur_view.reader.doc_generation == sh->provider_doc_token);
        if (!same_doc) {
            if (sh->in_reader) {
                shell_close_active_reader(sh);
                memset(&sh->cur_view, 0, sizeof(sh->cur_view));
                err = mp->prov->describe_view(mp->ctx, &sh->cur_view);
                if (err != IKB_OK) {
                    return err;
                }
                if (sh->cur_view.kind != IBR_VIEW_READER) {
                    shell_sync_list_navigation_state(sh);
                    sh->force_full_clean = true;
                    return IKB_OK;
                }
            }
            if (shell_open_reader_from_view(sh) != IKB_OK) {
                return shell_recover_failed_reader_open(sh, mp);
            }
        }
        return IKB_OK;
    }

    if (sh->in_reader) {
        shell_close_active_reader(sh);
        sh->force_full_clean = true;
    }
    shell_sync_list_navigation_state(sh);
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * Host Callbacks Exposed to Providers (`ibr_host_t`)
 * ------------------------------------------------------------------------- */
static void host_request_redraw(void *host_ctx) {
    ibr_shell_t *sh = (ibr_shell_t *)host_ctx;
    if (sh != NULL) {
        sh->needs_redraw = true;
    }
}

static uint64_t host_active_doc_generation(void *host_ctx) {
    const ibr_shell_t *sh = (const ibr_shell_t *)host_ctx;
    return (sh != NULL && sh->in_reader) ? sh->active_doc_gen : 0ull;
}

static void drop_adjacent_cached_slot_by_uid(rd_session_t *s, uint32_t uid) {
    if (s->next_cache.valid && s->next_cache.chapter_uid == uid) {
        rd_layout_free(&s->next_cache.layout);
        if (s->next_cache.owner_buf != NULL && s->alloc.free != NULL) {
            s->alloc.free(s->alloc.ctx, s->next_cache.owner_buf);
        }
        if (!s->next_cache.missing && s->source.close_chapter != NULL) {
            s->source.close_chapter(s->source.ctx, s->next_cache.chapter_index,
                                    &s->next_cache.reader);
        }
        memset(&s->next_cache, 0, sizeof(s->next_cache));
    }
    if (s->prev_cache.valid && s->prev_cache.chapter_uid == uid) {
        rd_layout_free(&s->prev_cache.layout);
        if (s->prev_cache.owner_buf != NULL && s->alloc.free != NULL) {
            s->alloc.free(s->alloc.ctx, s->prev_cache.owner_buf);
        }
        if (!s->prev_cache.missing && s->source.close_chapter != NULL) {
            s->source.close_chapter(s->source.ctx, s->prev_cache.chapter_index,
                                    &s->prev_cache.reader);
        }
        memset(&s->prev_cache, 0, sizeof(s->prev_cache));
    }
}

static ikb_err_t handle_chapter_notification(ibr_shell_t *sh, uint64_t doc_gen,
                                             uint32_t chapter_uid,
                                             bool override_anchor,
                                             uint32_t text_offset) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (!sh->in_reader || !sh->session.active || sh->suspended
        || doc_gen == 0ull || doc_gen != sh->active_doc_gen) {
        sh->stale_notifications_dropped++;
        return IKB_ERR_ABORTED;
    }

    shell_quiesce_prerender(sh);

    if (sh->session.cur.valid && sh->session.cur.chapter_uid == chapter_uid) {
        uint32_t prev_anchor = sh->session.anchor_offset;
        if (override_anchor) {
            sh->session.anchor_offset = text_offset;
        }
        ikb_err_t rc = rd_session_reload_chapter(&sh->session);
        if (rc == IKB_OK && sh->session.cur.missing) {
            /* Chapter is still an uncached placeholder: restore anchor & fail */
            sh->session.anchor_offset = prev_anchor;
            sh->last_reload_err       = IKB_ERR_NOT_FOUND;
            sh->chapter_reloads_failed++;
            return IKB_ERR_NOT_FOUND;
        }
        sh->last_reload_err = rc;
        if (rc == IKB_OK) {
            sh->chapter_reloads_ok++;
            sh->layout_epoch++;
            sh->prefetched_for_chapter = UINT32_MAX;
            shell_invalidate_prerender(sh);
            shell_notify_reading_state(sh, true);
            sh->needs_redraw = true;
            return IKB_OK;
        }
        /* Failed reload preserves existing readable page & anchor intact! */
        sh->session.anchor_offset = prev_anchor;
        sh->chapter_reloads_failed++;
        return rc;
    }

    /* Prefetched or previously-visited non-current chapter: drop stale
     * adjacent cache slot without disturbing the user's visible page! */
    drop_adjacent_cached_slot_by_uid(&sh->session, chapter_uid);
    return override_anchor ? IKB_ERR_ABORTED : IKB_OK;
}

static ikb_err_t host_notify_chapter_ready(void *host_ctx, uint64_t doc_generation,
                                           uint32_t chapter_uid) {
    return handle_chapter_notification((ibr_shell_t *)host_ctx, doc_generation,
                                       chapter_uid, false, 0u);
}

static ikb_err_t host_notify_chapter_updated(void *host_ctx, uint64_t doc_generation,
                                             uint32_t chapter_uid) {
    return handle_chapter_notification((ibr_shell_t *)host_ctx, doc_generation,
                                       chapter_uid, false, 0u);
}

static ikb_err_t host_notify_chapter_ready_at(void *host_ctx, uint64_t doc_generation,
                                              uint32_t chapter_uid,
                                              uint32_t text_offset) {
    return handle_chapter_notification((ibr_shell_t *)host_ctx, doc_generation,
                                       chapter_uid, true, text_offset);
}

/* -------------------------------------------------------------------------
 * Rendering & Waveform Selection
 * ------------------------------------------------------------------------- */
static ibr_waveform_t select_ui_waveform(ibr_shell_t *sh, bool has_gray_media) {
    if (sh->force_full_clean) {
        sh->force_full_clean = false;
        sh->ui_fast_streak   = 0u;
        return IBR_WAVE_FULL_CLEAN;
    }
    if (sh->full_refresh_interval > 0u
        && sh->ui_fast_streak >= sh->full_refresh_interval) {
        sh->ui_fast_streak = 0u;
        return IBR_WAVE_FULL_CLEAN;
    }
    if (has_gray_media && sh->caps.gray_levels > 2u) {
        sh->ui_fast_streak = 0u;
        return IBR_WAVE_GRAY_GC16;
    }
    sh->ui_fast_streak++;
    return IBR_WAVE_FAST_MONO;
}

ikb_err_t ibr_shell_force_present(ibr_shell_t *sh) {
    if (sh == NULL || sh->suspended) {
        return IKB_ERR_INVALID_ARG;
    }
    shell_quiesce_prerender(sh);

    ikb_err_t err = shell_sync_provider_view(sh);
    if (err != IKB_OK) {
        return err;
    }

    ibr_waveform_t wave = IBR_WAVE_FAST_MONO;

    if (sh->cur_view.kind == IBR_VIEW_READER && sh->in_reader && sh->session.active) {
        uint32_t cur_ch = sh->session.cur.chapter_index;
        uint32_t cur_p  = sh->session.cur_page;
        const ibr_prerender_slot_t *hit = (!sh->session.cur.missing)
                                        ? shell_find_prerender_hit(sh, cur_ch, cur_p)
                                        : NULL;
        if (hit != NULL) {
            memcpy(sh->work_fb.pixels, hit->fb.pixels, sh->work_fb_bytes);
            sh->prerender_hits++;
        } else {
            err = rd_session_raster_page(&sh->session, &sh->work_fb);
            if (err != IKB_OK) {
                return err;
            }
        }
        ibr_ui_render_reader_chrome(sh);

        bool has_img = (!sh->session.cur.missing)
                    && rd_layout_page_has_images(&sh->session.cur.layout, cur_p);
        if (sh->sheet_mode != IBR_SHEET_CLOSED) {
            ibr_ui_render_sheet_overlay(sh);
            wave = (sh->caps.gray_levels > 2u) ? IBR_WAVE_GRAY_GC16 : IBR_WAVE_FAST_MONO;
        } else {
            wave = select_ui_waveform(sh, has_img);
        }
    } else if (sh->cur_view.kind == IBR_VIEW_MODAL) {
        ibr_ui_render_modal_view(sh);
        bool has_qr = (sh->cur_view.modal.center_image != NULL);
        wave = select_ui_waveform(sh, has_qr);
    } else {
        ibr_ui_render_list_view(sh);
        wave = select_ui_waveform(sh, sh->cur_view.list.with_covers);
    }

    sh->needs_redraw = false;
    if (sh->pal.display.present != NULL) {
        err = sh->pal.display.present(sh->pal.display.ctx, &sh->work_fb, wave);
        if (err != IKB_OK) {
            return err;
        }
    }

    if (sh->in_reader && sh->sheet_mode == IBR_SHEET_CLOSED) {
        shell_schedule_prerender(sh);
    }
    return IKB_OK;
}

ikb_err_t ibr_shell_present_if_needed(ibr_shell_t *sh) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (sh->suspended || !sh->needs_redraw) {
        return IKB_OK;
    }
    return ibr_shell_force_present(sh);
}

/* -------------------------------------------------------------------------
 * Input Event Dispatch (5 Views + 9-Grid Touch + Hardware Buttons)
 * ------------------------------------------------------------------------- */
static void exit_reader_to_provider(ibr_shell_t *sh) {
    shell_close_active_reader(sh);
    if (sh->active_prov < sh->provider_count) {
        const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
        memset(&sh->cur_view, 0, sizeof(sh->cur_view));
        if (mp->prov->describe_view(mp->ctx, &sh->cur_view) == IKB_OK
            && sh->cur_view.kind == IBR_VIEW_READER
            && mp->prov->on_back != NULL) {
            (void)mp->prov->on_back(mp->ctx);
        }
    }
    sh->force_full_clean = true;
    sh->needs_redraw     = true;
}

static void execute_sheet_item(ibr_shell_t *sh, uint8_t idx) {
    ibr_ui_populate_sheet_items(sh);
    if (idx >= sh->sheet_count) {
        return;
    }
    uint8_t kind = sh->sheet_kinds[idx];
    if (kind == (uint8_t)IBR_SITEM_FONT_DEC) {
        uint16_t next_px = (sh->font_size_px > IBR_SHELL_MIN_FONT_PX + IBR_SHELL_FONT_STEP_PX)
                         ? (uint16_t)(sh->font_size_px - IBR_SHELL_FONT_STEP_PX)
                         : (uint16_t)IBR_SHELL_MIN_FONT_PX;
        (void)ibr_shell_set_font_size(sh, next_px);
    } else if (kind == (uint8_t)IBR_SITEM_FONT_INC) {
        uint16_t next_px = (sh->font_size_px + IBR_SHELL_FONT_STEP_PX <= IBR_SHELL_MAX_FONT_PX)
                         ? (uint16_t)(sh->font_size_px + IBR_SHELL_FONT_STEP_PX)
                         : (uint16_t)IBR_SHELL_MAX_FONT_PX;
        (void)ibr_shell_set_font_size(sh, next_px);
    } else if (kind == (uint8_t)IBR_SITEM_IMG_MODE) {
        uint8_t next_m = (uint8_t)((sh->image_mode + 1u) & 3u);
        (void)ibr_shell_set_image_mode(sh, next_m);
    } else if (kind == (uint8_t)IBR_SITEM_FOOTNOTES) {
        sh->sheet_mode   = IBR_SHEET_FOOTNOTES;
        sh->fn_scroll    = 0u;
        sh->needs_redraw = true;
    } else if (kind == (uint8_t)IBR_SITEM_PROVIDER) {
        uint32_t act_id  = sh->sheet_act_ids[idx];
        sh->sheet_mode   = IBR_SHEET_CLOSED;
        sh->needs_redraw = true;
        if (sh->active_prov < sh->provider_count) {
            const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
            if (mp->prov->on_action != NULL) {
                (void)mp->prov->on_action(mp->ctx, act_id);
            }
        }
    } else if (kind == (uint8_t)IBR_SITEM_EXIT_BOOK) {
        exit_reader_to_provider(sh);
    } else {
        sh->sheet_mode   = IBR_SHEET_CLOSED;
        sh->needs_redraw = true;
    }
}

static void handle_reader_key(ibr_shell_t *sh, ibr_key_t key) {
    if (sh->sheet_mode == IBR_SHEET_FOOTNOTES) {
        uint16_t tot = rd_session_get_page_footnotes(&sh->session, NULL, 0u);
        if (key == IBR_KEY_NEXT && sh->fn_scroll + 1u < tot) {
            sh->fn_scroll++;
            sh->needs_redraw = true;
        } else if (key == IBR_KEY_PREV && sh->fn_scroll > 0u) {
            sh->fn_scroll--;
            sh->needs_redraw = true;
        } else if (key == IBR_KEY_BACK || key == IBR_KEY_MENU || key == IBR_KEY_SELECT) {
            sh->sheet_mode   = IBR_SHEET_MAIN;
            sh->needs_redraw = true;
        }
        return;
    }

    if (sh->sheet_mode == IBR_SHEET_MAIN) {
        ibr_ui_populate_sheet_items(sh);
        if (key == IBR_KEY_NEXT) {
            sh->sheet_focus  = (uint8_t)((sh->sheet_focus + 1u) % sh->sheet_count);
            sh->needs_redraw = true;
        } else if (key == IBR_KEY_PREV) {
            sh->sheet_focus  = (uint8_t)((sh->sheet_focus + sh->sheet_count - 1u) % sh->sheet_count);
            sh->needs_redraw = true;
        } else if (key == IBR_KEY_SELECT) {
            execute_sheet_item(sh, sh->sheet_focus);
        } else if (key == IBR_KEY_BACK || key == IBR_KEY_MENU) {
            sh->sheet_mode   = IBR_SHEET_CLOSED;
            sh->needs_redraw = true;
        }
        return;
    }

    uint32_t prev_ch = sh->session.cur.chapter_index;
    if (key == IBR_KEY_NEXT) {
        if (rd_session_next_page(&sh->session) == IKB_OK) {
            bool new_ch = (sh->session.cur.chapter_index != prev_ch);
            if (new_ch) {
                sh->layout_epoch++;
                sh->prefetched_for_chapter = UINT32_MAX;
                shell_invalidate_prerender(sh);
            }
            shell_notify_reading_state(sh, new_ch);
            sh->needs_redraw = true;
        }
    } else if (key == IBR_KEY_PREV) {
        if (rd_session_prev_page(&sh->session) == IKB_OK) {
            bool new_ch = (sh->session.cur.chapter_index != prev_ch);
            if (new_ch) {
                sh->layout_epoch++;
                sh->prefetched_for_chapter = UINT32_MAX;
                shell_invalidate_prerender(sh);
            }
            shell_notify_reading_state(sh, new_ch);
            sh->needs_redraw = true;
        }
    } else if (key == IBR_KEY_MENU || key == IBR_KEY_SELECT) {
        sh->sheet_mode   = IBR_SHEET_MAIN;
        sh->sheet_focus  = 0u;
        sh->needs_redraw = true;
    } else if (key == IBR_KEY_BACK) {
        exit_reader_to_provider(sh);
    } else if (key == IBR_KEY_HOME && sh->provider_count > 1u) {
        (void)ibr_shell_switch_provider(sh, (sh->active_prov + 1u) % sh->provider_count);
    }
}

static void handle_reader_tap(ibr_shell_t *sh, int16_t x, int16_t y) {
    if (sh->sheet_mode == IBR_SHEET_FOOTNOTES) {
        if (!ibr_rect_contains(&sh->hit_sheet_card, x, y)) {
            sh->sheet_mode = IBR_SHEET_CLOSED;
        } else {
            sh->sheet_mode = IBR_SHEET_MAIN;
        }
        sh->needs_redraw = true;
        return;
    }

    if (sh->sheet_mode == IBR_SHEET_MAIN) {
        if (!ibr_rect_contains(&sh->hit_sheet_card, x, y)) {
            sh->sheet_mode   = IBR_SHEET_CLOSED;
            sh->needs_redraw = true;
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

    /* 9-grid touch: center zone opens sheet; left/top-mid prev; right/bottom-mid next */
    int32_t w = (int32_t)sh->caps.width;
    int32_t h = (int32_t)sh->caps.height;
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
        if (sh->provider_count > 1u) {
            (void)ibr_shell_switch_provider(sh, (sh->active_prov + 1u) % sh->provider_count);
        }
        return;
    }
    if (sh->active_prov < sh->provider_count) {
        const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
        if (mp->prov->on_action != NULL) {
            (void)mp->prov->on_action(mp->ctx, act_id);
            sh->needs_redraw = true;
        }
    }
}

static void handle_list_key(ibr_shell_t *sh, ibr_key_t key, bool *out_quit) {
    uint32_t count = sh->cur_view.list.item_count;
    uint8_t tb_cnt = sh->hit_toolbar_count;

    if (tb_cnt == 0u) {
        sh->list_focus_toolbar = false;
        sh->list_toolbar_focus = 0u;
    } else if (sh->list_toolbar_focus >= tb_cnt) {
        sh->list_toolbar_focus = (uint8_t)(tb_cnt - 1u);
    }

    if (key == IBR_KEY_HOME && sh->provider_count > 1u) {
        (void)ibr_shell_switch_provider(sh, (sh->active_prov + 1u) % sh->provider_count);
        return;
    }
    if (key == IBR_KEY_MENU && tb_cnt > 0u) {
        sh->list_focus_toolbar = !sh->list_focus_toolbar;
        sh->needs_redraw       = true;
        return;
    }
    if (key == IBR_KEY_BACK) {
        if (sh->list_focus_toolbar && count > 0u) {
            sh->list_focus_toolbar = false;
            sh->needs_redraw       = true;
            return;
        }
        if (sh->active_prov < sh->provider_count) {
            const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
            if (mp->prov->on_back != NULL && mp->prov->on_back(mp->ctx)) {
                sh->needs_redraw = true;
                return;
            }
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
            sh->needs_redraw = true;
        } else if (key == IBR_KEY_PREV) {
            sh->list_toolbar_focus = (uint8_t)((sh->list_toolbar_focus + tb_cnt - 1u) % tb_cnt);
            sh->needs_redraw = true;
        } else if (key == IBR_KEY_SELECT && sh->list_toolbar_focus < tb_cnt) {
            trigger_toolbar_action(sh, sh->hit_toolbar_act[sh->list_toolbar_focus]);
        }
        return;
    }

    if (count == 0u) {
        return;
    }
    if (key == IBR_KEY_NEXT) {
        if (sh->list_selected + 1u < count) {
            sh->list_selected++;
            sh->needs_redraw = true;
        }
    } else if (key == IBR_KEY_PREV) {
        if (sh->list_selected > 0u) {
            sh->list_selected--;
            sh->needs_redraw = true;
        }
    } else if (key == IBR_KEY_SELECT && sh->active_prov < sh->provider_count) {
        const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
        if (mp->prov->on_select_item != NULL) {
            (void)mp->prov->on_select_item(mp->ctx, sh->list_selected);
            sh->needs_redraw = true;
        }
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

    uint32_t per_page = sh->cur_view.list.with_covers ? 5u : 10u;
    uint32_t count    = sh->cur_view.list.item_count;
    for (uint8_t r = 0u; r < sh->hit_row_count; r++) {
        if (ibr_rect_contains(&sh->hit_rows[r], x, y)) {
            uint32_t idx = sh->list_page * per_page + (uint32_t)r;
            if (idx < count && sh->active_prov < sh->provider_count) {
                sh->list_focus_toolbar = false;
                sh->list_selected      = idx;
                const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
                if (mp->prov->on_select_item != NULL) {
                    (void)mp->prov->on_select_item(mp->ctx, idx);
                }
                sh->needs_redraw = true;
            }
            return;
        }
    }

    if (ibr_rect_contains(&sh->hit_prev_page, x, y) && sh->list_page > 0u) {
        sh->list_page--;
        sh->list_selected = sh->list_page * per_page;
        sh->needs_redraw  = true;
    } else if (ibr_rect_contains(&sh->hit_next_page, x, y)) {
        uint32_t next_start = (sh->list_page + 1u) * per_page;
        if (next_start < count) {
            sh->list_page++;
            sh->list_selected = next_start;
            sh->needs_redraw  = true;
        }
    }
}

static void handle_modal_key(ibr_shell_t *sh, ibr_key_t key) {
    const ibr_modal_view_t *mv = &sh->cur_view.modal;
    uint8_t bcnt = (mv->buttons != NULL) ? mv->button_count : 0u;
    if (key == IBR_KEY_HOME && sh->provider_count > 1u) {
        (void)ibr_shell_switch_provider(sh, (sh->active_prov + 1u) % sh->provider_count);
        return;
    }
    if (key == IBR_KEY_BACK) {
        if (sh->active_prov < sh->provider_count) {
            const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
            if (mp->prov->on_back != NULL && mp->prov->on_back(mp->ctx)) {
                sh->needs_redraw = true;
            }
        }
        return;
    }
    if (bcnt == 0u) {
        return;
    }
    if (key == IBR_KEY_NEXT) {
        sh->modal_btn_focus = (uint8_t)((sh->modal_btn_focus + 1u) % bcnt);
        sh->needs_redraw    = true;
    } else if (key == IBR_KEY_PREV) {
        sh->modal_btn_focus = (uint8_t)((sh->modal_btn_focus + bcnt - 1u) % bcnt);
        sh->needs_redraw    = true;
    } else if (key == IBR_KEY_SELECT && sh->modal_btn_focus < bcnt
               && sh->active_prov < sh->provider_count) {
        const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
        if (mp->prov->on_action != NULL) {
            (void)mp->prov->on_action(mp->ctx, mv->buttons[sh->modal_btn_focus].action_id);
            sh->needs_redraw = true;
        }
    }
}

static void handle_modal_tap(ibr_shell_t *sh, int16_t x, int16_t y) {
    if (sh->provider_count > 1u && ibr_rect_contains(&sh->hit_switch_pill, x, y)) {
        (void)ibr_shell_switch_provider(sh, (sh->active_prov + 1u) % sh->provider_count);
        return;
    }
    const ibr_modal_view_t *mv = &sh->cur_view.modal;
    for (uint8_t i = 0u; i < sh->hit_modal_count; i++) {
        if (ibr_rect_contains(&sh->hit_modal_btns[i], x, y)) {
            sh->modal_btn_focus = i;
            if (sh->active_prov < sh->provider_count) {
                const ibr_mounted_prov_t *mp = &sh->providers[sh->active_prov];
                if (mp->prov->on_action != NULL && mv->buttons != NULL) {
                    (void)mp->prov->on_action(mp->ctx, mv->buttons[i].action_id);
                }
            }
            sh->needs_redraw = true;
            return;
        }
    }
}

/* -------------------------------------------------------------------------
 * Public Shell API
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
    const ibr_pal_t *pal = cfg->pal;
    if (pal->fast_alloc.alloc == NULL || pal->fast_alloc.free == NULL
        || pal->large_alloc.alloc == NULL || pal->large_alloc.free == NULL
        || pal->display.get_caps == NULL
        || pal->ui_font.resolve == NULL || pal->book_font.resolve == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    ibr_shell_t *sh = (ibr_shell_t *)shell_fast_alloc(pal, sizeof(*sh));
    if (sh == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(sh, 0, sizeof(*sh));
    sh->pal = *pal;
    sh->pal.display.get_caps(sh->pal.display.ctx, &sh->caps);
    if (sh->caps.width == 0u || sh->caps.height == 0u) {
        shell_fast_free(pal, sh);
        return IKB_ERR_INVALID_ARG;
    }

    ikb_pixel_fmt_t fmt = sh->caps.native_fmt;
    if (fmt != IKB_PIX_I1 && fmt != IKB_PIX_I4 && fmt != IKB_PIX_L8) {
        fmt = IKB_PIX_I4;
    }
    uint16_t stride = 0u;
    if (ikb_pixel_calc_stride(fmt, sh->caps.width, &stride) != IKB_OK) {
        shell_fast_free(pal, sh);
        return IKB_ERR_INVALID_ARG;
    }
    size_t fb_bytes = (size_t)stride * (size_t)sh->caps.height;
    uint8_t *fb_pix = (uint8_t *)shell_large_alloc(pal, fb_bytes);
    if (fb_pix == NULL) {
        shell_fast_free(pal, sh);
        return IKB_ERR_NOMEM;
    }

    if (cfg->books_dir != NULL) {
        sh->books_dir_copy = shell_dup_str(pal, cfg->books_dir);
        if (sh->books_dir_copy == NULL) {
            shell_large_free(pal, fb_pix);
            shell_fast_free(pal, sh);
            return IKB_ERR_NOMEM;
        }
    }
    if (cfg->cache_dir != NULL) {
        sh->cache_dir_copy = shell_dup_str(pal, cfg->cache_dir);
        if (sh->cache_dir_copy == NULL) {
            shell_fast_free(pal, sh->books_dir_copy);
            shell_large_free(pal, fb_pix);
            shell_fast_free(pal, sh);
            return IKB_ERR_NOMEM;
        }
    }

    sh->work_fb.pixels = fb_pix;
    sh->work_fb.width  = sh->caps.width;
    sh->work_fb.height = sh->caps.height;
    sh->work_fb.stride = stride;
    sh->work_fb.fmt    = fmt;
    sh->work_fb_bytes  = fb_bytes;

    sh->font_size_px = (cfg->default_font_size_px >= IBR_SHELL_MIN_FONT_PX
                        && cfg->default_font_size_px <= IBR_SHELL_MAX_FONT_PX)
                     ? cfg->default_font_size_px
                     : 28u;
    sh->image_mode            = (uint8_t)RD_IMAGE_ALL;
    sh->full_refresh_interval = cfg->full_refresh_interval;
    sh->enable_prerender      = cfg->enable_prerender;
    sh->needs_redraw          = true;
    sh->force_full_clean      = true;

    sh->host.api_version             = IBR_PROVIDER_API_V2;
    sh->host.struct_size             = (uint32_t)sizeof(sh->host);
    sh->host.pal                     = &sh->pal;
    sh->host.books_dir               = sh->books_dir_copy;
    sh->host.cache_dir               = sh->cache_dir_copy;
    sh->host.request_redraw          = host_request_redraw;
    sh->host.active_doc_generation   = host_active_doc_generation;
    sh->host.notify_chapter_ready    = host_notify_chapter_ready;
    sh->host.notify_chapter_updated  = host_notify_chapter_updated;
    sh->host.host_ctx                = sh;
    sh->host.notify_chapter_ready_at = host_notify_chapter_ready_at;

    *out_shell = sh;
    return IKB_OK;
}

void ibr_shell_destroy(ibr_shell_t *sh) {
    if (sh == NULL) {
        return;
    }

    /* Phase 1 (P0-1): Cancel in-flight tasks & stop new work on all providers
     * BEFORE any wait, while keeping sources & contexts alive. */
    for (uint32_t i = 0u; i < sh->provider_count; i++) {
        if (sh->providers[i].prov != NULL
            && sh->providers[i].prov->prepare_shutdown != NULL) {
            sh->providers[i].prov->prepare_shutdown(sh->providers[i].ctx);
        }
    }

    /* Phase 2: Invalidate doc_gen, close chapters & session, call on_close_doc. */
    shell_close_active_reader(sh);

    /* Phase 3: Wait for already-cancelled background tasks to exit. */
    shell_quiesce_all_tasks(sh);

    /* Phase 4: Release provider resources after sessions & tasks are idle. */
    for (uint32_t i = 0u; i < sh->provider_count; i++) {
        if (sh->providers[i].prov != NULL && sh->providers[i].prov->shutdown != NULL) {
            sh->providers[i].prov->shutdown(sh->providers[i].ctx);
        }
        sh->providers[i].prov = NULL;
        sh->providers[i].ctx  = NULL;
    }
    sh->provider_count = 0u;

    /* Phase 5: Safety quiesce & free shell memory. */
    shell_quiesce_all_tasks(sh);
    shell_free_prerender_buffers(sh);

    ibr_pal_t pal = sh->pal;
    shell_large_free(&pal, sh->work_fb.pixels);
    shell_fast_free(&pal, sh->books_dir_copy);
    shell_fast_free(&pal, sh->cache_dir_copy);
    shell_fast_free(&pal, sh);
}

ikb_err_t ibr_shell_add_provider(ibr_shell_t *sh,
                                 const ibr_provider_t *provider,
                                 void **out_provider_ctx) {
    if (out_provider_ctx != NULL) {
        *out_provider_ctx = NULL;
    }
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ikb_err_t abi_err = ibr_provider_validate_abi(provider);
    if (abi_err != IKB_OK) {
        return abi_err;
    }
    if (sh->provider_count >= IBR_SHELL_MAX_PROVIDERS) {
        return IKB_ERR_LIMIT;
    }

    void *pctx = NULL;
    ikb_err_t err = provider->init(&pctx, &sh->host);
    if (err != IKB_OK) {
        return err;
    }

    uint32_t idx = sh->provider_count++;
    sh->providers[idx].prov = provider;
    sh->providers[idx].ctx  = pctx;
    if (idx == 0u) {
        sh->active_prov = 0u;
    }
    sh->needs_redraw = true;
    if (out_provider_ctx != NULL) {
        *out_provider_ctx = pctx;
    }
    return IKB_OK;
}

ikb_err_t ibr_shell_remove_provider(ibr_shell_t *sh,
                                    const ibr_provider_t *provider) {
    if (sh == NULL || provider == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    uint32_t found = UINT32_MAX;
    for (uint32_t i = 0u; i < sh->provider_count; i++) {
        if (sh->providers[i].prov == provider) {
            found = i;
            break;
        }
    }
    if (found == UINT32_MAX) {
        return IKB_ERR_NOT_FOUND;
    }

    bool removed_active = (sh->active_prov == found);

    /* Phase 1 (P0-1): Cancel ONLY target provider BEFORE any wait!
     * Must NOT disturb other mounted providers. */
    if (provider->prepare_shutdown != NULL) {
        provider->prepare_shutdown(sh->providers[found].ctx);
    }

    /* Phase 2: Close active reader session if owned by target provider. */
    if (removed_active && sh->in_reader) {
        shell_close_active_reader(sh);
    }

    /* Phase 3: Wait for cancelled tasks to finish. */
    shell_quiesce_all_tasks(sh);

    /* Phase 4: Shutdown target provider & release its resources. */
    if (provider->shutdown != NULL) {
        provider->shutdown(sh->providers[found].ctx);
    }

    /* Phase 5: Safety quiesce & compact providers[]. */
    shell_quiesce_all_tasks(sh);

    for (uint32_t i = found; i + 1u < sh->provider_count; i++) {
        sh->providers[i]            = sh->providers[i + 1u];
        sh->has_saved_shelf[i]      = sh->has_saved_shelf[i + 1u];
        sh->saved_shelf_sig[i]      = sh->saved_shelf_sig[i + 1u];
        sh->saved_shelf_selected[i] = sh->saved_shelf_selected[i + 1u];
    }
    sh->provider_count--;
    memset(&sh->providers[sh->provider_count], 0, sizeof(sh->providers[0]));
    sh->has_saved_shelf[sh->provider_count]      = false;
    sh->saved_shelf_sig[sh->provider_count]      = 0ull;
    sh->saved_shelf_selected[sh->provider_count] = 0u;

    if (sh->provider_count == 0u) {
        sh->active_prov = 0u;
    } else if (removed_active) {
        if (sh->active_prov >= sh->provider_count) {
            sh->active_prov = 0u;
        }
    } else if (found < sh->active_prov) {
        sh->active_prov--;
    }

    if (removed_active) {
        memset(&sh->cur_view, 0, sizeof(sh->cur_view));
        sh->has_last_view       = false;
        sh->last_list_was_shelf = false;
        sh->list_selected       = 0u;
        sh->list_page           = 0u;
        sh->list_focus_toolbar  = false;
        sh->list_toolbar_focus  = 0u;
    }
    sh->force_full_clean = true;
    sh->needs_redraw     = true;
    return IKB_OK;
}

ikb_err_t ibr_shell_switch_provider(ibr_shell_t *sh, uint32_t provider_index) {
    if (sh == NULL || provider_index >= sh->provider_count) {
        return IKB_ERR_INVALID_ARG;
    }
    if (provider_index == sh->active_prov) {
        return IKB_OK;
    }
    if (sh->has_last_view && sh->last_view_kind == IBR_VIEW_LIST
        && sh->last_list_was_shelf
        && sh->active_prov < IBR_SHELL_MAX_PROVIDERS) {
        sh->has_saved_shelf[sh->active_prov]      = true;
        sh->saved_shelf_sig[sh->active_prov]      = sh->active_list_sig;
        sh->saved_shelf_selected[sh->active_prov] = sh->list_selected;
    }
    if (sh->in_reader) {
        shell_close_active_reader(sh);
    }
    sh->active_prov         = provider_index;
    sh->has_last_view       = false;
    sh->last_list_was_shelf = false;
    sh->list_selected       = 0u;
    sh->list_page           = 0u;
    sh->list_focus_toolbar  = false;
    sh->list_toolbar_focus  = 0u;
    sh->modal_last_count    = 0u;
    sh->force_full_clean    = true;
    sh->needs_redraw        = true;
    return IKB_OK;
}

uint32_t ibr_shell_provider_count(const ibr_shell_t *sh) {
    return (sh != NULL) ? sh->provider_count : 0u;
}

void *ibr_shell_provider_ctx(const ibr_shell_t *sh, uint32_t provider_index) {
    if (sh == NULL || provider_index >= sh->provider_count) {
        return NULL;
    }
    return sh->providers[provider_index].ctx;
}

const ibr_host_t *ibr_shell_host(const ibr_shell_t *sh) {
    return (sh != NULL) ? &sh->host : NULL;
}

/* Suspend ordering:
 * 1) provider->suspend(ctx) on all mounted providers;
 * 2) pal->task.wait_idle(ctx);
 * 3) pal->fs.detach_all(ctx) -> zero open FILE* handles! */
void ibr_shell_suspend(ibr_shell_t *sh) {
    if (sh == NULL || sh->suspended) {
        return;
    }
    shell_quiesce_prerender(sh);
    sh->suspended = true;

    for (uint32_t i = 0u; i < sh->provider_count; i++) {
        if (sh->providers[i].prov != NULL && sh->providers[i].prov->suspend != NULL) {
            sh->providers[i].prov->suspend(sh->providers[i].ctx);
        }
    }
    shell_quiesce_all_tasks(sh);
    if (sh->pal.fs.detach_all != NULL) {
        sh->pal.fs.detach_all(sh->pal.fs.ctx);
    }
}

/* Resume ordering (fail-closed mount guard):
 * 1) pal->fs.reattach_all(ctx); on failure stay suspended and return error
 *    immediately without invoking provider->resume() or reading storage;
 * 2) clear suspended state and schedule full clean redraw;
 * 3) provider->resume(ctx) on every mounted provider (may immediately check
 *    reattached storage and notify_chapter_ready / notify_chapter_ready_at);
 * 4) redraw active view seamlessly. */
ikb_err_t ibr_shell_resume(ibr_shell_t *sh) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (!sh->suspended) {
        return IKB_OK;
    }
    if (sh->pal.fs.reattach_all != NULL) {
        ikb_err_t err = sh->pal.fs.reattach_all(sh->pal.fs.ctx);
        if (err != IKB_OK) {
            return err;
        }
    }
    sh->suspended        = false;
    sh->last_turn_us     = shell_now_us(sh);
    sh->force_full_clean = true;
    sh->needs_redraw     = true;
    for (uint32_t i = 0u; i < sh->provider_count; i++) {
        if (sh->providers[i].prov != NULL && sh->providers[i].prov->resume != NULL) {
            sh->providers[i].prov->resume(sh->providers[i].ctx);
        }
    }
    return ibr_shell_present_if_needed(sh);
}

ikb_err_t ibr_shell_poll_providers(ibr_shell_t *sh) {
    if (sh == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (sh->suspended) {
        return IKB_OK;
    }
    shell_quiesce_prerender(sh);
    for (uint32_t i = 0u; i < sh->provider_count; i++) {
        if (sh->providers[i].prov != NULL && sh->providers[i].prov->on_poll != NULL) {
            sh->providers[i].prov->on_poll(sh->providers[i].ctx);
        }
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
    if (sh->suspended) {
        return IKB_OK;
    }

    shell_quiesce_prerender(sh);

    if (evt->type == IBR_EVT_WAKE) {
        return ibr_shell_poll_providers(sh);
    }

    /* Ensure cur_view is synced before hit-testing or key dispatch */
    ikb_err_t err = shell_sync_provider_view(sh);
    if (err != IKB_OK) {
        return err;
    }

    if (sh->cur_view.kind == IBR_VIEW_READER && sh->in_reader) {
        if (evt->type == IBR_EVT_KEY) {
            handle_reader_key(sh, evt->key);
        } else if (evt->type == IBR_EVT_TAP) {
            handle_reader_tap(sh, evt->x, evt->y);
        }
    } else if (sh->cur_view.kind == IBR_VIEW_MODAL) {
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
    if (sh == NULL || size_px < IBR_SHELL_MIN_FONT_PX || size_px > IBR_SHELL_MAX_FONT_PX) {
        return IKB_ERR_INVALID_ARG;
    }
    shell_quiesce_prerender(sh);
    sh->font_size_px = size_px;
    if (sh->in_reader && sh->session.active) {
        ikb_err_t err = rd_session_set_font_size(&sh->session, size_px);
        if (err != IKB_OK) {
            return err;
        }
        sh->layout_epoch++;
        shell_invalidate_prerender(sh);
        sh->needs_redraw = true;
    }
    return IKB_OK;
}

uint16_t ibr_shell_get_font_size(const ibr_shell_t *sh) {
    return (sh != NULL) ? sh->font_size_px : 0u;
}

ikb_err_t ibr_shell_set_image_mode(ibr_shell_t *sh, uint8_t image_mode) {
    if (sh == NULL || image_mode > (uint8_t)RD_IMAGE_HIDDEN) {
        return IKB_ERR_INVALID_ARG;
    }
    shell_quiesce_prerender(sh);
    sh->image_mode = image_mode;
    if (sh->in_reader && sh->session.active) {
        ikb_err_t err = rd_session_set_image_mode(&sh->session, image_mode);
        if (err != IKB_OK) {
            return err;
        }
        sh->layout_epoch++;
        shell_invalidate_prerender(sh);
        sh->needs_redraw = true;
    }
    return IKB_OK;
}

uint8_t ibr_shell_get_image_mode(const ibr_shell_t *sh) {
    return (sh != NULL) ? sh->image_mode : 0u;
}

ibr_view_kind_t ibr_shell_active_view_kind(const ibr_shell_t *sh) {
    return (sh != NULL) ? sh->cur_view.kind : IBR_VIEW_LIST;
}

const rd_session_t *ibr_shell_reader_session(const ibr_shell_t *sh) {
    if (sh == NULL || !sh->in_reader || !sh->session.active) {
        return NULL;
    }
    return &sh->session;
}

void ibr_shell_get_stats(const ibr_shell_t *sh, ibr_shell_stats_t *out_stats) {
    if (out_stats == NULL) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    if (sh == NULL) {
        return;
    }
    out_stats->provider_count              = sh->provider_count;
    out_stats->active_provider_index       = sh->active_prov;
    out_stats->active_doc_generation       = sh->in_reader ? sh->active_doc_gen : 0ull;
    out_stats->total_docs_opened           = sh->next_doc_gen;
    out_stats->stale_notifications_dropped = sh->stale_notifications_dropped;
    out_stats->chapter_reloads_ok          = sh->chapter_reloads_ok;
    out_stats->chapter_reloads_failed      = sh->chapter_reloads_failed;
    out_stats->prerender_hits              = sh->prerender_hits;
    out_stats->prerender_jobs_done         = atomic_load_explicit(&sh->prerender_jobs_done,
                                                                  memory_order_relaxed);
    out_stats->last_reload_err             = sh->last_reload_err;
    out_stats->in_reader                   = sh->in_reader;
    out_stats->sheet_open                  = (sh->sheet_mode != IBR_SHEET_CLOSED);
    out_stats->suspended                   = sh->suspended;
}
