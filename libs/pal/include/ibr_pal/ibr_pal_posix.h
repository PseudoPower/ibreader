#ifndef IBR_PAL_POSIX_H
#define IBR_PAL_POSIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ibr_pal/ibr_pal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * POSIX / Headless / Desktop SDL2 Platform Abstraction Layer (`ibr_pal_posix`)
 *
 * Provides:
 *   - Hardware profiles: `IBR_PROFILE_S31` (684x1216 4bpp I4 + touch),
 *     `IBR_PROFILE_S3` (480x800 1bpp I1 button-only), or custom geometry;
 *   - Thread-safe `fast_alloc` / `large_alloc` with quota simulation & leak stats;
 *   - Thread-safe `pread` file registry with `detach_all` / `reattach_all`,
 *     I/O fault injection, crash-safe `atomic_write`, and InkBook-scoped
 *     recursive `recover_dir`;
 *   - Background `io` + `prerender` pthreads with `wait_prerender` / `wait_idle`
 *     plus deterministic `manual_io` out-of-order job stepping for race tests;
 *   - Thread-safe event ring buffer & headless framebuffer snapshot capture.
 * ------------------------------------------------------------------------- */
typedef enum {
    IBR_PROFILE_CUSTOM = 0,
    IBR_PROFILE_S31    = 1, /* 684x1216, gray_levels=16, IKB_PIX_I4, touch=true */
    IBR_PROFILE_S3     = 2  /* 480x800,  gray_levels=2,  IKB_PIX_I1, touch=false */
} ibr_hw_profile_t;

typedef void (*ibr_pal_present_hook_fn)(void *user_ctx, const rd_fb_t *fb,
                                        ibr_waveform_t wave);
typedef void (*ibr_pal_net_setup_hook_fn)(void *user_ctx);

typedef struct {
    ibr_hw_profile_t          profile;
    uint16_t                  custom_width;
    uint16_t                  custom_height;
    uint8_t                   custom_gray_levels;
    ikb_pixel_fmt_t           custom_fmt;
    bool                      custom_has_touch;
    bool                      custom_has_frontlight;
    size_t                    fast_quota_bytes;  /* 0 = unlimited */
    size_t                    large_quota_bytes; /* 0 = unlimited (reports 64 MiB free) */
    const char               *ui_ttf_path;       /* NULL = built-in bitmap font */
    const char               *book_ttf_path;     /* NULL = built-in bitmap font */
    bool                      manual_io_mode;    /* true = hold submit_io for test stepping */
    int8_t                    battery_percent;   /* -1..100 (default 100) */
    bool                      network_online;    /* default true */
    ibr_pal_present_hook_fn   on_present;
    void                     *on_present_ctx;
    ibr_pal_net_setup_hook_fn on_open_network_settings;
    void                     *on_net_ctx;
} ibr_pal_posix_cfg_t;

typedef struct {
    size_t fast_live_bytes;
    size_t fast_live_blocks;
    size_t fast_peak_bytes;
    size_t large_live_bytes;
    size_t large_live_blocks;
    size_t large_peak_bytes;
    size_t large_quota_bytes;
    size_t large_oom_count;
} ibr_pal_mem_stats_t;

typedef struct ibr_pal_posix_s ibr_pal_posix_t;

void      ibr_pal_posix_cfg_default(ibr_pal_posix_cfg_t *out_cfg,
                                    ibr_hw_profile_t profile);

ikb_err_t ibr_pal_posix_init(ibr_pal_posix_t **out_posix,
                             const ibr_pal_posix_cfg_t *cfg,
                             ibr_pal_t *out_pal);
void      ibr_pal_posix_destroy(ibr_pal_posix_t *p);

/* Event injection & system status simulation */
bool      ibr_pal_posix_push_event(ibr_pal_posix_t *p, const ibr_event_t *evt);
bool      ibr_pal_posix_push_key(ibr_pal_posix_t *p, ibr_key_t key);
bool      ibr_pal_posix_push_tap(ibr_pal_posix_t *p, int16_t x, int16_t y);
void      ibr_pal_posix_set_battery(ibr_pal_posix_t *p, int8_t percent);
void      ibr_pal_posix_set_online(ibr_pal_posix_t *p, bool online);

/* Headless framebuffer snapshot inspection */
bool      ibr_pal_posix_get_last_frame(const ibr_pal_posix_t *p,
                                       rd_fb_t *out_fb,
                                       ibr_waveform_t *out_wave,
                                       uint32_t *out_present_count);
ikb_err_t ibr_pal_posix_copy_last_frame_l8(const ibr_pal_posix_t *p,
                                           uint8_t *dst_l8, size_t dst_cap);
uint32_t  ibr_pal_posix_waveform_count(const ibr_pal_posix_t *p,
                                       ibr_waveform_t wave);

/* Memory quota & leak tracking */
void      ibr_pal_posix_mem_stats(const ibr_pal_posix_t *p,
                                  ibr_pal_mem_stats_t *out_stats);
void      ibr_pal_posix_set_large_quota(ibr_pal_posix_t *p, size_t quota_bytes);

/* Filesystem handle count & deterministic I/O error injection */
size_t    ibr_pal_posix_open_file_count(const ibr_pal_posix_t *p);
size_t    ibr_pal_posix_registered_io_count(const ibr_pal_posix_t *p);
void      ibr_pal_posix_inject_io_error(ibr_pal_posix_t *p, size_t fail_next_reads);

/* Manual IO task stepping for deterministic cross-book race testing */
void      ibr_pal_posix_set_manual_io(ibr_pal_posix_t *p, bool manual);
size_t    ibr_pal_posix_pending_io_count(const ibr_pal_posix_t *p);
bool      ibr_pal_posix_step_io(ibr_pal_posix_t *p);
bool      ibr_pal_posix_step_io_at(ibr_pal_posix_t *p, size_t queue_index);

#ifdef __cplusplus
}
#endif

#endif /* IBR_PAL_POSIX_H */
