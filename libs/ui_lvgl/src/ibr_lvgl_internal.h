#ifndef IBR_LVGL_INTERNAL_H
#define IBR_LVGL_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <lvgl.h>

#include "ibr_ui_lvgl/ibr_ui_lvgl.h"

#define IBR_LVGL_MAX_COVERS  5u
#define IBR_LVGL_MAX_NOTES   8u
#define IBR_LVGL_MAX_TB_BTNS 10u

typedef enum {
    IBR_LV_OVERLAY_NONE      = 0,
    IBR_LV_OVERLAY_PROGRESS  = 1,
    IBR_LV_OVERLAY_TYPO      = 2,
    IBR_LV_OVERLAY_TYPO_MORE = 3,
    IBR_LV_OVERLAY_ACTIONS   = 4,
    IBR_LV_OVERLAY_FOOTNOTES = 5
} ibr_lv_overlay_t;

typedef enum {
    IBR_LV_CHEVRON_LEFT  = 0,
    IBR_LV_CHEVRON_DOWN  = 1,
    IBR_LV_CHEVRON_RIGHT = 2
} ibr_lv_chevron_t;

typedef struct {
    uint8_t       *buf;
    size_t         buf_bytes;
    lv_image_dsc_t dsc;
} ibr_lv_img_buf_t;

struct ibr_lvgl_shell_s {
    ibr_core_t      *core;
    bool             owns_core;
    ibr_pal_t        pal;
    lv_obj_t        *parent;
    lv_obj_t        *reader_parent;
    lv_obj_t        *body_root;      /* child of parent for LIST / MODAL */
    lv_obj_t        *reader_root;    /* child of reader_parent for READER */
    lv_obj_t        *page_img;       /* persistent lv_image inside reader_root */
    lv_obj_t        *reader_chrome;  /* child container for footer / overlay / popup */
    uint16_t         disp_w;
    uint16_t         disp_h;
    uint16_t         status_bar_h;
    bool             show_own_header;
    ibr_lvgl_theme_t theme;

    /* Host callbacks */
    void        (*on_chrome_visibility)(void *ctx, bool fullscreen_reader, bool show_status_bar);
    void        (*on_request_refresh)(void *ctx, ibr_waveform_t wave);
    void        (*on_set_content_role)(void *ctx, lv_obj_t *obj, ibr_lvgl_content_role_t role);
    void        (*on_exit_requested)(void *ctx);
    bool        (*on_open_font_picker)(void *ctx);
    const char *(*get_font_summary)(void *ctx, char *buf, size_t cap);
    bool        (*on_reader_tap)(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h);
    void        (*on_attach_haptic)(void *ctx, lv_obj_t *obj);
    void         *host_ctx;

    /* Owned LVGL pixel buffers (PSRAM via pal.large_alloc) */
    ibr_lv_img_buf_t page_l8;
    ibr_lv_img_buf_t page_i1;
    uint16_t         page_w;
    uint16_t         page_h;
    ibr_lv_img_buf_t qr_img;
    ibr_lv_img_buf_t cover_imgs[IBR_LVGL_MAX_COVERS];

    /* Active UI state */
    ibr_lv_overlay_t overlay;
    bool             list_menu_open;
    uint16_t         fn_index;
    bool             last_fullscreen;
    bool             last_status_bar;
    bool             chrome_initialized;
    bool             page_dirty;

    /* Off-stack scratch structs & string buffers (< 512 B stack budget!) */
    ibr_list_item_t    scratch_item;
    rd_page_info_t     scratch_pinfo;
    ibr_reader_prefs_t scratch_prefs;
    rd_page_footnote_t scratch_notes[IBR_LVGL_MAX_NOTES];
    char               fmt_a[160];
    char               fmt_b[160];
    char               fmt_c[96];
};

/* Scaling & theme helpers (ibr_lvgl_style.c) */
int32_t          ibr_lv_sx(const ibr_lvgl_shell_t *sh, int32_t px_684);
int32_t          ibr_lv_sy(const ibr_lvgl_shell_t *sh, int32_t px_1216);
lv_color_t       ibr_lv_fg(const ibr_lvgl_shell_t *sh);
lv_color_t       ibr_lv_bg(const ibr_lvgl_shell_t *sh);
const lv_font_t *ibr_lv_font_body(const ibr_lvgl_shell_t *sh);
const lv_font_t *ibr_lv_font_emphasis(const ibr_lvgl_shell_t *sh);
const lv_font_t *ibr_lv_font_caption(const ibr_lvgl_shell_t *sh);

