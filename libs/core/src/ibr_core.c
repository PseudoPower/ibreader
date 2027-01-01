#include "ibr_core/ibr_core.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ikb/ikb_codec.h"

#define IBR_CORE_PRERENDER_SLOTS       3u
#define IBR_CORE_PRERENDER_MIN_HEADROOM (256u * 1024u)
#define IBR_CORE_MAX_CONF_BYTES         4096u

typedef struct {
    bool            allocated;
    bool            valid;
    bool            queued;
    uint64_t        doc_gen;
    uint32_t        layout_epoch;
    uint32_t        chapter_index;
    uint32_t        page_index;
    ikb_pixel_fmt_t fmt;
    rd_fb_t         fb;
    size_t          buf_bytes;
} ibr_core_prerender_slot_t;

typedef struct {
    const ibr_provider_t *prov;
    void                 *ctx;
} ibr_core_mounted_prov_t;

struct ibr_core_s {
    ibr_pal_t               pal;
    ibr_host_t              host;
    ibr_display_caps_t      caps;
    char                   *books_dir_copy;
    char                   *cache_dir_copy;
    char                   *config_path_copy;

    ibr_core_mounted_prov_t providers[IBR_CORE_MAX_PROVIDERS];
    uint32_t                provider_count;
    uint32_t                active_prov;

    /* Primary software framebuffer sized to reader viewport / display */
    rd_fb_t                 work_fb;
    size_t                  work_fb_bytes;
    uint16_t                reader_vp_w;
    uint16_t                reader_vp_h;
    uint16_t                reader_bottom_reserve;

    /* Cached view descriptor & scratch structs (kept off stack for <512B frame) */
    ibr_view_desc_t         cur_view;
    rd_session_cfg_t        scratch_scfg;
    rd_layout_cfg_t         scratch_lcfg;
    rd_page_info_t          scratch_pinfo;

    /* List navigation state & primary shelf selection memory */
    bool                    has_last_view;
    ibr_view_kind_t         last_view_kind;
    bool                    last_list_was_shelf;
    bool                    last_sync_changed_list;
    uint64_t                active_list_sig;
    bool                    has_saved_shelf[IBR_CORE_MAX_PROVIDERS];
    uint64_t                saved_shelf_sig[IBR_CORE_MAX_PROVIDERS];
    uint32_t                saved_shelf_selected[IBR_CORE_MAX_PROVIDERS];
    uint32_t                list_selected;
    uint32_t                list_page;

    /* Active reading session & monotonic doc_generation state */
    bool                    in_reader;
    rd_session_t            session;
    ibr_doc_hooks_t         doc_hooks;
    bool                    has_doc_hooks;
    void                   *doc_ctx;
    void                   *doc_source_ctx;
    uint64_t                provider_doc_token;
    uint64_t                next_doc_gen;
    uint64_t                active_doc_gen;
    uint32_t                layout_epoch;
    uint64_t                last_turn_us;
    uint32_t                prefetched_for_chapter;
    uint8_t                 prefetch_stage;
    ibr_reader_prefs_t      prefs;
    void                  (*on_prefs_changed)(void *ctx, const ibr_reader_prefs_t *prefs);
    void                   *prefs_ctx;
    uint16_t                full_refresh_interval;
    uint16_t                ui_fast_streak;

    /* Background -1 / +1 / +2 / next-chapter page framebuffer pre-render pool */
    bool                    enable_prerender;
    bool                    prerender_busy;
    bool                    prerender_warm_next;
    ibr_core_prerender_slot_t prerender[IBR_CORE_PRERENDER_SLOTS];

    /* Lifecycle & telemetry counters */
    bool                    suspended;
    bool                    needs_redraw;
    bool                    force_full_clean;
    uint32_t                stale_notifications_dropped;
    uint32_t                chapter_reloads_ok;
    uint32_t                chapter_reloads_failed;
    uint32_t                prerender_hits;
    _Atomic uint32_t        prerender_jobs_done;
    _Atomic bool            prerender_running; /* batch submitted and not yet finished */
    _Atomic bool            prerender_cancel;  /* worker stops at the next page boundary */
    ikb_err_t               last_reload_err;
};

/* -------------------------------------------------------------------------
 * Allocator & Clock Helpers
 * ------------------------------------------------------------------------- */
static void *core_fast_alloc(const ibr_pal_t *pal, size_t sz) {
    if (pal != NULL && pal->fast_alloc.alloc != NULL) {
        return pal->fast_alloc.alloc(pal->fast_alloc.ctx, sz);
    }
    return NULL;
}

static void core_fast_free(const ibr_pal_t *pal, void *ptr) {
    if (ptr != NULL && pal != NULL && pal->fast_alloc.free != NULL) {
        pal->fast_alloc.free(pal->fast_alloc.ctx, ptr);
    }
}

static void *core_large_alloc(const ibr_pal_t *pal, size_t sz) {
    if (pal != NULL && pal->large_alloc.alloc != NULL) {
        return pal->large_alloc.alloc(pal->large_alloc.ctx, sz);
    }
    return NULL;
}

static void core_large_free(const ibr_pal_t *pal, void *ptr) {
    if (ptr != NULL && pal != NULL && pal->large_alloc.free != NULL) {
        pal->large_alloc.free(pal->large_alloc.ctx, ptr);
    }
}

static char *core_dup_str(const ibr_pal_t *pal, const char *s) {
    if (s == NULL) {
        return NULL;
    }
    size_t n = strlen(s) + 1u;
    char *out = (char *)core_fast_alloc(pal, n);
    if (out != NULL) {
        memcpy(out, s, n);
    }
    return out;
}

static uint64_t core_now_us(const ibr_core_t *c) {
    if (c->pal.task.clock_us != NULL) {
        return c->pal.task.clock_us(c->pal.task.ctx);
    }
    return 0ull;
}

static void core_quiesce_prerender(ibr_core_t *c) {
    if (c == NULL) {
        return;
    }
    if (c->pal.task.wait_prerender != NULL) {
        c->pal.task.wait_prerender(c->pal.task.ctx);
    } else if (c->pal.task.wait_idle != NULL) {
        c->pal.task.wait_idle(c->pal.task.ctx);
    }
    atomic_store_explicit(&c->prerender_running, false, memory_order_release);
    c->prerender_busy = false;
}

/* Like core_quiesce_prerender(), but asks the worker to drop the remaining
 * queued pages so the caller waits for at most one in-flight page raster.
 * Used on interactive paths (page turns, re-render) where the queued batch is
 * about to be superseded anyway. */
static void core_cancel_prerender(ibr_core_t *c) {
    if (c == NULL) {
        return;
    }
    atomic_store_explicit(&c->prerender_cancel, true, memory_order_release);
    core_quiesce_prerender(c);
    c->prerender_warm_next = false;
    for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
        c->prerender[i].queued = false; /* dropped slots stay invalid */
    }
    atomic_store_explicit(&c->prerender_cancel, false, memory_order_release);
}

static void core_quiesce_all_tasks(ibr_core_t *c) {
    if (c == NULL) {
        return;
    }
    if (c->pal.task.wait_idle != NULL) {
        c->pal.task.wait_idle(c->pal.task.ctx);
    } else if (c->pal.task.wait_prerender != NULL) {
        c->pal.task.wait_prerender(c->pal.task.ctx);
    }
    c->prerender_busy = false;
}

static void core_invalidate_prerender(ibr_core_t *c) {
    c->prerender_warm_next = false;
    for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
        c->prerender[i].valid  = false;
        c->prerender[i].queued = false;
    }
}

static void core_invalidate_prerender_except_chapter(ibr_core_t *c, uint32_t keep_ch) {
    c->prerender_warm_next = false;
    for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
        c->prerender[i].queued = false;
        if (!c->prerender[i].valid || c->prerender[i].chapter_index != keep_ch) {
            c->prerender[i].valid = false;
        }
    }
}

static void core_free_prerender_buffers(ibr_core_t *c) {
    core_quiesce_prerender(c);
    for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
        if (c->prerender[i].allocated && c->prerender[i].fb.pixels != NULL) {
            core_large_free(&c->pal, c->prerender[i].fb.pixels);
        }
        memset(&c->prerender[i], 0, sizeof(c->prerender[i]));
    }
}

/* -------------------------------------------------------------------------
 * Layout Configuration Builder (maps ibr_reader_prefs_t -> rd_layout_cfg_t)
 * ------------------------------------------------------------------------- */
static void core_build_layout_cfg(const ibr_core_t *c, rd_layout_cfg_t *out) {
    rd_layout_cfg_default(out);
    uint16_t vw = (c->reader_vp_w > 0u) ? c->reader_vp_w : c->caps.width;
    uint16_t vh = (c->reader_vp_h > 0u) ? c->reader_vp_h : c->caps.height;
    out->viewport_w   = vw;
    out->viewport_h   = vh;
    out->base_size_px = c->prefs.font_size_px;
    out->image_mode   = c->prefs.image_mode;
    out->indent_em    = c->prefs.indent_enabled ? 2u : 0u;
    out->justify      = c->prefs.justify_enabled;

    /* Line spacing preset (balanced for E-Ink: ~0% / 12% / 25% / 40% of line height)
     * or explicit pixel override from ibreader.conf. */
    if (c->prefs.line_gap_px >= 0) {
        out->line_gap = c->prefs.line_gap_px;
    } else {
        switch (c->prefs.line_gap_preset) {
            case 0u:
                out->line_gap = 0;
                break;
            case 2u:
                out->line_gap = (int16_t)((c->prefs.font_size_px * 33u + 50u) / 100u);
                break;
            case 3u:
                out->line_gap = (int16_t)((c->prefs.font_size_px * 54u + 50u) / 100u);
                break;
            default:
                out->line_gap = (int16_t)((c->prefs.font_size_px * 15u + 50u) / 100u);
                break;
        }
    }

    /* Paragraph gap preset (extra gap on top of line_gap: ~0 / 20 / 36 / 56 px at 48 px)
     * or explicit pixel override from ibreader.conf. */
    if (c->prefs.para_gap_px >= 0) {
        out->para_gap = c->prefs.para_gap_px;
    } else {
        switch (c->prefs.para_gap_preset) {
            case 0u:
                out->para_gap = 0;
                break;
            case 2u:
                out->para_gap = (int16_t)((c->prefs.font_size_px * 75u + 50u) / 100u);
                break;
            case 3u:
                out->para_gap = (int16_t)((c->prefs.font_size_px * 117u + 50u) / 100u);
                break;
            default:
                out->para_gap = (int16_t)((c->prefs.font_size_px * 42u + 50u) / 100u);
                break;
        }
    }

    /* Margin preset (470+: 16/24/40/56 H, 16/20/32/44 V) or explicit pixel override. */
    uint16_t mx = 24u;
    uint16_t my = 20u;
    switch (c->prefs.margin_preset) {
        case 0u:
            mx = (vw < 480u) ? 10u : 16u;
            my = (vh < 800u) ? 12u : 16u;
            break;
        case 2u:
            mx = (vw < 480u) ? 26u : 40u;
            my = (vh < 800u) ? 24u : 32u;
            break;
        case 3u:
            mx = (vw < 480u) ? 36u : 56u;
            my = (vh < 800u) ? 32u : 44u;
            break;
        default:
            mx = (vw < 480u) ? 16u : 24u;
            my = (vh < 800u) ? 16u : 20u;
            break;
    }
    if (c->prefs.margin_h_px >= 0) {
        mx = (uint16_t)c->prefs.margin_h_px;
    }
    if (c->prefs.margin_v_px >= 0) {
        my = (uint16_t)c->prefs.margin_v_px;
    }
    out->margin_left   = mx;
    out->margin_right  = mx;
    out->margin_top    = my;
    out->margin_bottom = my;
    if (out->margin_bottom < c->reader_bottom_reserve) {
        out->margin_bottom = c->reader_bottom_reserve;
    }
    out->cjk_latin_gap = c->prefs.cjk_latin_gap_px;
}

