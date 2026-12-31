#ifndef IBR_UI_LVGL_H
#define IBR_UI_LVGL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <lvgl.h>

#include "ibr_core/ibr_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Cross-Platform Default LVGL 9.x E-Ink UI Shell (`ibr_ui_lvgl`)
 *
 * Pure C11 + LVGL 9.x only — zero dependency on ESP-IDF, FreeRTOS, or SDL.
 * Renders `ibr_core_t` declarative views (LIST, MODAL, READER + Overlay
 * Settings Drawer + Provider Actions + Footnote Popup) in a high-contrast
 * monochrome E-Ink aesthetic with rounded cards and inverted active pills.
 * ------------------------------------------------------------------------- */
typedef struct ibr_lvgl_shell_s ibr_lvgl_shell_t;

typedef enum {
    IBR_LVGL_ROLE_UI_MONO      = 0,
    IBR_LVGL_ROLE_UI_AA        = 1,
    IBR_LVGL_ROLE_COVER        = 2,
    IBR_LVGL_ROLE_ILLUSTRATION = 3,
    IBR_LVGL_ROLE_FAST_MONO    = 4,
    IBR_LVGL_ROLE_QR           = 5
} ibr_lvgl_content_role_t;

typedef struct {
    const lv_font_t *font_body;      /* normal text / buttons (~25-30px on 684w) */
    const lv_font_t *font_emphasis;  /* bold titles / headings (~28-30px on 684w) */
    const lv_font_t *font_caption;   /* metadata / status / footer (~22-25px on 684w) */
    bool             dark_mode;      /* false: white bg + black fg; true: inverted */
    bool             use_direct_i1;  /* optional direct-I1 without 8B LVGL palette */
    uint16_t         direct_i1_flag; /* host-specific lv_image_header_t.flags when use_direct_i1 */
} ibr_lvgl_theme_t;

typedef struct {
    ibr_core_t      *core;             /* headless core (required) */
    bool             owns_core;        /* if true, destroy also calls ibr_core_destroy */
    lv_obj_t        *parent;           /* container for non-reader views (LIST / MODAL) */
    lv_obj_t        *reader_parent;    /* fullscreen container for READER (NULL -> parent) */
    uint16_t         disp_w;           /* logical screen width (0 -> LV_HOR_RES) */
    uint16_t         disp_h;           /* logical screen height (0 -> LV_VER_RES) */
    uint16_t         status_bar_h;     /* host top status bar height for reader overlay top bar */
    bool             show_own_header;  /* true on standalone desktop/RPi; false when host owns header */
    ibr_lvgl_theme_t theme;

    /* Optional host hooks (all nullable for standalone cross-platform use) */
    void        (*on_chrome_visibility)(void *ctx, bool fullscreen_reader, bool show_status_bar);
    void        (*on_request_refresh)(void *ctx, ibr_waveform_t wave);
    void        (*on_set_content_role)(void *ctx, lv_obj_t *obj, ibr_lvgl_content_role_t role);
    void        (*on_exit_requested)(void *ctx);
    bool        (*on_open_font_picker)(void *ctx);
    const char *(*get_font_summary)(void *ctx, char *buf, size_t cap);
    bool        (*on_reader_tap)(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h);
    void         *host_ctx;
    void        (*on_attach_haptic)(void *ctx, lv_obj_t *obj);
} ibr_lvgl_cfg_t;

void      ibr_lvgl_cfg_default(ibr_lvgl_cfg_t *out_cfg);
ikb_err_t ibr_lvgl_shell_create(ibr_lvgl_shell_t **out_shell, const ibr_lvgl_cfg_t *cfg);
void      ibr_lvgl_shell_destroy(ibr_lvgl_shell_t *shell);

/* Sync provider view + update LVGL widgets when dirty (must run on LVGL thread) */
ikb_err_t ibr_lvgl_shell_sync(ibr_lvgl_shell_t *shell, bool force);
ikb_err_t ibr_lvgl_shell_poll(ibr_lvgl_shell_t *shell);

/* Key & navigation dispatch */
bool      ibr_lvgl_shell_handle_key(ibr_lvgl_shell_t *shell, ibr_key_t key);
bool      ibr_lvgl_shell_handle_back(ibr_lvgl_shell_t *shell);

/* Reader overlay helpers (for host tap-zone integration) */
void      ibr_lvgl_shell_toggle_menu(ibr_lvgl_shell_t *shell);
void      ibr_lvgl_shell_close_overlays(ibr_lvgl_shell_t *shell);

/* Theme & standby delegation */
void      ibr_lvgl_shell_set_theme(ibr_lvgl_shell_t *shell, const ibr_lvgl_theme_t *theme);
void      ibr_lvgl_shell_suspend(ibr_lvgl_shell_t *shell);
ikb_err_t ibr_lvgl_shell_resume(ibr_lvgl_shell_t *shell);

/* Inspection */
ibr_core_t *ibr_lvgl_shell_core(const ibr_lvgl_shell_t *shell);
bool        ibr_lvgl_shell_is_menu_open(const ibr_lvgl_shell_t *shell);
bool        ibr_lvgl_shell_is_footnotes_open(const ibr_lvgl_shell_t *shell);

#ifdef __cplusplus
}
#endif

#endif /* IBR_UI_LVGL_H */
