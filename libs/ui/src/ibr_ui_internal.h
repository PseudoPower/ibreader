#ifndef IBR_UI_INTERNAL_H
#define IBR_UI_INTERNAL_H

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ikb/ikb_book.h"
#include "ikb/ikb_chapter.h"
#include "ikb/ikb_codec.h"
#include "ikb/ikb_types.h"
#include "ibr_pal/ibr_pal.h"
#include "ibr_ui/ibr_local_provider.h"
#include "ibr_ui/ibr_plugin.h"
#include "ibr_ui/ibr_provider.h"
#include "ibr_ui/ibr_shell.h"

/* -------------------------------------------------------------------------
 * Pure C11 zero-stdio integer/string formatting helpers (< 64 B stack)
 * ------------------------------------------------------------------------- */
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} ibr_strbuf_t;

void ibr_sb_init(ibr_strbuf_t *sb, char *buf, size_t cap);
void ibr_sb_ch(ibr_strbuf_t *sb, char c);
void ibr_sb_str(ibr_strbuf_t *sb, const char *s);
void ibr_sb_slice(ibr_strbuf_t *sb, const char *s, size_t n);
void ibr_sb_u32(ibr_strbuf_t *sb, uint32_t v);
void ibr_sb_i32(ibr_strbuf_t *sb, int32_t v);

/* -------------------------------------------------------------------------
 * Pure-integer L8 / I4 / I1 2D Framebuffer Primitives (ibr_ui_draw.c)
 * ------------------------------------------------------------------------- */
size_t          ibr_utf8_decode_one(const char *s, size_t len, uint32_t *out_cp);
bool            ibr_is_ignorable_cp(uint32_t cp);
const rd_face_t *ibr_resolve_ui_face(const rd_font_t *font, uint16_t size_px, bool bold);
int32_t         ibr_measure_cp(const rd_face_t *face, uint32_t cp);
int32_t         ibr_measure_utf8(const rd_face_t *face, const char *str, size_t len);

void ibr_fb_clear(rd_fb_t *fb, uint8_t gray_l8);
void ibr_fb_fill_rect(rd_fb_t *fb, int32_t x, int32_t y, int32_t w, int32_t h,
                      uint8_t gray_l8);
void ibr_fb_stroke_rect(rd_fb_t *fb, int32_t x, int32_t y, int32_t w, int32_t h,
                        int32_t thick, uint8_t gray_l8);
void ibr_fb_invert_rect(rd_fb_t *fb, int32_t x, int32_t y, int32_t w, int32_t h);
void ibr_fb_dim_backdrop(rd_fb_t *fb);
void ibr_fb_blit_l8(rd_fb_t *fb, int32_t dst_x, int32_t dst_y,
                    int32_t dst_w, int32_t dst_h,
                    const rd_bitmap_t *bmp, bool dither_bayer4);

int32_t ibr_fb_draw_utf8_clipped(rd_fb_t *fb, const rd_face_t *face,
                                 int32_t x, int32_t baseline_y, int32_t max_w,
                                 const char *str, size_t len,
                                 bool bold, uint8_t fg_l8);

int32_t ibr_fb_draw_utf8_wrapped(rd_fb_t *fb, const rd_face_t *face,
                                 int32_t x, int32_t y, int32_t max_w, int32_t max_h,
                                 const char *str, size_t len,
                                 uint8_t fg_l8, bool align_center);

/* -------------------------------------------------------------------------
 * Shell internal types & pre-render pool (ibr_shell.c / ibr_ui_views.c)
 * ------------------------------------------------------------------------- */
#define IBR_PRERENDER_SLOTS       3u
#define IBR_SHEET_MAX_ITEMS       16u
#define IBR_MAX_TOOLBAR_BTNS      10u
#define IBR_MAX_MODAL_BTNS        8u
#define IBR_SYNTH_SWITCH_ACT_ID   0x7FFFFFFEu

typedef enum {
    IBR_SHEET_CLOSED    = 0,
    IBR_SHEET_MAIN      = 1,
    IBR_SHEET_FOOTNOTES = 2
} ibr_sheet_mode_t;

typedef enum {
    IBR_SITEM_FONT_DEC  = 1,
    IBR_SITEM_FONT_INC  = 2,
    IBR_SITEM_IMG_MODE  = 3,
    IBR_SITEM_FOOTNOTES = 4,
    IBR_SITEM_PROVIDER  = 5,
    IBR_SITEM_EXIT_BOOK = 6,
    IBR_SITEM_CLOSE     = 7
} ibr_sheet_item_kind_t;

typedef struct {
    int16_t x;
    int16_t y;
    int16_t w;
    int16_t h;
} ibr_rect_t;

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
} ibr_prerender_slot_t;

typedef struct {
    const ibr_provider_t *prov;
    void                 *ctx;
} ibr_mounted_prov_t;

