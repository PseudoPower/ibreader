#ifndef IBR_SHELL_H
#define IBR_SHELL_H

#include "ibr_ui/ibr_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Declarative 5-View E-Ink UI Shell & Provider Host (`ibr_ui`)
 *
 * Pure portable C11 (< 512 B stack frame per function).
 * Supports:
 *   - Single-provider turnkey boot (zero switcher chrome);
 *   - Multi-provider boot (`local_provider` + static/dynamic plugins);
 *   - L8 / I4 / I1 software rendering (LIST, MODAL, SHEET, READER, HUD);
 *   - Monotonic `doc_generation` gating & fault-tolerant chapter reload;
 *   - Background -1 / +1 / +2 page framebuffer pre-render pool;
 *   - Zero-open-handle `suspend` / `detach_all` and seamless `resume`.
 * ------------------------------------------------------------------------- */
#define IBR_SHELL_MAX_PROVIDERS 8u
#define IBR_SHELL_MIN_FONT_PX   12u
#define IBR_SHELL_MAX_FONT_PX   72u
#define IBR_SHELL_FONT_STEP_PX  2u

typedef struct ibr_shell_s ibr_shell_t;

typedef struct {
    const ibr_pal_t *pal;
    const char      *books_dir;
    const char      *cache_dir;
    uint16_t         default_font_size_px;  /* 0 -> 28px */
    uint16_t         full_refresh_interval; /* 0 -> 12 fast turns */
    bool             enable_prerender;      /* default true */
} ibr_shell_cfg_t;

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
    bool      sheet_open;
    bool      suspended;
} ibr_shell_stats_t;

void      ibr_shell_cfg_default(ibr_shell_cfg_t *out_cfg);

ikb_err_t ibr_shell_create(ibr_shell_t **out_shell, const ibr_shell_cfg_t *cfg);
void      ibr_shell_destroy(ibr_shell_t *shell);

/* Mount or unmount a provider. Mounting 1 provider runs in turnkey single-source
 * mode; mounting >= 2 providers enables source switching in the UI. */
ikb_err_t ibr_shell_add_provider(ibr_shell_t *shell,
                                 const ibr_provider_t *provider,
                                 void **out_provider_ctx);
ikb_err_t ibr_shell_remove_provider(ibr_shell_t *shell,
                                    const ibr_provider_t *provider);
ikb_err_t ibr_shell_switch_provider(ibr_shell_t *shell, uint32_t provider_index);
uint32_t  ibr_shell_provider_count(const ibr_shell_t *shell);
void     *ibr_shell_provider_ctx(const ibr_shell_t *shell, uint32_t provider_index);
const ibr_host_t *ibr_shell_host(const ibr_shell_t *shell);

/* Explicit lifecycle transitions (also triggered by IBR_EVT_SUSPEND / RESUME) */
void      ibr_shell_suspend(ibr_shell_t *shell);
ikb_err_t ibr_shell_resume(ibr_shell_t *shell);

/* Render dirty frame, dispatch events, or run blocking UI event loop */
ikb_err_t ibr_shell_present_if_needed(ibr_shell_t *shell);
ikb_err_t ibr_shell_force_present(ibr_shell_t *shell);
ikb_err_t ibr_shell_poll_providers(ibr_shell_t *shell);
ikb_err_t ibr_shell_handle_event(ibr_shell_t *shell, const ibr_event_t *evt,
                                 bool *out_quit);
ikb_err_t ibr_shell_step(ibr_shell_t *shell, int32_t timeout_ms, bool *out_quit);
ikb_err_t ibr_shell_run(ibr_shell_t *shell);

/* Reader configuration & state inspection */
ikb_err_t           ibr_shell_set_font_size(ibr_shell_t *shell, uint16_t size_px);
uint16_t            ibr_shell_get_font_size(const ibr_shell_t *shell);
ikb_err_t           ibr_shell_set_image_mode(ibr_shell_t *shell, uint8_t image_mode);
uint8_t             ibr_shell_get_image_mode(const ibr_shell_t *shell);
ibr_view_kind_t     ibr_shell_active_view_kind(const ibr_shell_t *shell);
const rd_session_t *ibr_shell_reader_session(const ibr_shell_t *shell);
void                ibr_shell_get_stats(const ibr_shell_t *shell,
                                        ibr_shell_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* IBR_SHELL_H */