/* -------------------------------------------------------------------------
 * Background -1 / +1 / +2 & Next-Chapter Page Pre-Render Pool
 * ------------------------------------------------------------------------- */
static void core_prerender_worker_fn(void *arg) {
    ibr_core_t *c = (ibr_core_t *)arg;
    if (c == NULL) {
        return;
    }
    if (!c->in_reader || !c->session.active
        || c->session.cur.missing || c->suspended) {
        c->prerender_warm_next = false;
        for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
            c->prerender[i].queued = false;
        }
        atomic_store_explicit(&c->prerender_running, false, memory_order_release);
        return;
    }
    const rd_image_decoder_t *dec = c->session.has_image_decoder
                                  ? &c->session.image_decoder
                                  : NULL;
    uint32_t cur_ch = c->session.cur.chapter_index;

    /* Pass 1: raster current-chapter pages first so intra-chapter turns are never delayed. */
    for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
        ibr_core_prerender_slot_t *sl = &c->prerender[i];
        if (!sl->allocated || !sl->queued || sl->chapter_index != cur_ch) {
            continue;
        }
        sl->queued = false;
        if (atomic_load_explicit(&c->prerender_cancel, memory_order_acquire)) {
            sl->valid = false;
            continue;
        }
        if (sl->doc_gen != c->active_doc_gen
            || sl->layout_epoch != c->layout_epoch
            || sl->page_index >= c->session.cur.layout.page_count) {
            sl->valid = false;
            continue;
        }
        uint32_t img_us = 0u;
        ikb_err_t err = rd_raster_page(&c->session.cur.layout,
                                       sl->page_index,
                                       &c->session.cur.reader,
                                       &c->session.font,
                                       dec,
                                       &c->session.image_cache,
                                       &c->session.scratch_alloc,
                                       &sl->fb,
                                       &img_us,
                                       c->session.clock_fn,
                                       c->session.clock_ctx);
        sl->valid = (err == IKB_OK);
        if (sl->valid) {
            (void)atomic_fetch_add_explicit(&c->prerender_jobs_done, 1u,
                                            memory_order_relaxed);
        }
    }

    /* Pass 2: warm already-cached next chapter layout into session.next_cache. */
    bool warm_next = c->prerender_warm_next;
    c->prerender_warm_next = false;
    if (warm_next && !atomic_load_explicit(&c->prerender_cancel, memory_order_acquire)) {
        (void)rd_session_warm_next_chapter(&c->session);
    }

    /* Pass 3: raster queued next-chapter entry page (page 0) using NULL image_cache
     * so current chapter's decoded image LRU cache is never disturbed. */
    for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
        ibr_core_prerender_slot_t *sl = &c->prerender[i];
        if (!sl->allocated || !sl->queued) {
            continue;
        }
        sl->queued = false;
        if (atomic_load_explicit(&c->prerender_cancel, memory_order_acquire)) {
            sl->valid = false;
            continue;
        }
        if (sl->doc_gen != c->active_doc_gen
            || sl->layout_epoch != c->layout_epoch
            || sl->chapter_index != cur_ch + 1u
            || !c->session.next_cache.valid
            || c->session.next_cache.missing
            || c->session.next_cache.chapter_index != sl->chapter_index
            || sl->page_index >= c->session.next_cache.layout.page_count) {
            sl->valid = false;
            continue;
        }
        uint32_t img_us = 0u;
        ikb_err_t err = rd_raster_page(&c->session.next_cache.layout,
                                       sl->page_index,
                                       &c->session.next_cache.reader,
                                       &c->session.font,
                                       dec,
                                       NULL,
                                       &c->session.scratch_alloc,
                                       &sl->fb,
                                       &img_us,
                                       c->session.clock_fn,
                                       c->session.clock_ctx);
        sl->valid = (err == IKB_OK);
        if (sl->valid) {
            (void)atomic_fetch_add_explicit(&c->prerender_jobs_done, 1u,
                                            memory_order_relaxed);
        }
    }
    atomic_store_explicit(&c->prerender_running, false, memory_order_release);
}

static const ibr_core_prerender_slot_t *core_find_prerender_hit(const ibr_core_t *c,
                                                                uint32_t ch_idx,
                                                                uint32_t page_idx) {
    for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
        const ibr_core_prerender_slot_t *sl = &c->prerender[i];
        if (sl->allocated && sl->valid
            && sl->doc_gen == c->active_doc_gen
            && sl->layout_epoch == c->layout_epoch
            && sl->chapter_index == ch_idx
            && sl->page_index == page_idx
            && sl->fmt == c->work_fb.fmt
            && sl->fb.width == c->work_fb.width
            && sl->fb.height == c->work_fb.height) {
            return sl;
        }
    }
    return NULL;
}

