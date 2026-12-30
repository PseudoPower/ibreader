#ifndef IBR_PAL_H
#define IBR_PAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ikb/ikb_types.h"
#include "reader/rd_font.h"
#include "reader/rd_render.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Cross-Platform E-Ink Platform Abstraction Layer (PAL / infra)
 * Shared across ESP32-S31 (4bpp EPDiy), ESP32-S3 (1bpp SSD1677),
 * Raspberry Pi (Linux SPI / IT8951 / fbdev), and Desktop SDL2 simulator.
 * ------------------------------------------------------------------------- */

typedef enum {
    IBR_WAVE_FAST_MONO  = 0, /* DU / A2 1-bit fast partial refresh */
    IBR_WAVE_GRAY_GC16  = 1, /* 16-level grayscale refresh for illustrations / AA */
    IBR_WAVE_FULL_CLEAN = 2  /* Full flash anti-ghosting refresh */
} ibr_waveform_t;

typedef struct {
    uint16_t        width;
    uint16_t        height;
    uint8_t         gray_levels;  /* 2 for 1-bit S3 panels, 16 for 4-bit S31/Carta */
    ikb_pixel_fmt_t native_fmt;   /* IKB_PIX_I1, IKB_PIX_I4, or IKB_PIX_L8 */
    bool            has_touch;
    bool            has_frontlight;
} ibr_display_caps_t;

typedef struct {
    void      (*get_caps)(void *ctx, ibr_display_caps_t *out_caps);
    ikb_err_t (*present)(void *ctx, const rd_fb_t *fb, ibr_waveform_t wave);
    void       *ctx;
} ibr_pal_display_t;

typedef enum {
    IBR_KEY_NONE = 0,
    IBR_KEY_NEXT,
    IBR_KEY_PREV,
    IBR_KEY_SELECT,
    IBR_KEY_BACK,
    IBR_KEY_MENU,
    IBR_KEY_HOME
} ibr_key_t;

typedef enum {
    IBR_EVT_NONE = 0,
    IBR_EVT_KEY,
    IBR_EVT_TAP,
    IBR_EVT_WAKE,
    IBR_EVT_SUSPEND,
    IBR_EVT_RESUME,
    IBR_EVT_QUIT
} ibr_event_type_t;

typedef struct {
    ibr_event_type_t type;
    ibr_key_t        key;
    int16_t          x;
    int16_t          y;
} ibr_event_t;

typedef struct {
    /* Wait up to timeout_ms (< 0: block indefinitely; 0: non-blocking poll) */
    bool (*poll_event)(void *ctx, int32_t timeout_ms, ibr_event_t *out_evt);
    /* Wake the UI event loop from a background worker thread/task */
    void (*wake_ui)(void *ctx);
    void  *ctx;
} ibr_pal_input_t;

typedef void (*ibr_job_fn)(void *arg);

typedef struct {
    /* Submit async IO/network or low-priority pre-render job */
    ikb_err_t (*submit_io)(void *ctx, ibr_job_fn fn, void *arg);
    ikb_err_t (*submit_prerender)(void *ctx, ibr_job_fn fn, void *arg);
    /* Optional: drain queued & running pre-render jobs before mutating rd_session */
    void      (*wait_prerender)(void *ctx);
    /* Optional: drain ALL queued & running IO and pre-render jobs (suspend/unload) */
    void      (*wait_idle)(void *ctx);
    uint64_t  (*clock_us)(void *ctx);
    void       *ctx;
} ibr_pal_task_t;

/* Return true from directory enumeration callback to continue, false to stop */
typedef bool (*ibr_fs_dir_cb)(const char *name, bool is_dir, void *cb_ctx);

typedef struct {
    ikb_err_t (*open_read)(void *ctx, const char *path, ikb_io_t *out_io);
    void      (*close_io)(void *ctx, ikb_io_t *io);
    /* Detach/reattach underlying FILE* across ESP32 shallow-sleep SD unmount */
    void      (*detach_all)(void *ctx);
    ikb_err_t (*reattach_all)(void *ctx);
    /* Crash-safe .tmp + fsync + .bak commit & InkBook-only boot recovery */
    ikb_err_t (*atomic_write)(void *ctx, const char *path,
                              const void *data, size_t len);
    ikb_err_t (*recover_dir)(void *ctx, const char *dir_path);
    /* Optional directory enumeration & symlink-aware subpath test for shelf scan */
    ikb_err_t (*list_dir)(void *ctx, const char *dir_path,
                          ibr_fs_dir_cb cb, void *cb_ctx);
    bool      (*is_subpath)(void *ctx, const char *candidate_path,
                            const char *root_dir);
    void       *ctx;
} ibr_pal_fs_t;

typedef struct {
    int8_t (*battery_percent)(void *ctx); /* -1 if unavailable */
    bool   (*network_online)(void *ctx);
    /* Delegate to firmware/OS Wi-Fi settings page when user requests network setup */
    void   (*open_network_settings)(void *ctx);
    void    *ctx;
} ibr_pal_sys_t;

typedef struct {
    ikb_alloc_t        fast_alloc;   /* small control structs */
    ikb_alloc_t        large_alloc;  /* PSRAM / page buffers / chapter payloads */
    size_t           (*large_free_bytes)(void *mem_ctx);
    void              *mem_ctx;
    ibr_pal_display_t  display;
    ibr_pal_input_t    input;
    ibr_pal_task_t     task;
    ibr_pal_fs_t       fs;
    ibr_pal_sys_t      sys;
    rd_font_t          ui_font;
    rd_font_t          book_font;
    rd_image_decoder_t image_decoder;
} ibr_pal_t;

#ifdef __cplusplus
}
#endif

#endif /* IBR_PAL_H */
