#ifndef IBR_CORE_H
#define IBR_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ibr_pal/ibr_pal.h"
#include "ibr_ui/ibr_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Headless Cross-Platform E-Ink Reader Core (`ibr_core`)
 *
 * Pure portable C11 (< 512 B stack frame per function), ZERO UI drawing and
 * ZERO dependency on LVGL, SDL, or ESP-IDF.
 *
 * Any UI shell (default `ibr_ui_lvgl`, minimal software fallback `ibr_shell`,
 * or a host's custom native UI) drives `ibr_core_t` through semantic actions
 * and renders `ibr_core_current_view()` + `ibr_core_render_reader_page()`.
 * ------------------------------------------------------------------------- */
#define IBR_CORE_MAX_PROVIDERS 8u
#define IBR_CORE_MIN_FONT_PX   12u
#define IBR_CORE_MAX_FONT_PX   72u
#define IBR_CORE_FONT_STEP_PX  2u

typedef struct ibr_core_s ibr_core_t;

/* Rich E-Ink reading layout preferences (parity with 470 LVGL reader).
 * Preset 1 ("标准") matches `rd_layout_cfg_default()` exactly. */
typedef struct {
    uint16_t font_size_px;     /* 12..72 (default 28 or host-configured) */
    uint8_t  line_gap_preset;  /* 0=紧凑, 1=标准, 2=宽松, 3=特宽 */
    uint8_t  para_gap_preset;  /* 0=无,   1=标准, 2=宽松, 3=特宽 */
    uint8_t  margin_preset;    /* 0=窄,   1=标准, 2=宽,   3=特宽 */
    bool     indent_enabled;   /* true=2em 首行缩进, false=0 */
    bool     justify_enabled;  /* true=两端对齐, false=左对齐 */
    uint8_t  image_mode;       /* rd_image_mode_t: 0..3 */
    bool     antialias;        /* true=灰阶抗锯齿, false=黑白字 */
    bool     show_footer;      /* false=沉浸阅读, true=显示底部页脚 */
    bool     prefetch_next;    /* true=下一章预载已开, false=关闭 */
} ibr_reader_prefs_t;

typedef struct {
    const ibr_pal_t     *pal;
    const char          *books_dir;
    const char          *cache_dir;
    ibr_reader_prefs_t   initial_prefs;         /* font_size_px==0 -> defaults */
    uint16_t             full_refresh_interval; /* 0 -> 12 fast turns */
    uint16_t             reader_bottom_reserve; /* min bottom margin for footer chrome */
    bool                 enable_prerender;      /* default true */
    void               (*on_prefs_changed)(void *ctx, const ibr_reader_prefs_t *prefs);
    void                *prefs_ctx;
} ibr_core_cfg_t;

typedef struct {
    uint32_t  provider_count;
    uint32_t  active_provider_index;
    uint64_t  active_doc_generation;
    uint64_t  total_docs_opened;
    uint32_t  stale_notifications_dropped;
    uint32_t  chapter_reloads_ok;
    uint32_t  chapter_reloads_failed;
    uint32_t  prerender_hits;
    uint32_t  prerender_jobs_done;
    ikb_err_t last_reload_err;
    bool      in_reader;
    bool      suspended;
} ibr_core_stats_t;

void      ibr_reader_prefs_default(ibr_reader_prefs_t *out_prefs);
void      ibr_core_cfg_default(ibr_core_cfg_t *out_cfg);

ikb_err_t ibr_core_create(ibr_core_t **out_core, const ibr_core_cfg_t *cfg);
void      ibr_core_destroy(ibr_core_t *core);

/* Provider hosting (ABI V2 fail-closed validation + P0-1 5-phase teardown) */
ikb_err_t ibr_core_add_provider(ibr_core_t *core,
                                const ibr_provider_t *provider,
                                void **out_provider_ctx);
ikb_err_t ibr_core_remove_provider(ibr_core_t *core,
                                   const ibr_provider_t *provider);
ikb_err_t ibr_core_switch_provider(ibr_core_t *core, uint32_t provider_index);
uint32_t  ibr_core_provider_count(const ibr_core_t *core);
uint32_t  ibr_core_active_provider_index(const ibr_core_t *core);
const ibr_provider_t *ibr_core_provider_desc(const ibr_core_t *core, uint32_t index);
void     *ibr_core_provider_ctx(const ibr_core_t *core, uint32_t index);
const ibr_host_t *ibr_core_host(const ibr_core_t *core);
const ibr_pal_t  *ibr_core_pal(const ibr_core_t *core);
const ibr_display_caps_t *ibr_core_display_caps(const ibr_core_t *core);

/* Standby lifecycle (zero open handles on suspend; fail-closed remount guard) */
void      ibr_core_suspend(ibr_core_t *core);
ikb_err_t ibr_core_resume(ibr_core_t *core);
bool      ibr_core_is_suspended(const ibr_core_t *core);

/* View polling & synchronization */
ikb_err_t ibr_core_poll_providers(ibr_core_t *core);
ikb_err_t ibr_core_sync_view(ibr_core_t *core);
const ibr_view_desc_t *ibr_core_current_view(const ibr_core_t *core);
bool      ibr_core_needs_redraw(const ibr_core_t *core);
void      ibr_core_mark_redraw(ibr_core_t *core, bool full_clean);
void      ibr_core_clear_redraw(ibr_core_t *core);
ibr_waveform_t ibr_core_select_waveform(ibr_core_t *core, bool has_gray_media);

/* Semantic list / modal / provider actions */
uint32_t  ibr_core_list_per_page(const ibr_core_t *core);
uint32_t  ibr_core_list_page(const ibr_core_t *core);
uint32_t  ibr_core_list_page_count(const ibr_core_t *core);
uint32_t  ibr_core_list_selected(const ibr_core_t *core);
void      ibr_core_list_set_selected(ibr_core_t *core, uint32_t index);
bool      ibr_core_list_set_page(ibr_core_t *core, uint32_t page);
bool      ibr_core_list_changed_since_sync(const ibr_core_t *core);
ikb_err_t ibr_core_select_item(ibr_core_t *core, uint32_t index);
ikb_err_t ibr_core_trigger_action(ibr_core_t *core, uint32_t action_id);
bool      ibr_core_go_back(ibr_core_t *core);

/* Semantic reader controls, preferences, hot-swap font & rasterized page buffer */
bool      ibr_core_in_reader(const ibr_core_t *core);
ikb_err_t ibr_core_reader_next_page(ibr_core_t *core);
ikb_err_t ibr_core_reader_prev_page(ibr_core_t *core);
ikb_err_t ibr_core_reader_next_chapter(ibr_core_t *core);
ikb_err_t ibr_core_reader_prev_chapter(ibr_core_t *core);
ikb_err_t ibr_core_reader_goto_chapter(ibr_core_t *core, uint32_t chapter_index,
                                       uint32_t text_offset);
ikb_err_t ibr_core_reader_exit(ibr_core_t *core);

ikb_err_t ibr_core_set_reader_prefs(ibr_core_t *core, const ibr_reader_prefs_t *prefs);
void      ibr_core_get_reader_prefs(const ibr_core_t *core, ibr_reader_prefs_t *out_prefs);
ikb_err_t ibr_core_set_font_size(ibr_core_t *core, uint16_t size_px);
uint16_t  ibr_core_get_font_size(const ibr_core_t *core);
ikb_err_t ibr_core_set_image_mode(ibr_core_t *core, uint8_t image_mode);
uint8_t   ibr_core_get_image_mode(const ibr_core_t *core);
ikb_err_t ibr_core_set_book_font(ibr_core_t *core, const rd_font_t *font);
ikb_err_t ibr_core_set_reader_viewport(ibr_core_t *core, uint16_t width, uint16_t height,
                                       uint16_t bottom_reserve_px);

/* Render current page into core's work_fb (using -1/+1/+2 pre-render pool).
 * Call `ibr_core_schedule_prerender()` after presenting the frame when no
 * overlay sheet covers the page. */
ikb_err_t ibr_core_render_reader_page(ibr_core_t *core, bool overlay_open,
                                      const rd_fb_t **out_fb,
                                      rd_page_info_t *out_info,
                                      ibr_waveform_t *out_wave);
void      ibr_core_schedule_prerender(ibr_core_t *core);
rd_fb_t  *ibr_core_work_fb(ibr_core_t *core);
uint16_t  ibr_core_reader_footnotes(const ibr_core_t *core,
                                    rd_page_footnote_t *out_notes,
                                    uint16_t max_notes);
const rd_session_t *ibr_core_reader_session(const ibr_core_t *core);
void      ibr_core_quiesce_prerender(ibr_core_t *core);
/* Same as ibr_core_poll_providers(), but returns immediately with
 * *out_deferred = true (and IKB_OK) while a background page pre-render batch
 * is still running, instead of blocking the caller until it finishes. Intended
 * for periodic UI-thread polling; call again on the next tick. */
ikb_err_t ibr_core_poll_providers_deferrable(ibr_core_t *core, bool *out_deferred);
void      ibr_core_get_stats(const ibr_core_t *core, ibr_core_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* IBR_CORE_H */