static void core_schedule_prerender(ibr_core_t *c) {
    if (!c->enable_prerender || c->suspended || !c->in_reader
        || !c->session.active || c->session.cur.missing
        || c->pal.task.submit_prerender == NULL
        || c->work_fb.pixels == NULL) {
        return;
    }
    if (atomic_load_explicit(&c->prerender_running, memory_order_acquire)) {
        return;
    }

    uint32_t pcnt = c->session.cur.layout.page_count;
    uint32_t cur  = c->session.cur_page;
    uint32_t ch   = c->session.cur.chapter_index;
    if (pcnt == 0u) {
        return;
    }

    uint32_t target_ch[IBR_CORE_PRERENDER_SLOTS];
    uint32_t target_pg[IBR_CORE_PRERENDER_SLOTS];
    uint32_t tcnt = 0u;
    bool want_warm_next = false;

    if (cur + 1u < pcnt) {
        target_ch[tcnt] = ch;
        target_pg[tcnt] = cur + 1u;
        tcnt++;
    }
    if (cur + 2u < pcnt) {
        target_ch[tcnt] = ch;
        target_pg[tcnt] = cur + 2u;
        tcnt++;
    }
    if (c->prefs.prefetch_next
        && ch + 1u < c->session.chapter_count
        && (pcnt <= 2u || cur + 2u >= pcnt)) {
        bool next_local = false;
        if (c->session.next_cache.valid && !c->session.next_cache.missing
            && c->session.next_cache.chapter_index == ch + 1u) {
            next_local = true;
        } else if (c->session.source.chapter_meta != NULL) {
            rd_chapter_meta_t nmeta;
            if (c->session.source.chapter_meta(c->session.source.ctx, ch + 1u, &nmeta) == IKB_OK
                && !nmeta.missing) {
                next_local = true;
            }
        }
        if (next_local) {
            bool headroom_ok = true;
            if (c->pal.large_free_bytes != NULL) {
                size_t free_b = c->pal.large_free_bytes(c->pal.mem_ctx);
                if (free_b < c->work_fb_bytes + IBR_CORE_PRERENDER_MIN_HEADROOM) {
                    headroom_ok = false;
                }
            }
            if (headroom_ok) {
                if (!c->session.next_cache.valid || c->session.next_cache.missing
                    || c->session.next_cache.chapter_index != ch + 1u) {
                    want_warm_next = true;
                }
                if (tcnt < IBR_CORE_PRERENDER_SLOTS) {
                    target_ch[tcnt] = ch + 1u;
                    target_pg[tcnt] = 0u;
                    tcnt++;
                }
            }
        }
    }
    if (cur > 0u && tcnt < IBR_CORE_PRERENDER_SLOTS) {
        target_ch[tcnt] = ch;
        target_pg[tcnt] = cur - 1u;
        tcnt++;
    }
    if (tcnt == 0u && !want_warm_next) {
        return;
    }

    bool any_queued = false;
    for (uint32_t t = 0u; t < tcnt; t++) {
        uint32_t want_c = target_ch[t];
        uint32_t want_p = target_pg[t];
        if (core_find_prerender_hit(c, want_c, want_p) != NULL) {
            continue;
        }

        int32_t chosen = -1;
        for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
            const ibr_core_prerender_slot_t *sl = &c->prerender[i];
            if (!sl->valid && !sl->queued) {
                chosen = (int32_t)i;
                break;
            }
        }
        if (chosen < 0) {
            for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
                const ibr_core_prerender_slot_t *sl = &c->prerender[i];
                bool keep = false;
                for (uint32_t k = 0u; k < tcnt; k++) {
                    if (sl->valid && sl->doc_gen == c->active_doc_gen
                        && sl->layout_epoch == c->layout_epoch
                        && sl->chapter_index == target_ch[k]
                        && sl->page_index == target_pg[k]) {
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

        ibr_core_prerender_slot_t *sl = &c->prerender[(uint32_t)chosen];
        if (!sl->allocated || sl->buf_bytes < c->work_fb_bytes) {
            if (sl->allocated && sl->fb.pixels != NULL) {
                core_large_free(&c->pal, sl->fb.pixels);
                sl->allocated = false;
                sl->fb.pixels = NULL;
                sl->buf_bytes = 0u;
            }
            size_t need = c->work_fb_bytes;
            if (c->pal.large_free_bytes != NULL) {
                size_t free_b = c->pal.large_free_bytes(c->pal.mem_ctx);
                if (free_b < need + IBR_CORE_PRERENDER_MIN_HEADROOM) {
                    continue;
                }
            }
            uint8_t *buf = (uint8_t *)core_large_alloc(&c->pal, need);
            if (buf == NULL) {
                continue;
            }
            sl->allocated = true;
            sl->buf_bytes = need;
            sl->fb        = c->work_fb;
            sl->fb.pixels = buf;
        } else {
            uint8_t *saved = sl->fb.pixels;
            sl->fb         = c->work_fb;
            sl->fb.pixels  = saved;
        }

        sl->valid         = false;
        sl->queued        = true;
        sl->doc_gen       = c->active_doc_gen;
        sl->layout_epoch  = c->layout_epoch;
        sl->chapter_index = want_c;
        sl->page_index    = want_p;
        sl->fmt           = c->work_fb.fmt;
        any_queued        = true;
    }

    if (any_queued || want_warm_next) {
        c->prerender_warm_next = want_warm_next;
        c->prerender_busy      = true;
        atomic_store_explicit(&c->prerender_running, true, memory_order_release);
        if (c->pal.task.submit_prerender(c->pal.task.ctx,
                                         core_prerender_worker_fn, c) != IKB_OK) {
            atomic_store_explicit(&c->prerender_running, false, memory_order_release);
            c->prerender_busy      = false;
            c->prerender_warm_next = false;
            for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
                c->prerender[i].queued = false;
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * Reader Document Hooks & Strict Lifecycle Ordering
 * ------------------------------------------------------------------------- */
static void on_session_missing_chapter(void *ctx, uint32_t chapter_index,
                                       uint32_t chapter_uid) {
    ibr_core_t *c = (ibr_core_t *)ctx;
    if (c != NULL && c->has_doc_hooks && c->doc_hooks.on_missing_chapter != NULL) {
        c->doc_hooks.on_missing_chapter(c->doc_ctx, chapter_index, chapter_uid);
    }
}

static void core_maybe_prefetch_next(ibr_core_t *c) {
    if (!c->prefs.prefetch_next || !c->has_doc_hooks
        || c->doc_hooks.on_prefetch_next == NULL
        || !c->in_reader || !c->session.active
        || !c->session.cur.valid || c->session.cur.missing) {
        return;
    }
    uint32_t cur_ch = c->session.cur.chapter_index;
    if (cur_ch + 1u >= c->session.chapter_count) {
        return;
    }
    uint32_t pcnt      = c->session.cur.layout.page_count;
    bool     near_end  = (pcnt <= 2u || c->session.cur_page + 2u >= pcnt);
    uint8_t  want_stg  = near_end ? 2u : 1u;
    if (c->prefetched_for_chapter != cur_ch) {
        c->prefetch_stage = 0u;
    }
    if (c->prefetch_stage < want_stg) {
        c->prefetched_for_chapter = cur_ch;
        c->prefetch_stage         = want_stg;
        uint32_t next_idx = cur_ch + 1u;
        uint32_t next_uid = c->session.chapter_uids[next_idx];
        c->doc_hooks.on_prefetch_next(c->doc_ctx, next_idx, next_uid);
    }
}

static void core_notify_reading_state(ibr_core_t *c, bool chapter_just_opened) {
    if (!c->in_reader || !c->session.active || !c->session.cur.valid
        || c->session.cur.missing) {
        return;
    }

    if (chapter_just_opened && c->has_doc_hooks && c->doc_hooks.on_chapter_opened != NULL) {
        c->doc_hooks.on_chapter_opened(c->doc_ctx,
                                       c->session.cur.chapter_uid,
                                       c->session.cur.view.flags);
    }

    uint64_t now_us = core_now_us(c);
    uint32_t delta_sec = 0u;
    if (c->last_turn_us > 0ull && now_us > c->last_turn_us) {
        uint64_t d = (now_us - c->last_turn_us) / 1000000ull;
        delta_sec = (d > 300ull) ? 300u : (uint32_t)d;
    }
    c->last_turn_us = now_us;

    if (c->has_doc_hooks && c->doc_hooks.on_position_changed != NULL) {
        rd_position_t pos;
        if (rd_session_get_position(&c->session, &pos) == IKB_OK) {
            uint32_t pcnt = c->session.cur.layout.page_count;
            c->doc_hooks.on_position_changed(c->doc_ctx,
                                             c->session.cur.chapter_index,
                                             pos,
                                             c->session.cur_page,
                                             pcnt,
                                             delta_sec);
        }
    }

    core_maybe_prefetch_next(c);
}

static void core_close_active_reader(ibr_core_t *c) {
    if (!c->in_reader) {
        return;
    }
    ibr_doc_hooks_t hooks = c->doc_hooks;
    bool has_hooks        = c->has_doc_hooks;
    void *dctx            = c->doc_ctx;

    core_quiesce_prerender(c);
    c->active_doc_gen = 0ull;
    c->layout_epoch++;
    core_free_prerender_buffers(c);

    if (c->session.active) {
        rd_session_close(&c->session);
    }

    c->in_reader          = false;
    c->has_doc_hooks      = false;
    c->doc_ctx            = NULL;
    c->doc_source_ctx     = NULL;
    c->provider_doc_token = 0ull;
    memset(&c->doc_hooks, 0, sizeof(c->doc_hooks));

    if (has_hooks && hooks.on_close_doc != NULL) {
        hooks.on_close_doc(dctx);
    }
}

static ikb_err_t core_open_reader_from_view(ibr_core_t *c) {
    const ibr_reader_doc_t *rdoc = &c->cur_view.reader;
    uint64_t gen = ++c->next_doc_gen;

    c->in_reader              = true;
    c->active_doc_gen         = gen;
    c->layout_epoch++;
    c->provider_doc_token     = rdoc->doc_generation;
    c->doc_ctx                = rdoc->doc_ctx;
    c->doc_source_ctx         = rdoc->source.ctx;
    c->has_doc_hooks          = (rdoc->hooks != NULL);
    c->prefetched_for_chapter = UINT32_MAX;
    c->prefetch_stage         = 0u;
    c->last_turn_us           = core_now_us(c);
    c->last_reload_err        = IKB_OK;

    if (rdoc->hooks != NULL) {
        c->doc_hooks = *rdoc->hooks;
    } else {
        memset(&c->doc_hooks, 0, sizeof(c->doc_hooks));
    }

    if (c->has_doc_hooks && c->doc_hooks.on_doc_opened != NULL) {
        c->doc_hooks.on_doc_opened(c->doc_ctx, gen);
    }

    rd_session_cfg_default(&c->scratch_scfg);
    c->scratch_scfg.source                = &rdoc->source;
    c->scratch_scfg.font                  = &c->pal.book_font;
    c->scratch_scfg.image_decoder         = &c->pal.image_decoder;
    c->scratch_scfg.alloc                 = &c->pal.large_alloc;
    c->scratch_scfg.scratch_alloc         = &c->pal.large_alloc;
    c->scratch_scfg.keep_adjacent_layouts = true;
    c->scratch_scfg.full_refresh_interval = c->full_refresh_interval;
    c->scratch_scfg.on_missing_chapter    = on_session_missing_chapter;
    c->scratch_scfg.missing_ctx           = c;
    c->scratch_scfg.clock_fn              = c->pal.task.clock_us;
    c->scratch_scfg.clock_ctx             = c->pal.task.ctx;

    core_build_layout_cfg(c, &c->scratch_scfg.layout_cfg);

    ikb_err_t err = rd_session_open(&c->session, &c->scratch_scfg, &rdoc->initial_pos);
    if (err != IKB_OK) {
        c->last_reload_err = err;
        core_close_active_reader(c);
        return err;
    }

    core_invalidate_prerender(c);
    core_notify_reading_state(c, true);
    c->force_full_clean = true;
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * List Signature & Primary Shelf Navigation Memory
 * ------------------------------------------------------------------------- */
static uint64_t fnv1a_mix_u64(uint64_t h, uint64_t v) {
    for (unsigned i = 0u; i < 8u; i++) {
        h ^= (v & 0xFFull);
        h *= 1099511628211ull;
        v >>= 8u;
    }
    return h;
}

static uint64_t core_compute_list_sig(const ibr_core_t *c) {
    const ibr_list_view_t *lv = &c->cur_view.list;
    uint64_t h = 14695981039346656037ull;
    h = fnv1a_mix_u64(h, (uint64_t)c->active_prov);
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

static void core_sync_list_navigation_state(ibr_core_t *c) {
    uint32_t pidx = (c->active_prov < IBR_CORE_MAX_PROVIDERS) ? c->active_prov : 0u;
    c->last_sync_changed_list = false;

    if (c->cur_view.kind != IBR_VIEW_LIST) {
        if (c->has_last_view && c->last_view_kind == IBR_VIEW_LIST
            && c->last_list_was_shelf) {
            c->has_saved_shelf[pidx]      = true;
            c->saved_shelf_sig[pidx]      = c->active_list_sig;
            c->saved_shelf_selected[pidx] = c->list_selected;
        }
        c->has_last_view  = true;
        c->last_view_kind = c->cur_view.kind;
        return;
    }

    const ibr_list_view_t *lv = &c->cur_view.list;
    uint64_t sig = core_compute_list_sig(c);
    bool is_primary_shelf = lv->with_covers
                         && (lv->toolbar_actions != NULL)
                         && (lv->toolbar_count > 0u);
    bool changed_list = (!c->has_last_view)
                     || (c->last_view_kind != IBR_VIEW_LIST)
                     || (c->active_list_sig != sig);

    if (changed_list) {
        c->last_sync_changed_list = true;
        if (c->has_last_view && c->last_view_kind == IBR_VIEW_LIST
            && c->last_list_was_shelf) {
            c->has_saved_shelf[pidx]      = true;
            c->saved_shelf_sig[pidx]      = c->active_list_sig;
            c->saved_shelf_selected[pidx] = c->list_selected;
        }

        if (is_primary_shelf && c->has_saved_shelf[pidx]
            && c->saved_shelf_sig[pidx] == sig) {
            uint32_t cnt = lv->item_count;
            uint32_t sel = c->saved_shelf_selected[pidx];
            if (cnt == 0u) {
                sel = 0u;
            } else if (sel >= cnt) {
                sel = cnt - 1u;
            }
            c->list_selected = sel;
            c->list_page     = sel / 5u;
        } else {
            c->list_selected = 0u;
            c->list_page     = 0u;
        }

        c->active_list_sig     = sig;
        c->last_list_was_shelf = is_primary_shelf;
    } else {
        uint32_t per_page = lv->with_covers ? 5u : 10u;
        if (lv->item_count == 0u) {
            c->list_selected = 0u;
            c->list_page     = 0u;
        } else if (c->list_selected >= lv->item_count) {
            c->list_selected = lv->item_count - 1u;
            c->list_page     = c->list_selected / per_page;
        }
        if (is_primary_shelf) {
            c->has_saved_shelf[pidx]      = true;
            c->saved_shelf_sig[pidx]      = sig;
            c->saved_shelf_selected[pidx] = c->list_selected;
        }
    }

    c->has_last_view  = true;
    c->last_view_kind = IBR_VIEW_LIST;
}

static ikb_err_t core_recover_failed_reader_open(ibr_core_t *c,
                                                 const ibr_core_mounted_prov_t *mp) {
    memset(&c->cur_view, 0, sizeof(c->cur_view));
    ikb_err_t err = mp->prov->describe_view(mp->ctx, &c->cur_view);
    if (err != IKB_OK) {
        return err;
    }
    if (c->cur_view.kind == IBR_VIEW_READER && mp->prov->on_back != NULL) {
        (void)mp->prov->on_back(mp->ctx);
        memset(&c->cur_view, 0, sizeof(c->cur_view));
        err = mp->prov->describe_view(mp->ctx, &c->cur_view);
        if (err != IKB_OK) {
            return err;
        }
    }
    if (c->cur_view.kind == IBR_VIEW_READER) {
        memset(&c->cur_view, 0, sizeof(c->cur_view));
        c->cur_view.kind         = IBR_VIEW_LIST;
        c->cur_view.list.heading = mp->prov->display_name;
    }
    core_sync_list_navigation_state(c);
    c->force_full_clean = true;
    c->needs_redraw     = true;
    return IKB_OK;
}

ikb_err_t ibr_core_sync_view(ibr_core_t *c) {
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (c->provider_count == 0u || c->active_prov >= c->provider_count) {
        memset(&c->cur_view, 0, sizeof(c->cur_view));
        c->cur_view.kind         = IBR_VIEW_LIST;
        c->cur_view.list.heading = "ibreader";
        if (c->in_reader) {
            core_close_active_reader(c);
        }
        core_sync_list_navigation_state(c);
        return IKB_OK;
    }

    const ibr_core_mounted_prov_t *mp = &c->providers[c->active_prov];
    memset(&c->cur_view, 0, sizeof(c->cur_view));
    ikb_err_t err = mp->prov->describe_view(mp->ctx, &c->cur_view);
    if (err != IKB_OK) {
        return err;
    }

    if (c->cur_view.kind == IBR_VIEW_READER) {
        core_sync_list_navigation_state(c);
        bool same_doc = c->in_reader
                     && c->session.active
                     && c->doc_ctx == c->cur_view.reader.doc_ctx
                     && c->doc_source_ctx == c->cur_view.reader.source.ctx
                     && (c->cur_view.reader.doc_generation == 0ull
                         || c->cur_view.reader.doc_generation == c->provider_doc_token);
        if (!same_doc) {
            if (c->in_reader) {
                core_close_active_reader(c);
                memset(&c->cur_view, 0, sizeof(c->cur_view));
                err = mp->prov->describe_view(mp->ctx, &c->cur_view);
                if (err != IKB_OK) {
                    return err;
                }
                if (c->cur_view.kind != IBR_VIEW_READER) {
                    core_sync_list_navigation_state(c);
                    c->force_full_clean = true;
                    return IKB_OK;
                }
            }
            if (core_open_reader_from_view(c) != IKB_OK) {
                return core_recover_failed_reader_open(c, mp);
            }
        }
        return IKB_OK;
    }

    if (c->in_reader) {
        core_close_active_reader(c);
        c->force_full_clean = true;
    }
    core_sync_list_navigation_state(c);
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * Host Callbacks Exposed to Providers (`ibr_host_t`)
 * ------------------------------------------------------------------------- */
static void host_request_redraw(void *host_ctx) {
    ibr_core_t *c = (ibr_core_t *)host_ctx;
    if (c != NULL) {
        c->needs_redraw = true;
    }
}

static uint64_t host_active_doc_generation(void *host_ctx) {
    const ibr_core_t *c = (const ibr_core_t *)host_ctx;
    return (c != NULL && c->in_reader) ? c->active_doc_gen : 0ull;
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

static ikb_err_t handle_chapter_notification(ibr_core_t *c, uint64_t doc_gen,
                                             uint32_t chapter_uid,
                                             bool override_anchor,
                                             uint32_t text_offset) {
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (!c->in_reader || !c->session.active || c->suspended
        || doc_gen == 0ull || doc_gen != c->active_doc_gen) {
        c->stale_notifications_dropped++;
        return IKB_ERR_ABORTED;
    }

    core_quiesce_prerender(c);

    if (c->session.cur.valid && c->session.cur.chapter_uid == chapter_uid) {
        uint32_t prev_anchor = c->session.anchor_offset;
        if (override_anchor) {
            c->session.anchor_offset = text_offset;
        }
        ikb_err_t rc = rd_session_reload_chapter(&c->session);
        if (rc == IKB_OK && c->session.cur.missing) {
            c->session.anchor_offset = prev_anchor;
            c->last_reload_err       = IKB_ERR_NOT_FOUND;
            c->chapter_reloads_failed++;
            return IKB_ERR_NOT_FOUND;
        }
        c->last_reload_err = rc;
        if (rc == IKB_OK) {
            c->chapter_reloads_ok++;
            c->layout_epoch++;
            c->prefetched_for_chapter = UINT32_MAX;
            c->prefetch_stage         = 0u;
            core_invalidate_prerender(c);
            core_notify_reading_state(c, true);
            c->needs_redraw = true;
            return IKB_OK;
        }
        c->session.anchor_offset = prev_anchor;
        c->chapter_reloads_failed++;
        return rc;
    }

    drop_adjacent_cached_slot_by_uid(&c->session, chapter_uid);
    for (uint32_t i = 0u; i < IBR_CORE_PRERENDER_SLOTS; i++) {
        uint32_t slot_ch = c->prerender[i].chapter_index;
        if (c->prerender[i].valid
            && slot_ch < c->session.chapter_count
            && c->session.chapter_uids[slot_ch] == chapter_uid) {
            c->prerender[i].valid = false;
        }
    }
    if (!override_anchor && c->prefs.prefetch_next && c->enable_prerender
        && c->session.cur.valid && !c->session.cur.missing
        && c->session.cur.chapter_index + 1u < c->session.chapter_count
        && c->session.chapter_uids[c->session.cur.chapter_index + 1u] == chapter_uid) {
        uint32_t pcnt = c->session.cur.layout.page_count;
        if (pcnt <= 2u || c->session.cur_page + 2u >= pcnt) {
            core_schedule_prerender(c);
        }
    }
    return override_anchor ? IKB_ERR_ABORTED : IKB_OK;
}

static ikb_err_t host_notify_chapter_ready(void *host_ctx, uint64_t doc_generation,
                                           uint32_t chapter_uid) {
    return handle_chapter_notification((ibr_core_t *)host_ctx, doc_generation,
                                       chapter_uid, false, 0u);
}

static ikb_err_t host_notify_chapter_updated(void *host_ctx, uint64_t doc_generation,
                                             uint32_t chapter_uid) {
    return handle_chapter_notification((ibr_core_t *)host_ctx, doc_generation,
                                       chapter_uid, false, 0u);
}

static ikb_err_t host_notify_chapter_ready_at(void *host_ctx, uint64_t doc_generation,
                                              uint32_t chapter_uid,
                                              uint32_t text_offset) {
    return handle_chapter_notification((ibr_core_t *)host_ctx, doc_generation,
                                       chapter_uid, true, text_offset);
}

/* -------------------------------------------------------------------------
 * Public API: Defaults, Creation & Teardown
 * ------------------------------------------------------------------------- */
void ibr_reader_prefs_default(ibr_reader_prefs_t *out_prefs) {
    if (out_prefs == NULL) {
        return;
    }
    memset(out_prefs, 0, sizeof(*out_prefs));
    out_prefs->font_size_px     = 28u;
    out_prefs->line_gap_preset  = 1u;
    out_prefs->para_gap_preset  = 1u;
    out_prefs->margin_preset    = 1u;
    out_prefs->indent_enabled   = true;
    out_prefs->justify_enabled  = true;
    out_prefs->image_mode       = (uint8_t)RD_IMAGE_ALL;
    out_prefs->antialias        = false;
    out_prefs->aa_strength      = 1u;
    out_prefs->show_footer      = false;
    out_prefs->prefetch_next    = true;
    out_prefs->line_gap_px      = -1;
    out_prefs->para_gap_px      = -1;
    out_prefs->margin_h_px      = -1;
    out_prefs->margin_v_px      = -1;
    out_prefs->cjk_latin_gap_px = 0;
    out_prefs->font_file[0]     = '\0';
}

static void core_sanitize_prefs(ibr_reader_prefs_t *p);

static bool conf_is_ws(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r';
}

static bool conf_key_eq(const char *k, size_t klen, const char *lit) {
    size_t llen = strlen(lit);
    return klen == llen && memcmp(k, lit, llen) == 0;
}

static bool conf_parse_i32(const char *v, size_t vlen, int32_t *out) {
    if (v == NULL || vlen == 0u || out == NULL) {
        return false;
    }
    size_t i = 0u;
    bool neg = false;
    if (v[i] == '-') {
        neg = true;
        i++;
    } else if (v[i] == '+') {
        i++;
    }
    if (i >= vlen) {
        return false;
    }
    int64_t acc = 0;
    for (; i < vlen; i++) {
        if (v[i] < '0' || v[i] > '9') {
            return false;
        }
        acc = acc * 10 + (int64_t)(v[i] - '0');
        if (acc > 1000000) {
            return false;
        }
    }
    *out = (int32_t)(neg ? -acc : acc);
    return true;
}

static bool conf_parse_bool(const char *v, size_t vlen, bool *out) {
    if (v == NULL || vlen == 0u || out == NULL) {
        return false;
    }
    if (conf_key_eq(v, vlen, "1") || conf_key_eq(v, vlen, "true")
        || conf_key_eq(v, vlen, "yes") || conf_key_eq(v, vlen, "on")) {
        *out = true;
        return true;
    }
    if (conf_key_eq(v, vlen, "0") || conf_key_eq(v, vlen, "false")
        || conf_key_eq(v, vlen, "no") || conf_key_eq(v, vlen, "off")) {
        *out = false;
        return true;
    }
    return false;
}

ikb_err_t ibr_reader_prefs_parse_conf(const char *text, size_t len,
                                      ibr_reader_prefs_t *inout_prefs) {
    if (inout_prefs == NULL || (text == NULL && len > 0u)) {
        return IKB_ERR_INVALID_ARG;
    }
    size_t pos = 0u;
    /* Skip optional UTF-8 BOM */
    if (len >= 3u
        && (uint8_t)text[0] == 0xEFu
        && (uint8_t)text[1] == 0xBBu
        && (uint8_t)text[2] == 0xBFu) {
        pos = 3u;
    }

    while (pos < len) {
        size_t line_start = pos;
        while (pos < len && text[pos] != '\n') {
            pos++;
        }
        size_t line_end = pos;
        if (pos < len && text[pos] == '\n') {
            pos++;
        }

        while (line_start < line_end && conf_is_ws(text[line_start])) {
            line_start++;
        }
        while (line_end > line_start && conf_is_ws(text[line_end - 1u])) {
            line_end--;
        }
        if (line_start >= line_end || text[line_start] == '#' || text[line_start] == ';') {
            continue;
        }

        size_t eq = line_start;
        while (eq < line_end && text[eq] != '=') {
            eq++;
        }
        if (eq >= line_end) {
            continue;
        }

        size_t kstart = line_start;
        size_t kend   = eq;
        while (kend > kstart && conf_is_ws(text[kend - 1u])) {
            kend--;
        }
        size_t vstart = eq + 1u;
        size_t vend   = line_end;
        while (vstart < vend && conf_is_ws(text[vstart])) {
            vstart++;
        }
        while (vend > vstart && conf_is_ws(text[vend - 1u])) {
            vend--;
        }

        const char *k = text + kstart;
        size_t klen   = kend - kstart;
        const char *v = text + vstart;
        size_t vlen   = vend - vstart;

        int32_t iv = 0;
        bool bv    = false;

        if (conf_key_eq(k, klen, "font_size_px")) {
            if (conf_parse_i32(v, vlen, &iv) && iv >= (int32_t)IBR_CORE_MIN_FONT_PX
                && iv <= (int32_t)IBR_CORE_MAX_FONT_PX) {
                inout_prefs->font_size_px = (uint16_t)iv;
            }
        } else if (conf_key_eq(k, klen, "line_gap_preset")) {
            if (conf_parse_i32(v, vlen, &iv) && iv >= 0 && iv <= 3) {
                inout_prefs->line_gap_preset = (uint8_t)iv;
            }
        } else if (conf_key_eq(k, klen, "para_gap_preset")) {
            if (conf_parse_i32(v, vlen, &iv) && iv >= 0 && iv <= 3) {
                inout_prefs->para_gap_preset = (uint8_t)iv;
            }
        } else if (conf_key_eq(k, klen, "margin_preset")) {
            if (conf_parse_i32(v, vlen, &iv) && iv >= 0 && iv <= 3) {
                inout_prefs->margin_preset = (uint8_t)iv;
            }
        } else if (conf_key_eq(k, klen, "indent")) {
            if (conf_parse_bool(v, vlen, &bv)) inout_prefs->indent_enabled = bv;
        } else if (conf_key_eq(k, klen, "justify")) {
            if (conf_parse_bool(v, vlen, &bv)) inout_prefs->justify_enabled = bv;
        } else if (conf_key_eq(k, klen, "image_mode")) {
            if (conf_parse_i32(v, vlen, &iv) && iv >= 0 && iv <= (int32_t)RD_IMAGE_HIDDEN) {
                inout_prefs->image_mode = (uint8_t)iv;
            }
        } else if (conf_key_eq(k, klen, "antialias")) {
            if (conf_parse_bool(v, vlen, &bv)) inout_prefs->antialias = bv;
        } else if (conf_key_eq(k, klen, "aa_strength")) {
            if (conf_parse_i32(v, vlen, &iv) && iv >= 0 && iv <= 2) {
                inout_prefs->aa_strength = (uint8_t)iv;
            }
        } else if (conf_key_eq(k, klen, "show_footer")) {
            if (conf_parse_bool(v, vlen, &bv)) inout_prefs->show_footer = bv;
        } else if (conf_key_eq(k, klen, "prefetch_next")) {
            if (conf_parse_bool(v, vlen, &bv)) inout_prefs->prefetch_next = bv;
        } else if (conf_key_eq(k, klen, "line_gap_px")) {
            if (conf_parse_i32(v, vlen, &iv)) {
                inout_prefs->line_gap_px = (int16_t)((iv < -1) ? -1 : ((iv > 200) ? 200 : iv));
            }
        } else if (conf_key_eq(k, klen, "para_gap_px")) {
            if (conf_parse_i32(v, vlen, &iv)) {
                inout_prefs->para_gap_px = (int16_t)((iv < -1) ? -1 : ((iv > 200) ? 200 : iv));
            }
        } else if (conf_key_eq(k, klen, "margin_h_px")) {
            if (conf_parse_i32(v, vlen, &iv)) {
                inout_prefs->margin_h_px = (int16_t)((iv < -1) ? -1 : ((iv > 200) ? 200 : iv));
            }
        } else if (conf_key_eq(k, klen, "margin_v_px")) {
            if (conf_parse_i32(v, vlen, &iv)) {
                inout_prefs->margin_v_px = (int16_t)((iv < -1) ? -1 : ((iv > 200) ? 200 : iv));
            }
        } else if (conf_key_eq(k, klen, "cjk_latin_gap_px")) {
            if (conf_parse_i32(v, vlen, &iv)) {
                inout_prefs->cjk_latin_gap_px = (int16_t)((iv < -1) ? -1 : ((iv > 64) ? 64 : iv));
            }
        } else if (conf_key_eq(k, klen, "font_file")) {
            size_t out_i = 0u;
            for (size_t i = 0u; i < vlen && out_i + 1u < IBR_CORE_MAX_FONT_FILE_LEN; i++) {
                uint8_t ch = (uint8_t)v[i];
                if (ch >= 0x20u && ch != 0x7Fu) {
                    inout_prefs->font_file[out_i++] = (char)ch;
                }
            }
            inout_prefs->font_file[out_i] = '\0';
        }
    }

    core_sanitize_prefs(inout_prefs);
    return IKB_OK;
}

size_t ibr_reader_prefs_format_conf(const ibr_reader_prefs_t *prefs,
                                    char *out_buf, size_t cap) {
    if (prefs == NULL || out_buf == NULL || cap == 0u) {
        return 0u;
    }
    ibr_reader_prefs_t p = *prefs;
    core_sanitize_prefs(&p);

    int n = snprintf(
        out_buf, cap,
        "# ibreader portable reading preferences\n"
        "font_file=%s\n"
        "font_size_px=%u\n"
        "line_gap_preset=%u\n"
        "para_gap_preset=%u\n"
        "margin_preset=%u\n"
        "indent=%u\n"
        "justify=%u\n"
        "image_mode=%u\n"
        "antialias=%u\n"
        "aa_strength=%u\n"
        "show_footer=%u\n"
        "prefetch_next=%u\n"
        "# Optional exact pixel overrides (-1 = follow preset above)\n"
        "line_gap_px=%d\n"
        "para_gap_px=%d\n"
        "margin_h_px=%d\n"
        "margin_v_px=%d\n"
        "cjk_latin_gap_px=%d\n",
        p.font_file,
        (unsigned)p.font_size_px,
        (unsigned)p.line_gap_preset,
        (unsigned)p.para_gap_preset,
        (unsigned)p.margin_preset,
        p.indent_enabled ? 1u : 0u,
        p.justify_enabled ? 1u : 0u,
        (unsigned)p.image_mode,
        p.antialias ? 1u : 0u,
        (unsigned)p.aa_strength,
        p.show_footer ? 1u : 0u,
        p.prefetch_next ? 1u : 0u,
        (int)p.line_gap_px,
        (int)p.para_gap_px,
        (int)p.margin_h_px,
        (int)p.margin_v_px,
        (int)p.cjk_latin_gap_px);
    if (n < 0) {
        out_buf[0] = '\0';
        return 0u;
    }
    return ((size_t)n >= cap) ? (cap - 1u) : (size_t)n;
}

void ibr_core_cfg_default(ibr_core_cfg_t *out_cfg) {
    if (out_cfg == NULL) {
        return;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));
    ibr_reader_prefs_default(&out_cfg->initial_prefs);
    out_cfg->full_refresh_interval = 12u;
    out_cfg->reader_bottom_reserve = 0u;
    out_cfg->enable_prerender      = true;
}

static ikb_err_t core_alloc_work_fb(ibr_core_t *c, uint16_t w, uint16_t h) {
    ikb_pixel_fmt_t fmt = c->caps.native_fmt;
    if (fmt != IKB_PIX_I1 && fmt != IKB_PIX_I4 && fmt != IKB_PIX_L8) {
        fmt = IKB_PIX_I4;
    }
    uint16_t stride = 0u;
    if (ikb_pixel_calc_stride(fmt, w, &stride) != IKB_OK) {
        return IKB_ERR_INVALID_ARG;
    }
    size_t fb_bytes = (size_t)stride * (size_t)h;
    if (c->work_fb.pixels != NULL && c->work_fb_bytes == fb_bytes
        && c->work_fb.width == w && c->work_fb.height == h && c->work_fb.fmt == fmt) {
        return IKB_OK;
    }
    uint8_t *fb_pix = (uint8_t *)core_large_alloc(&c->pal, fb_bytes);
    if (fb_pix == NULL) {
        return IKB_ERR_NOMEM;
    }
    if (c->work_fb.pixels != NULL) {
        core_large_free(&c->pal, c->work_fb.pixels);
    }
    c->work_fb.pixels = fb_pix;
    c->work_fb.width  = w;
    c->work_fb.height = h;
    c->work_fb.stride = stride;
    c->work_fb.fmt    = fmt;
    c->work_fb_bytes  = fb_bytes;
    return IKB_OK;
}

static void core_sanitize_prefs(ibr_reader_prefs_t *p) {
    if (p->font_size_px < IBR_CORE_MIN_FONT_PX || p->font_size_px > IBR_CORE_MAX_FONT_PX) {
        p->font_size_px = 28u;
    }
    if (p->line_gap_preset > 3u) p->line_gap_preset = 1u;
    if (p->para_gap_preset > 3u) p->para_gap_preset = 1u;
    if (p->margin_preset > 3u)   p->margin_preset   = 1u;
    if (p->image_mode > (uint8_t)RD_IMAGE_HIDDEN) {
        p->image_mode = (uint8_t)RD_IMAGE_ALL;
    }
    if (p->aa_strength > 2u) p->aa_strength = 1u;
    if (p->line_gap_px < -1) p->line_gap_px = -1;
    else if (p->line_gap_px > 200) p->line_gap_px = 200;
    if (p->para_gap_px < -1) p->para_gap_px = -1;
    else if (p->para_gap_px > 200) p->para_gap_px = 200;
    if (p->margin_h_px < -1) p->margin_h_px = -1;
    else if (p->margin_h_px > 200) p->margin_h_px = 200;
    if (p->margin_v_px < -1) p->margin_v_px = -1;
    else if (p->margin_v_px > 200) p->margin_v_px = 200;
    if (p->cjk_latin_gap_px < -1) p->cjk_latin_gap_px = -1;
    else if (p->cjk_latin_gap_px > 64) p->cjk_latin_gap_px = 64;
    p->font_file[IBR_CORE_MAX_FONT_FILE_LEN - 1u] = '\0';
}

static ikb_err_t core_save_prefs_file(ibr_core_t *c) {
    if (c == NULL || c->config_path_copy == NULL || c->config_path_copy[0] == '\0'
        || c->pal.fs.atomic_write == NULL) {
        return IKB_OK;
    }
    char *buf = (char *)core_fast_alloc(&c->pal, 1024u);
    if (buf == NULL) {
        return IKB_ERR_NOMEM;
    }
    size_t len = ibr_reader_prefs_format_conf(&c->prefs, buf, 1024u);
    ikb_err_t err = (len > 0u)
                  ? c->pal.fs.atomic_write(c->pal.fs.ctx, c->config_path_copy, buf, len)
                  : IKB_ERR_INVALID_ARG;
    core_fast_free(&c->pal, buf);
    return err;
}

static void core_load_prefs_file(ibr_core_t *c) {
    if (c == NULL || c->config_path_copy == NULL || c->config_path_copy[0] == '\0'
        || c->pal.fs.open_read == NULL || c->pal.fs.close_io == NULL) {
        return;
    }
    ikb_io_t io;
    memset(&io, 0, sizeof(io));
    ikb_err_t err = c->pal.fs.open_read(c->pal.fs.ctx, c->config_path_copy, &io);
    if (err == IKB_ERR_NOT_FOUND) {
        /* First boot on mounted storage: seed a human-editable ibreader.conf. */
        (void)core_save_prefs_file(c);
        return;
    }
    if (err != IKB_OK) {
        return;
    }
    uint64_t fsize = 0ull;
    if (io.get_size != NULL && io.read_at != NULL
        && io.get_size(io.ctx, &fsize) == IKB_OK && fsize > 0ull) {
        size_t want = (fsize > (uint64_t)IBR_CORE_MAX_CONF_BYTES)
                    ? (size_t)IBR_CORE_MAX_CONF_BYTES
                    : (size_t)fsize;
        char *buf = (char *)core_fast_alloc(&c->pal, want + 1u);
        if (buf != NULL) {
            if (io.read_at(io.ctx, 0ull, buf, want) == IKB_OK) {
                buf[want] = '\0';
                (void)ibr_reader_prefs_parse_conf(buf, want, &c->prefs);
            }
            core_fast_free(&c->pal, buf);
        }
    }
    c->pal.fs.close_io(c->pal.fs.ctx, &io);
}

ikb_err_t ibr_core_create(ibr_core_t **out_core, const ibr_core_cfg_t *cfg) {
    if (out_core == NULL || cfg == NULL || cfg->pal == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_core = NULL;
    const ibr_pal_t *pal = cfg->pal;
    if (pal->fast_alloc.alloc == NULL || pal->fast_alloc.free == NULL
        || pal->large_alloc.alloc == NULL || pal->large_alloc.free == NULL
        || pal->display.get_caps == NULL
        || pal->ui_font.resolve == NULL || pal->book_font.resolve == NULL) {
        return IKB_ERR_INVALID_ARG;
    }

    ibr_core_t *c = (ibr_core_t *)core_fast_alloc(pal, sizeof(*c));
    if (c == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(c, 0, sizeof(*c));
    c->pal = *pal;
    c->pal.display.get_caps(c->pal.display.ctx, &c->caps);
    if (c->caps.width == 0u || c->caps.height == 0u) {
        core_fast_free(pal, c);
        return IKB_ERR_INVALID_ARG;
    }

    c->reader_vp_w           = c->caps.width;
    c->reader_vp_h           = c->caps.height;
    c->reader_bottom_reserve = cfg->reader_bottom_reserve;

    ikb_err_t fb_err = core_alloc_work_fb(c, c->caps.width, c->caps.height);
    if (fb_err != IKB_OK) {
        core_fast_free(pal, c);
        return fb_err;
    }

    if (cfg->books_dir != NULL) {
        c->books_dir_copy = core_dup_str(pal, cfg->books_dir);
        if (c->books_dir_copy == NULL) {
            core_large_free(pal, c->work_fb.pixels);
            core_fast_free(pal, c);
            return IKB_ERR_NOMEM;
        }
    }
    if (cfg->cache_dir != NULL) {
        c->cache_dir_copy = core_dup_str(pal, cfg->cache_dir);
        if (c->cache_dir_copy == NULL) {
            core_fast_free(pal, c->books_dir_copy);
            core_large_free(pal, c->work_fb.pixels);
            core_fast_free(pal, c);
            return IKB_ERR_NOMEM;
        }
    }
    if (cfg->config_path != NULL && cfg->config_path[0] != '\0') {
        c->config_path_copy = core_dup_str(pal, cfg->config_path);
        if (c->config_path_copy == NULL) {
            core_fast_free(pal, c->cache_dir_copy);
            core_fast_free(pal, c->books_dir_copy);
            core_large_free(pal, c->work_fb.pixels);
            core_fast_free(pal, c);
            return IKB_ERR_NOMEM;
        }
    }

    if (cfg->initial_prefs.font_size_px == 0u) {
        ibr_reader_prefs_default(&c->prefs);
    } else {
        c->prefs = cfg->initial_prefs;
        core_sanitize_prefs(&c->prefs);
    }
    core_load_prefs_file(c);
    c->on_prefs_changed      = cfg->on_prefs_changed;
    c->prefs_ctx             = cfg->prefs_ctx;
    c->full_refresh_interval = cfg->full_refresh_interval;
    c->enable_prerender      = cfg->enable_prerender;
    c->needs_redraw          = true;
    c->force_full_clean      = true;

    c->host.api_version             = IBR_PROVIDER_API_V2;
    c->host.struct_size             = (uint32_t)sizeof(c->host);
    c->host.pal                     = &c->pal;
    c->host.books_dir               = c->books_dir_copy;
    c->host.cache_dir               = c->cache_dir_copy;
    c->host.request_redraw          = host_request_redraw;
    c->host.active_doc_generation   = host_active_doc_generation;
    c->host.notify_chapter_ready    = host_notify_chapter_ready;
    c->host.notify_chapter_updated  = host_notify_chapter_updated;
    c->host.host_ctx                = c;
    c->host.notify_chapter_ready_at = host_notify_chapter_ready_at;

    *out_core = c;
    return IKB_OK;
}

void ibr_core_destroy(ibr_core_t *c) {
    if (c == NULL) {
        return;
    }

    /* Phase 1 (P0-1): Cancel in-flight tasks & stop new work BEFORE waiting */
    for (uint32_t i = 0u; i < c->provider_count; i++) {
        if (c->providers[i].prov != NULL
            && c->providers[i].prov->prepare_shutdown != NULL) {
            c->providers[i].prov->prepare_shutdown(c->providers[i].ctx);
        }
    }

    /* Phase 2: Invalidate doc_gen, close chapters & session, call on_close_doc */
    core_close_active_reader(c);

    /* Phase 3: Wait for cancelled background tasks to exit */
    core_quiesce_all_tasks(c);

    /* Phase 4: Release provider resources */
    for (uint32_t i = 0u; i < c->provider_count; i++) {
        if (c->providers[i].prov != NULL && c->providers[i].prov->shutdown != NULL) {
            c->providers[i].prov->shutdown(c->providers[i].ctx);
        }
        c->providers[i].prov = NULL;
        c->providers[i].ctx  = NULL;
    }
    c->provider_count = 0u;

    /* Phase 5: Safety quiesce & free core memory */
    core_quiesce_all_tasks(c);
    core_free_prerender_buffers(c);

    ibr_pal_t pal = c->pal;
    core_large_free(&pal, c->work_fb.pixels);
    core_fast_free(&pal, c->books_dir_copy);
    core_fast_free(&pal, c->cache_dir_copy);
    core_fast_free(&pal, c->config_path_copy);
    core_fast_free(&pal, c);
}

/* -------------------------------------------------------------------------
 * Provider Hosting & Switching
 * ------------------------------------------------------------------------- */
ikb_err_t ibr_core_add_provider(ibr_core_t *c,
                                const ibr_provider_t *provider,
                                void **out_provider_ctx) {
    if (out_provider_ctx != NULL) {
        *out_provider_ctx = NULL;
    }
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ikb_err_t abi_err = ibr_provider_validate_abi(provider);
    if (abi_err != IKB_OK) {
        return abi_err;
    }
    if (c->provider_count >= IBR_CORE_MAX_PROVIDERS) {
        return IKB_ERR_LIMIT;
    }

    void *pctx = NULL;
    ikb_err_t err = provider->init(&pctx, &c->host);
    if (err != IKB_OK) {
        return err;
    }

    uint32_t idx = c->provider_count++;
    c->providers[idx].prov = provider;
    c->providers[idx].ctx  = pctx;
    if (idx == 0u) {
        c->active_prov = 0u;
    }
    c->needs_redraw = true;
    if (out_provider_ctx != NULL) {
        *out_provider_ctx = pctx;
    }
    return IKB_OK;
}

ikb_err_t ibr_core_remove_provider(ibr_core_t *c,
                                   const ibr_provider_t *provider) {
    if (c == NULL || provider == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    uint32_t found = UINT32_MAX;
    for (uint32_t i = 0u; i < c->provider_count; i++) {
        if (c->providers[i].prov == provider) {
            found = i;
            break;
        }
    }
    if (found == UINT32_MAX) {
        return IKB_ERR_NOT_FOUND;
    }

    bool removed_active = (c->active_prov == found);

    if (provider->prepare_shutdown != NULL) {
        provider->prepare_shutdown(c->providers[found].ctx);
    }
    if (removed_active && c->in_reader) {
        core_close_active_reader(c);
    }
    core_quiesce_all_tasks(c);
    if (provider->shutdown != NULL) {
        provider->shutdown(c->providers[found].ctx);
    }
    core_quiesce_all_tasks(c);

    for (uint32_t i = found; i + 1u < c->provider_count; i++) {
        c->providers[i]            = c->providers[i + 1u];
        c->has_saved_shelf[i]      = c->has_saved_shelf[i + 1u];
        c->saved_shelf_sig[i]      = c->saved_shelf_sig[i + 1u];
        c->saved_shelf_selected[i] = c->saved_shelf_selected[i + 1u];
    }
    c->provider_count--;
    memset(&c->providers[c->provider_count], 0, sizeof(c->providers[0]));
    c->has_saved_shelf[c->provider_count]      = false;
    c->saved_shelf_sig[c->provider_count]      = 0ull;
    c->saved_shelf_selected[c->provider_count] = 0u;

    if (c->provider_count == 0u) {
        c->active_prov = 0u;
    } else if (removed_active) {
        if (c->active_prov >= c->provider_count) {
            c->active_prov = 0u;
        }
    } else if (found < c->active_prov) {
        c->active_prov--;
    }

    if (removed_active) {
        memset(&c->cur_view, 0, sizeof(c->cur_view));
        c->has_last_view       = false;
        c->last_list_was_shelf = false;
        c->list_selected       = 0u;
        c->list_page           = 0u;
    }
    c->force_full_clean = true;
    c->needs_redraw     = true;
    return IKB_OK;
}

ikb_err_t ibr_core_switch_provider(ibr_core_t *c, uint32_t provider_index) {
    if (c == NULL || provider_index >= c->provider_count) {
        return IKB_ERR_INVALID_ARG;
    }
    if (provider_index == c->active_prov) {
        return IKB_OK;
    }
    if (c->has_last_view && c->last_view_kind == IBR_VIEW_LIST
        && c->last_list_was_shelf
        && c->active_prov < IBR_CORE_MAX_PROVIDERS) {
        c->has_saved_shelf[c->active_prov]      = true;
        c->saved_shelf_sig[c->active_prov]      = c->active_list_sig;
        c->saved_shelf_selected[c->active_prov] = c->list_selected;
    }
    if (c->in_reader) {
        core_close_active_reader(c);
    }
    c->active_prov         = provider_index;
    c->has_last_view       = false;
    c->last_list_was_shelf = false;
    c->list_selected       = 0u;
    c->list_page           = 0u;
    c->force_full_clean    = true;
    c->needs_redraw        = true;
    return IKB_OK;
}

uint32_t ibr_core_provider_count(const ibr_core_t *c) {
    return (c != NULL) ? c->provider_count : 0u;
}

uint32_t ibr_core_active_provider_index(const ibr_core_t *c) {
    return (c != NULL) ? c->active_prov : 0u;
}

const ibr_provider_t *ibr_core_provider_desc(const ibr_core_t *c, uint32_t index) {
    if (c == NULL || index >= c->provider_count) {
        return NULL;
    }
    return c->providers[index].prov;
}

void *ibr_core_provider_ctx(const ibr_core_t *c, uint32_t index) {
    if (c == NULL || index >= c->provider_count) {
        return NULL;
    }
    return c->providers[index].ctx;
}

const ibr_host_t *ibr_core_host(const ibr_core_t *c) {
    return (c != NULL) ? &c->host : NULL;
}

const ibr_pal_t *ibr_core_pal(const ibr_core_t *c) {
    return (c != NULL) ? &c->pal : NULL;
}

const ibr_display_caps_t *ibr_core_display_caps(const ibr_core_t *c) {
    return (c != NULL) ? &c->caps : NULL;
}

/* -------------------------------------------------------------------------
 * Suspend / Resume / Poll
 * ------------------------------------------------------------------------- */
void ibr_core_suspend(ibr_core_t *c) {
    if (c == NULL || c->suspended) {
        return;
    }
    core_quiesce_prerender(c);
    c->suspended = true;

    for (uint32_t i = 0u; i < c->provider_count; i++) {
        if (c->providers[i].prov != NULL && c->providers[i].prov->suspend != NULL) {
            c->providers[i].prov->suspend(c->providers[i].ctx);
        }
    }
    core_quiesce_all_tasks(c);
    if (c->pal.fs.detach_all != NULL) {
        c->pal.fs.detach_all(c->pal.fs.ctx);
    }
}

ikb_err_t ibr_core_resume(ibr_core_t *c) {
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (!c->suspended) {
        return IKB_OK;
    }
    if (c->pal.fs.reattach_all != NULL) {
        ikb_err_t err = c->pal.fs.reattach_all(c->pal.fs.ctx);
        if (err != IKB_OK) {
            return err;
        }
    }
    c->suspended              = false;
    c->last_turn_us           = core_now_us(c);
    c->prefetched_for_chapter = UINT32_MAX;
    c->prefetch_stage         = 0u;
    c->force_full_clean       = true;
    c->needs_redraw           = true;
    for (uint32_t i = 0u; i < c->provider_count; i++) {
        if (c->providers[i].prov != NULL && c->providers[i].prov->resume != NULL) {
            c->providers[i].prov->resume(c->providers[i].ctx);
        }
    }
    return IKB_OK;
}

bool ibr_core_is_suspended(const ibr_core_t *c) {
    return (c != NULL) && c->suspended;
}

ikb_err_t ibr_core_poll_providers(ibr_core_t *c) {
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (c->suspended) {
        return IKB_OK;
    }
    core_quiesce_prerender(c);
    for (uint32_t i = 0u; i < c->provider_count; i++) {
        if (c->providers[i].prov != NULL && c->providers[i].prov->on_poll != NULL) {
            c->providers[i].prov->on_poll(c->providers[i].ctx);
        }
    }
    return IKB_OK;
}

ikb_err_t ibr_core_poll_providers_deferrable(ibr_core_t *c, bool *out_deferred) {
    if (out_deferred != NULL) {
        *out_deferred = false;
    }
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (!c->suspended
        && atomic_load_explicit(&c->prerender_running, memory_order_acquire)) {
        if (out_deferred != NULL) {
            *out_deferred = true;
        }
        return IKB_OK;
    }
    return ibr_core_poll_providers(c);
}

const ibr_view_desc_t *ibr_core_current_view(const ibr_core_t *c) {
    return (c != NULL) ? &c->cur_view : NULL;
}

bool ibr_core_needs_redraw(const ibr_core_t *c) {
    return (c != NULL) && c->needs_redraw;
}

void ibr_core_mark_redraw(ibr_core_t *c, bool full_clean) {
    if (c == NULL) {
        return;
    }
    c->needs_redraw = true;
    if (full_clean) {
        c->force_full_clean = true;
    }
}

void ibr_core_clear_redraw(ibr_core_t *c) {
    if (c != NULL) {
        c->needs_redraw = false;
    }
}

ibr_waveform_t ibr_core_select_waveform(ibr_core_t *c, bool has_gray_media) {
    if (c == NULL) {
        return IBR_WAVE_FAST_MONO;
    }
    if (c->force_full_clean) {
        c->force_full_clean = false;
        c->ui_fast_streak   = 0u;
        return IBR_WAVE_FULL_CLEAN;
    }
    if (c->full_refresh_interval > 0u
        && c->ui_fast_streak >= c->full_refresh_interval) {
        c->ui_fast_streak = 0u;
        return IBR_WAVE_FULL_CLEAN;
    }
    if (has_gray_media && c->caps.gray_levels > 2u) {
        c->ui_fast_streak = 0u;
        return IBR_WAVE_GRAY_GC16;
    }
    c->ui_fast_streak++;
    return IBR_WAVE_FAST_MONO;
}

/* -------------------------------------------------------------------------
 * Semantic List / Modal / Provider Actions
 * ------------------------------------------------------------------------- */
uint32_t ibr_core_list_per_page(const ibr_core_t *c) {
    if (c == NULL || c->cur_view.kind != IBR_VIEW_LIST) {
        return 10u;
    }
    return c->cur_view.list.with_covers ? 5u : 10u;
}

uint32_t ibr_core_list_page(const ibr_core_t *c) {
    return (c != NULL) ? c->list_page : 0u;
}

uint32_t ibr_core_list_page_count(const ibr_core_t *c) {
    if (c == NULL || c->cur_view.kind != IBR_VIEW_LIST) {
        return 1u;
    }
    uint32_t per = ibr_core_list_per_page(c);
    uint32_t cnt = c->cur_view.list.item_count;
    return (cnt == 0u) ? 1u : ((cnt + per - 1u) / per);
}

uint32_t ibr_core_list_selected(const ibr_core_t *c) {
    return (c != NULL) ? c->list_selected : 0u;
}

void ibr_core_list_set_selected(ibr_core_t *c, uint32_t index) {
    if (c == NULL || c->cur_view.kind != IBR_VIEW_LIST) {
        return;
    }
    uint32_t cnt = c->cur_view.list.item_count;
    if (cnt == 0u) {
        c->list_selected = 0u;
        c->list_page     = 0u;
        return;
    }
    if (index >= cnt) {
        index = cnt - 1u;
    }
    uint32_t per     = ibr_core_list_per_page(c);
    c->list_selected = index;
    c->list_page     = index / per;
    c->needs_redraw  = true;
}

bool ibr_core_list_set_page(ibr_core_t *c, uint32_t page) {
    if (c == NULL || c->cur_view.kind != IBR_VIEW_LIST) {
        return false;
    }
    uint32_t pages = ibr_core_list_page_count(c);
    if (page >= pages || page == c->list_page) {
        return false;
    }
    uint32_t per     = ibr_core_list_per_page(c);
    c->list_page     = page;
    c->list_selected = page * per;
    c->needs_redraw  = true;
    return true;
}

bool ibr_core_list_changed_since_sync(const ibr_core_t *c) {
    return (c != NULL) && c->last_sync_changed_list;
}

ikb_err_t ibr_core_select_item(ibr_core_t *c, uint32_t index) {
    if (c == NULL || c->suspended) {
        return IKB_ERR_INVALID_ARG;
    }
    if (c->active_prov >= c->provider_count) {
        return IKB_ERR_NOT_FOUND;
    }
    core_quiesce_prerender(c);
    if (c->cur_view.kind == IBR_VIEW_LIST && index < c->cur_view.list.item_count) {
        uint32_t per     = ibr_core_list_per_page(c);
        c->list_selected = index;
        c->list_page     = index / per;
    }
    const ibr_core_mounted_prov_t *mp = &c->providers[c->active_prov];
    ikb_err_t err = IKB_OK;
    if (mp->prov->on_select_item != NULL) {
        err = mp->prov->on_select_item(mp->ctx, index);
    }
    c->needs_redraw = true;
    return err;
}

ikb_err_t ibr_core_trigger_action(ibr_core_t *c, uint32_t action_id) {
    if (c == NULL || c->suspended) {
        return IKB_ERR_INVALID_ARG;
    }
    if (c->active_prov >= c->provider_count) {
        return IKB_ERR_NOT_FOUND;
    }
    core_quiesce_prerender(c);
    const ibr_core_mounted_prov_t *mp = &c->providers[c->active_prov];
    ikb_err_t err = IKB_OK;
    if (mp->prov->on_action != NULL) {
        err = mp->prov->on_action(mp->ctx, action_id);
    }
    c->needs_redraw = true;
    return err;
}

bool ibr_core_go_back(ibr_core_t *c) {
    if (c == NULL || c->suspended) {
        return false;
    }
    core_quiesce_prerender(c);
    if (c->in_reader) {
        (void)ibr_core_reader_exit(c);
        return true;
    }
    if (c->active_prov < c->provider_count) {
        const ibr_core_mounted_prov_t *mp = &c->providers[c->active_prov];
        if (mp->prov->on_back != NULL && mp->prov->on_back(mp->ctx)) {
            c->needs_redraw = true;
            return true;
        }
    }
    return false;
}

/* -------------------------------------------------------------------------
 * Semantic Reader Navigation, Prefs & Page Rendering
 * ------------------------------------------------------------------------- */
bool ibr_core_in_reader(const ibr_core_t *c) {
    return (c != NULL) && c->in_reader && c->session.active;
}

ikb_err_t ibr_core_reader_next_page(ibr_core_t *c) {
    if (!ibr_core_in_reader(c) || c->suspended) {
        return IKB_ERR_INVALID_ARG;
    }
    core_cancel_prerender(c);
    uint32_t prev_ch = c->session.cur.chapter_index;
    ikb_err_t err = rd_session_next_page(&c->session);
    if (err == IKB_OK) {
        bool new_ch = (c->session.cur.chapter_index != prev_ch);
        if (new_ch) {
            c->prefetched_for_chapter = UINT32_MAX;
            c->prefetch_stage         = 0u;
            if (c->session.cur.missing) {
                c->layout_epoch++;
                core_invalidate_prerender(c);
            } else {
                core_invalidate_prerender_except_chapter(c, c->session.cur.chapter_index);
            }
        }
        core_notify_reading_state(c, new_ch);
        c->needs_redraw = true;
    }
    return err;
}

ikb_err_t ibr_core_reader_prev_page(ibr_core_t *c) {
    if (!ibr_core_in_reader(c) || c->suspended) {
        return IKB_ERR_INVALID_ARG;
    }
    core_cancel_prerender(c);
    uint32_t prev_ch = c->session.cur.chapter_index;
    ikb_err_t err = rd_session_prev_page(&c->session);
    if (err == IKB_OK) {
        bool new_ch = (c->session.cur.chapter_index != prev_ch);
        if (new_ch) {
            c->prefetched_for_chapter = UINT32_MAX;
            c->prefetch_stage         = 0u;
            if (c->session.cur.missing) {
                c->layout_epoch++;
                core_invalidate_prerender(c);
            } else {
                core_invalidate_prerender_except_chapter(c, c->session.cur.chapter_index);
            }
        }
        core_notify_reading_state(c, new_ch);
        c->needs_redraw = true;
    }
    return err;
}

ikb_err_t ibr_core_reader_goto_chapter(ibr_core_t *c, uint32_t chapter_index,
                                       uint32_t text_offset) {
    if (!ibr_core_in_reader(c) || c->suspended) {
        return IKB_ERR_INVALID_ARG;
    }
    if (chapter_index >= c->session.chapter_count) {
        return IKB_ERR_NOT_FOUND;
    }
    core_cancel_prerender(c);
    ikb_err_t err = rd_session_goto_chapter(&c->session, chapter_index, text_offset);
    if (err == IKB_OK) {
        c->prefetched_for_chapter = UINT32_MAX;
        c->prefetch_stage         = 0u;
        if (c->session.cur.missing) {
            c->layout_epoch++;
            core_invalidate_prerender(c);
        } else {
            core_invalidate_prerender_except_chapter(c, c->session.cur.chapter_index);
        }
        core_notify_reading_state(c, true);
        c->needs_redraw = true;
    }
    return err;
}

ikb_err_t ibr_core_reader_next_chapter(ibr_core_t *c) {
    if (!ibr_core_in_reader(c)) {
        return IKB_ERR_INVALID_ARG;
    }
    if (c->session.cur.chapter_index + 1u >= c->session.chapter_count) {
        return IKB_ERR_NOT_FOUND;
    }
    return ibr_core_reader_goto_chapter(c, c->session.cur.chapter_index + 1u, 0u);
}

ikb_err_t ibr_core_reader_prev_chapter(ibr_core_t *c) {
    if (!ibr_core_in_reader(c)) {
        return IKB_ERR_INVALID_ARG;
    }
    if (c->session.cur.chapter_index == 0u) {
        return IKB_ERR_NOT_FOUND;
    }
    return ibr_core_reader_goto_chapter(c, c->session.cur.chapter_index - 1u, 0u);
}

ikb_err_t ibr_core_reader_exit(ibr_core_t *c) {
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    core_close_active_reader(c);
    if (c->active_prov < c->provider_count) {
        const ibr_core_mounted_prov_t *mp = &c->providers[c->active_prov];
        memset(&c->cur_view, 0, sizeof(c->cur_view));
        if (mp->prov->describe_view(mp->ctx, &c->cur_view) == IKB_OK
            && c->cur_view.kind == IBR_VIEW_READER
            && mp->prov->on_back != NULL) {
            (void)mp->prov->on_back(mp->ctx);
        }
    }
    c->force_full_clean = true;
    c->needs_redraw     = true;
    return IKB_OK;
}

static ikb_err_t core_apply_layout_if_reading(ibr_core_t *c) {
    if (!c->in_reader || !c->session.active) {
        return IKB_OK;
    }
    core_cancel_prerender(c);
    core_build_layout_cfg(c, &c->scratch_lcfg);
    ikb_err_t err = rd_session_set_layout_cfg(&c->session, &c->scratch_lcfg);
    if (err != IKB_OK) {
        return err;
    }
    c->layout_epoch++;
    core_invalidate_prerender(c);
    c->needs_redraw = true;
    return IKB_OK;
}

ikb_err_t ibr_core_set_reader_prefs(ibr_core_t *c, const ibr_reader_prefs_t *prefs) {
    if (c == NULL || prefs == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ibr_reader_prefs_t next = *prefs;
    core_sanitize_prefs(&next);

    bool font_file_changed = (strcmp(next.font_file, c->prefs.font_file) != 0);
    bool layout_changed = (next.font_size_px != c->prefs.font_size_px)
                       || (next.line_gap_preset != c->prefs.line_gap_preset)
                       || (next.para_gap_preset != c->prefs.para_gap_preset)
                       || (next.margin_preset != c->prefs.margin_preset)
                       || (next.indent_enabled != c->prefs.indent_enabled)
                       || (next.justify_enabled != c->prefs.justify_enabled)
                       || (next.image_mode != c->prefs.image_mode)
                       || (next.line_gap_px != c->prefs.line_gap_px)
                       || (next.para_gap_px != c->prefs.para_gap_px)
                       || (next.margin_h_px != c->prefs.margin_h_px)
                       || (next.margin_v_px != c->prefs.margin_v_px)
                       || (next.cjk_latin_gap_px != c->prefs.cjk_latin_gap_px)
                       || font_file_changed;
    bool render_changed = (next.antialias != c->prefs.antialias)
                       || (next.aa_strength != c->prefs.aa_strength)
                       || (next.show_footer != c->prefs.show_footer);
    bool prev_prefetch = c->prefs.prefetch_next;
    bool any_changed = layout_changed || render_changed
                    || (next.prefetch_next != prev_prefetch);

    c->prefs = next;
    if (any_changed) {
        (void)core_save_prefs_file(c);
    }
    if (layout_changed || render_changed) {
        /* Quiesce any active background prerender worker before notifying the
         * host so PAL font adapters can safely release obsolete font caches. */
        core_cancel_prerender(c);
    }
    if (c->on_prefs_changed != NULL) {
        c->on_prefs_changed(c->prefs_ctx, &c->prefs);
    }

    ikb_err_t err = IKB_OK;
    if (layout_changed) {
        err = core_apply_layout_if_reading(c);
    } else if (render_changed) {
        c->layout_epoch++;
        core_invalidate_prerender(c);
        c->needs_redraw = true;
    }
    if (err == IKB_OK && !prev_prefetch && c->prefs.prefetch_next) {
        c->prefetched_for_chapter = UINT32_MAX;
        c->prefetch_stage         = 0u;
        core_maybe_prefetch_next(c);
    }
    return err;
}

ikb_err_t ibr_core_save_prefs(ibr_core_t *c) {
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    return core_save_prefs_file(c);
}

void ibr_core_get_reader_prefs(const ibr_core_t *c, ibr_reader_prefs_t *out_prefs) {
    if (out_prefs == NULL) {
        return;
    }
    if (c == NULL) {
        ibr_reader_prefs_default(out_prefs);
        return;
    }
    *out_prefs = c->prefs;
}

ikb_err_t ibr_core_set_font_size(ibr_core_t *c, uint16_t size_px) {
    if (c == NULL || size_px < IBR_CORE_MIN_FONT_PX || size_px > IBR_CORE_MAX_FONT_PX) {
        return IKB_ERR_INVALID_ARG;
    }
    ibr_reader_prefs_t p = c->prefs;
    p.font_size_px = size_px;
    return ibr_core_set_reader_prefs(c, &p);
}

uint16_t ibr_core_get_font_size(const ibr_core_t *c) {
    return (c != NULL) ? c->prefs.font_size_px : 0u;
}

ikb_err_t ibr_core_set_image_mode(ibr_core_t *c, uint8_t image_mode) {
    if (c == NULL || image_mode > (uint8_t)RD_IMAGE_HIDDEN) {
        return IKB_ERR_INVALID_ARG;
    }
    ibr_reader_prefs_t p = c->prefs;
    p.image_mode = image_mode;
    return ibr_core_set_reader_prefs(c, &p);
}

uint8_t ibr_core_get_image_mode(const ibr_core_t *c) {
    return (c != NULL) ? c->prefs.image_mode : 0u;
}

ikb_err_t ibr_core_set_book_font(ibr_core_t *c, const rd_font_t *font) {
    if (c == NULL || font == NULL || font->resolve == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    core_quiesce_prerender(c);
    c->pal.book_font = *font;
    if (c->in_reader && c->session.active) {
        ikb_err_t err = rd_session_set_font(&c->session, &c->pal.book_font);
        if (err != IKB_OK) {
            return err;
        }
        c->layout_epoch++;
        core_invalidate_prerender(c);
        c->needs_redraw = true;
    }
    return IKB_OK;
}

ikb_err_t ibr_core_set_reader_viewport(ibr_core_t *c, uint16_t width, uint16_t height,
                                       uint16_t bottom_reserve_px) {
    if (c == NULL || width == 0u || height == 0u) {
        return IKB_ERR_INVALID_ARG;
    }
    if (c->reader_vp_w == width && c->reader_vp_h == height
        && c->reader_bottom_reserve == bottom_reserve_px) {
        return IKB_OK;
    }
    core_quiesce_prerender(c);
    core_free_prerender_buffers(c);
    ikb_err_t err = core_alloc_work_fb(c, width, height);
    if (err != IKB_OK) {
        return err;
    }
    c->reader_vp_w           = width;
    c->reader_vp_h           = height;
    c->reader_bottom_reserve = bottom_reserve_px;
    return core_apply_layout_if_reading(c);
}

ikb_err_t ibr_core_render_reader_page(ibr_core_t *c, bool overlay_open,
                                      const rd_fb_t **out_fb,
                                      rd_page_info_t *out_info,
                                      ibr_waveform_t *out_wave) {
    if (out_fb != NULL)   *out_fb   = NULL;
    if (out_wave != NULL) *out_wave = IBR_WAVE_FAST_MONO;
    if (!ibr_core_in_reader(c) || c->suspended) {
        return IKB_ERR_INVALID_ARG;
    }

    core_cancel_prerender(c);

    uint32_t cur_ch = c->session.cur.chapter_index;
    uint32_t cur_p  = c->session.cur_page;
    const ibr_core_prerender_slot_t *hit = (!c->session.cur.missing)
                                         ? core_find_prerender_hit(c, cur_ch, cur_p)
                                         : NULL;
    if (hit != NULL) {
        memcpy(c->work_fb.pixels, hit->fb.pixels, c->work_fb_bytes);
        c->prerender_hits++;
    } else {
        ikb_err_t err = rd_session_raster_page(&c->session, &c->work_fb);
        if (err != IKB_OK) {
            return err;
        }
    }

    (void)rd_session_get_page_info(&c->session, &c->scratch_pinfo);
    if (out_info != NULL) {
        *out_info = c->scratch_pinfo;
    }
    if (out_fb != NULL) {
        *out_fb = &c->work_fb;
    }

    bool has_img = (!c->session.cur.missing)
                && rd_layout_page_has_images(&c->session.cur.layout, cur_p);
    bool gray = has_img || (c->prefs.antialias && c->caps.gray_levels > 2u);
    ibr_waveform_t wave = overlay_open
                        ? ((c->caps.gray_levels > 2u) ? IBR_WAVE_GRAY_GC16 : IBR_WAVE_FAST_MONO)
                        : ibr_core_select_waveform(c, gray);
    if (out_wave != NULL) {
        *out_wave = wave;
    }
    return IKB_OK;
}

void ibr_core_schedule_prerender(ibr_core_t *c) {
    if (c != NULL) {
        core_schedule_prerender(c);
    }
}

rd_fb_t *ibr_core_work_fb(ibr_core_t *c) {
    return (c != NULL) ? &c->work_fb : NULL;
}

uint16_t ibr_core_reader_footnotes(const ibr_core_t *c,
                                   rd_page_footnote_t *out_notes,
                                   uint16_t max_notes) {
    if (!ibr_core_in_reader(c)) {
        return 0u;
    }
    return rd_session_get_page_footnotes(&c->session, out_notes, max_notes);
}

const rd_session_t *ibr_core_reader_session(const ibr_core_t *c) {
    if (!ibr_core_in_reader(c)) {
        return NULL;
    }
    return &c->session;
}

void ibr_core_quiesce_prerender(ibr_core_t *c) {
    core_quiesce_prerender(c);
}

void ibr_core_get_stats(const ibr_core_t *c, ibr_core_stats_t *out_stats) {
    if (out_stats == NULL) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    if (c == NULL) {
        return;
    }
    out_stats->provider_count              = c->provider_count;
    out_stats->active_provider_index       = c->active_prov;
    out_stats->active_doc_generation       = c->in_reader ? c->active_doc_gen : 0ull;
    out_stats->total_docs_opened           = c->next_doc_gen;
    out_stats->stale_notifications_dropped = c->stale_notifications_dropped;
    out_stats->chapter_reloads_ok          = c->chapter_reloads_ok;
    out_stats->chapter_reloads_failed      = c->chapter_reloads_failed;
    out_stats->prerender_hits              = c->prerender_hits;
    out_stats->prerender_jobs_done         = atomic_load_explicit(&c->prerender_jobs_done,
                                                                  memory_order_relaxed);
    out_stats->last_reload_err             = c->last_reload_err;
    out_stats->in_reader                   = c->in_reader;
    out_stats->suspended                   = c->suspended;
}