struct ibr_shell_s {
    ibr_pal_t             pal;
    ibr_host_t            host;
    ibr_display_caps_t    caps;
    char                 *books_dir_copy;
    char                 *cache_dir_copy;

    ibr_mounted_prov_t    providers[IBR_SHELL_MAX_PROVIDERS];
    uint32_t              provider_count;
    uint32_t              active_prov;

    /* Primary software framebuffer */
    rd_fb_t               work_fb;
    size_t                work_fb_bytes;

    /* Cached view descriptor & scratch structs (kept off stack for <512B frame!) */
    ibr_view_desc_t       cur_view;
    ibr_list_item_t       scratch_item;
    rd_session_cfg_t      scratch_scfg;
    rd_page_info_t        scratch_pinfo;
    rd_page_footnote_t    scratch_notes[8];
    char                  fmt_a[128];
    char                  fmt_b[128];

    /* List navigation state, distinct-list view tracking & hit rects */
    bool                  has_last_view;
    ibr_view_kind_t       last_view_kind;
    bool                  last_list_was_shelf;
    uint64_t              active_list_sig;
    bool                  has_saved_shelf[IBR_SHELL_MAX_PROVIDERS];
    uint64_t              saved_shelf_sig[IBR_SHELL_MAX_PROVIDERS];
    uint32_t              saved_shelf_selected[IBR_SHELL_MAX_PROVIDERS];
    uint32_t              list_selected;
    uint32_t              list_page;
    bool                  list_focus_toolbar;
    uint8_t               list_toolbar_focus;
    uint8_t               hit_toolbar_count;
    ibr_rect_t            hit_toolbar[IBR_MAX_TOOLBAR_BTNS];
    uint32_t              hit_toolbar_act[IBR_MAX_TOOLBAR_BTNS];
    uint8_t               hit_row_count;
    ibr_rect_t            hit_rows[12];
    ibr_rect_t            hit_prev_page;
    ibr_rect_t            hit_next_page;

    /* Modal navigation state & hit rects */
    uint8_t               modal_btn_focus;
    uint8_t               modal_last_count;
    uint8_t               hit_modal_count;
    ibr_rect_t            hit_modal_btns[IBR_MAX_MODAL_BTNS];
    ibr_rect_t            hit_switch_pill;

    /* Active reading session & monotonic doc_generation state */
    bool                  in_reader;
    rd_session_t          session;
    ibr_doc_hooks_t       doc_hooks;
    bool                  has_doc_hooks;
    void                 *doc_ctx;
    void                 *doc_source_ctx;
    uint64_t              provider_doc_token;
    uint64_t              next_doc_gen;
    uint64_t              active_doc_gen;
    uint32_t              layout_epoch;
    uint64_t              last_turn_us;
    uint32_t              prefetched_for_chapter;
    uint16_t              font_size_px;
    uint8_t               image_mode;
    uint16_t              full_refresh_interval;
    uint16_t              ui_fast_streak;

    /* Reader overlay sheet (IBR_VIEW_SHEET) */
    ibr_sheet_mode_t      sheet_mode;
    uint8_t               sheet_focus;
    uint8_t               sheet_count;
    uint8_t               sheet_kinds[IBR_SHEET_MAX_ITEMS];
    uint32_t              sheet_act_ids[IBR_SHEET_MAX_ITEMS];
    const char           *sheet_labels[IBR_SHEET_MAX_ITEMS];
    ibr_rect_t            hit_sheet_card;
    ibr_rect_t            hit_sheet_rows[IBR_SHEET_MAX_ITEMS];
    uint16_t              fn_scroll;

    /* Background -1 / +1 / +2 page framebuffer pre-render pool */
    bool                  enable_prerender;
    bool                  prerender_busy;
    ibr_prerender_slot_t  prerender[IBR_PRERENDER_SLOTS];

    /* Lifecycle & telemetry counters */
    bool                  suspended;
    bool                  needs_redraw;
    bool                  force_full_clean;
    uint32_t              stale_notifications_dropped;
    uint32_t              chapter_reloads_ok;
    uint32_t              chapter_reloads_failed;
    uint32_t              prerender_hits;
    _Atomic uint32_t      prerender_jobs_done;
    ikb_err_t             last_reload_err;
};

static inline bool ibr_rect_contains(const ibr_rect_t *r, int16_t x, int16_t y) {
    return r != NULL && r->w > 0 && r->h > 0
        && x >= r->x && x < (int16_t)(r->x + r->w)
        && y >= r->y && y < (int16_t)(r->y + r->h);
}

/* View renderers (ibr_ui_views.c) */
void ibr_ui_populate_sheet_items(ibr_shell_t *sh);
void ibr_ui_render_list_view(ibr_shell_t *sh);
void ibr_ui_render_modal_view(ibr_shell_t *sh);
void ibr_ui_render_reader_chrome(ibr_shell_t *sh);
void ibr_ui_render_sheet_overlay(ibr_shell_t *sh);

#endif /* IBR_UI_INTERNAL_H */