void *ibr_lv_fast_alloc(const ibr_lvgl_shell_t *sh, size_t sz);
void  ibr_lv_fast_free(const ibr_lvgl_shell_t *sh, void *ptr);
void *ibr_lv_large_alloc(const ibr_lvgl_shell_t *sh, size_t sz);
void  ibr_lv_large_free(const ibr_lvgl_shell_t *sh, void *ptr);
void  ibr_lv_img_buf_free(ibr_lvgl_shell_t *sh, ibr_lv_img_buf_t *ib);

/* Integer-scaled or native L8/I1 bitmap upload into LVGL descriptors */
bool ibr_lv_upload_l8_bitmap(ibr_lvgl_shell_t *sh, ibr_lv_img_buf_t *dst,
                             const rd_bitmap_t *src, uint16_t max_w, uint16_t max_h,
                             bool integer_scale);
bool ibr_lv_upload_page_fb(ibr_lvgl_shell_t *sh, const rd_fb_t *fb,
                           bool want_gray, const lv_image_dsc_t **out_dsc,
                           bool *out_has_mid_gray);

/* Zero-stdio string formatting */
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} ibr_lv_sb_t;

void ibr_lv_sb_init(ibr_lv_sb_t *sb, char *buf, size_t cap);
void ibr_lv_sb_ch(ibr_lv_sb_t *sb, char c);
void ibr_lv_sb_str(ibr_lv_sb_t *sb, const char *s);
void ibr_lv_sb_slice(ibr_lv_sb_t *sb, const char *s, size_t n);
void ibr_lv_sb_u32(ibr_lv_sb_t *sb, uint32_t v);

/* Shared widget factories (ibr_lvgl_style.c) */
lv_obj_t *ibr_lv_make_box(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h);
lv_obj_t *ibr_lv_make_label(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                            const char *text, const lv_font_t *font,
                            lv_text_align_t align, bool wrap);
lv_obj_t *ibr_lv_make_pill_btn(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                               const char *label, int32_t x, int32_t y,
                               int32_t w, int32_t h, bool active,
                               lv_event_cb_t cb, void *user_data);
lv_obj_t *ibr_lv_make_chevron_btn(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                                  ibr_lv_chevron_t dir, int32_t x, int32_t y,
                                  int32_t w, int32_t h,
                                  lv_event_cb_t cb, void *user_data);
lv_obj_t *ibr_lv_make_row_btn(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                              const char *title, const char *right_text,
                              int32_t x, int32_t y, int32_t w, int32_t h,
                              bool show_chevron, bool active, bool show_divider,
                              lv_event_cb_t cb, void *user_data);
lv_obj_t *ibr_lv_make_switch_row(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                                 const char *title, int32_t x, int32_t y,
                                 int32_t w, int32_t h, bool is_on,
                                 bool show_divider,
                                 lv_event_cb_t cb, void *user_data);
void      ibr_lv_make_divider(const ibr_lvgl_shell_t *sh, lv_obj_t *parent,
                              int32_t x, int32_t y, int32_t w);
void      ibr_lv_set_role(const ibr_lvgl_shell_t *sh, lv_obj_t *obj,
                          ibr_lvgl_content_role_t role);
void      ibr_lv_attach_haptic(const ibr_lvgl_shell_t *sh, lv_obj_t *obj);

/* View builders (ibr_lvgl_views.c) */
void ibr_lv_render_list_view(ibr_lvgl_shell_t *sh);
void ibr_lv_render_modal_view(ibr_lvgl_shell_t *sh);
void ibr_lv_render_reader_view(ibr_lvgl_shell_t *sh, bool re_raster);

/* Shell callbacks invoked from widget event handlers (ibr_lvgl_shell.c) */
void ibr_lv_request_sync(ibr_lvgl_shell_t *sh, bool full_clean);

#endif /* IBR_LVGL_INTERNAL_H */
