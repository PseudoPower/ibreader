/* Headless LVGL 9.x host test for ibr_core + ibr_ui_lvgl (ASan + UBSan) */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <lvgl.h>

#include "ibr_core/ibr_core.h"
#include "ibr_pal/ibr_pal_posix.h"
#include "ibr_ui/ibr_local_provider.h"
#include "ibr_ui_lvgl/ibr_ui_lvgl.h"
#include "ikb/ikb_book.h"
#include "ikb/ikb_chapter.h"
#include "ikb/ikb_codec.h"
#include "ikb_stdio.h"

/* -------------------------------------------------------------------------
 * Minimal synthetic provider cycling through MODAL (QR + Card), LIST, READER
 * ------------------------------------------------------------------------- */
typedef enum {
    MVIEW_QR     = 0,
    MVIEW_CARD   = 1,
    MVIEW_SHELF  = 2,
    MVIEW_READER = 3
} mock_view_t;

typedef struct {
    mock_view_t        screen;
    ibr_host_t         host;
    rd_bitmap_t        qr_bmp;
    rd_bitmap_t        cover_bmp;
    uint8_t            qr_pixels[32 * 32];
    uint8_t            cover_pixels[24 * 32];
    uint32_t           last_action;
    uint32_t           last_selected;
    uint32_t           open_count;
    uint32_t           close_count;
    uint32_t           pos_changes;
    uint32_t           prefetch_calls;
    uint32_t           last_prefetch_idx;
    uint32_t           last_prefetch_uid;
    uint64_t           doc_gen;
    uint32_t           suspend_count;
    uint32_t           resume_count;
    bool               ch1_missing;
    ikb_grow_io_t      ikc_grow;
    ikb_grow_io_t      ikc_grow_1;
    ikb_mem_io_t       ikc_mem;
    ikb_mem_io_t       ikc_mem_1;
    ikb_io_t           ikc_ro;
    ikb_io_t           ikc_ro_1;
    uint32_t           text_len;
    rd_source_t        rd_src;
} mock_ctx_t;

static const ibr_action_item_t k_qr_btns[] = {
    { 101u, "扫码登录", true  },
    { 102u, "网络设置", false }
};
static const ibr_action_item_t k_card_btns[] = {
    { 201u, "采用云端", true  },
    { 202u, "保留本地", false },
    { 203u, "稍后处理", false }
};
static const ibr_action_item_t k_shelf_tb[] = {
    { 301u, "刷新", false },
    { 302u, "缓存", false },
    { 303u, "同步", false },
    { 304u, "账号", false }
};
static const ibr_action_item_t k_reader_menu[] = {
    { 401u, "目录与离线管理", false },
    { 402u, "同步云端进度",   false },
    { 403u, "返回书架",       false }
};

static uint32_t src_chapter_count(void *raw) { (void)raw; return 2u; }
static ikb_err_t src_chapter_meta(void *raw, uint32_t idx, rd_chapter_meta_t *out) {
    mock_ctx_t *m = (mock_ctx_t *)raw;
    memset(out, 0, sizeof(*out));
    out->chapter_uid   = 100u + idx;
    out->text_raw_size = m->text_len;
    out->missing       = (idx == 1u) ? m->ch1_missing : false;
    return IKB_OK;
}
static ikb_err_t src_open_chapter(void *raw, uint32_t idx, ikc_reader_t *out_reader) {
    mock_ctx_t *m = (mock_ctx_t *)raw;
    if (idx == 1u) {
        if (m->ch1_missing) {
            return IKB_ERR_NOT_FOUND;
        }
        ikb_mem_io_init_ro(&m->ikc_mem_1, m->ikc_grow_1.data, m->ikc_grow_1.size, &m->ikc_ro_1);
        return ikc_open(out_reader, &m->ikc_ro_1, NULL);
    }
    ikb_mem_io_init_ro(&m->ikc_mem, m->ikc_grow.data, m->ikc_grow.size, &m->ikc_ro);
    return ikc_open(out_reader, &m->ikc_ro, NULL);
}
static void src_close_chapter(void *raw, uint32_t idx, ikc_reader_t *r) {
    (void)raw; (void)idx; (void)r;
}

static void hook_open(void *d, uint64_t g) {
    mock_ctx_t *m = (mock_ctx_t *)d;
    m->open_count++;
    m->doc_gen = g;
}
static void hook_pos(void *d, uint32_t c, rd_position_t p, uint32_t pi, uint32_t pc, uint32_t dt) {
    (void)c; (void)p; (void)pi; (void)pc; (void)dt;
    ((mock_ctx_t *)d)->pos_changes++;
}
static void hook_prefetch(void *d, uint32_t next_idx, uint32_t next_uid) {
    mock_ctx_t *m = (mock_ctx_t *)d;
    m->prefetch_calls++;
    m->last_prefetch_idx = next_idx;
    m->last_prefetch_uid = next_uid;
}
static void hook_close(void *d) { ((mock_ctx_t *)d)->close_count++; }

static const ibr_doc_hooks_t k_hooks = {
    hook_open, hook_pos, NULL, hook_prefetch, NULL, hook_close
};

static bool build_test_ikc_one(ikb_grow_io_t *grow, uint32_t uid, const char *para,
                               uint32_t *out_len) {
    size_t plen = strlen(para);
    size_t total = plen * 20u + 19u;
    char *txt = (char *)malloc(total + 1u);
    assert(txt != NULL);
    size_t pos = 0u;
    for (int i = 0; i < 20; i++) {
        if (i > 0) txt[pos++] = '\n';
        memcpy(txt + pos, para, plen);
        pos += plen;
    }
    txt[pos] = '\0';

    ikb_io_t wio;
    ikb_grow_io_init(grow, true, &wio);
    ikc_build_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    meta.chapter_uid   = uid;
    meta.text_codec    = (uint8_t)IKB_CODEC_RAW;
    meta.compute_utf16 = true;
    meta.text          = txt;
    meta.text_size     = (uint32_t)pos;
    ikc_header_t hdr;
    ikb_err_t werr = ikc_write(&wio, &meta, NULL, NULL, ikb_stdio_alloc_ptr(), &hdr);
    if (werr != IKB_OK) {
        fprintf(stderr, "ikc_write failed: %d\n", (int)werr);
        abort();
    }
    if (out_len != NULL) *out_len = (uint32_t)pos;
    free(txt);
    return true;
}

static bool build_test_ikc(mock_ctx_t *m) {
    const char *p0 = "Chapter One: Cross-Platform LVGL E-Ink Shell Test. "
                     "The quick brown fox jumps over the lazy dog repeatedly to create "
                     "enough lines for multi-page layout and anchor verification across "
                     "font size, line gap, paragraph gap, and margin preset changes.";
    const char *p1 = "Chapter Two: Prefetched Next Chapter Layout and Page Zero Prerender. "
                     "Sphinx of black quartz judge my vow across multiple pages cleanly.";
    return build_test_ikc_one(&m->ikc_grow, 100u, p0, &m->text_len)
        && build_test_ikc_one(&m->ikc_grow_1, 101u, p1, NULL);
}

static bool mock_get_item(void *raw, uint32_t idx, ibr_list_item_t *out) {
    mock_ctx_t *m = (mock_ctx_t *)raw;
    if (idx >= 7u) return false;
    out->title      = (idx == 0u) ? "测试书籍 A" : "测试书籍 B";
    out->subtitle   = (idx == 0u) ? "[俄]作者著\n王语之\xE2\x80\x83译 · 第 2/24 章" : "作者样例";
    out->meta_right = "12 章 · 已读 42%";
    out->badge      = (idx == 0u) ? "已缓存" : NULL;
    out->cover      = (idx == 0u) ? &m->cover_bmp : NULL;
    return true;
}

static ikb_err_t mock_init(void **out_ctx, const ibr_host_t *host) {
    mock_ctx_t *m = (mock_ctx_t *)calloc(1u, sizeof(*m));
    assert(m != NULL);
    m->host   = *host;
    m->screen = MVIEW_QR;
    memset(m->qr_pixels, 0xFF, sizeof(m->qr_pixels));
    for (int y = 4; y < 28; y++) {
        for (int x = 4; x < 28; x++) {
            if (((x ^ y) & 3) == 0) m->qr_pixels[y * 32 + x] = 0x00u;
        }
    }
    m->qr_bmp.pixels = m->qr_pixels;
    m->qr_bmp.width  = 32u;
    m->qr_bmp.height = 32u;
    m->qr_bmp.stride = 32u;

    memset(m->cover_pixels, 0x80, sizeof(m->cover_pixels));
    m->cover_bmp.pixels = m->cover_pixels;
    m->cover_bmp.width  = 24u;
    m->cover_bmp.height = 32u;
    m->cover_bmp.stride = 24u;

    build_test_ikc(m);
    m->ch1_missing          = true;
    m->rd_src.ctx           = m;
    m->rd_src.chapter_count = src_chapter_count;
    m->rd_src.chapter_meta  = src_chapter_meta;
    m->rd_src.open_chapter  = src_open_chapter;
    m->rd_src.close_chapter = src_close_chapter;

    *out_ctx = m;
    return IKB_OK;
}

static void mock_suspend(void *raw) { ((mock_ctx_t *)raw)->suspend_count++; }
static void mock_resume(void *raw)  { ((mock_ctx_t *)raw)->resume_count++; }
static void mock_shutdown(void *raw) {
    mock_ctx_t *m = (mock_ctx_t *)raw;
    ikb_grow_io_free(&m->ikc_grow);
    ikb_grow_io_free(&m->ikc_grow_1);
    free(m);
}

static ikb_err_t mock_describe(void *raw, ibr_view_desc_t *out) {
    mock_ctx_t *m = (mock_ctx_t *)raw;
    memset(out, 0, sizeof(*out));
    if (m->screen == MVIEW_QR) {
        out->kind                    = IBR_VIEW_MODAL;
        out->modal.title             = "微信读书";
        out->modal.body              = "首次登录请使用微信扫码";
        out->modal.center_image      = &m->qr_bmp;
        out->modal.progress_permille = -1;
        out->modal.buttons           = k_qr_btns;
        out->modal.button_count      = 2u;
    } else if (m->screen == MVIEW_CARD) {
        out->kind                    = IBR_VIEW_MODAL;
        out->modal.title             = "阅读进度冲突";
        out->modal.body              = "本地第 1 章 42%\n云端第 2 章 65%";
        out->modal.center_image      = NULL;
        out->modal.progress_permille = 420;
        out->modal.buttons           = k_card_btns;
        out->modal.button_count      = 3u;
    } else if (m->screen == MVIEW_SHELF) {
        out->kind                 = IBR_VIEW_LIST;
        out->list.heading         = "离线测试 的书架";
        out->list.status_text     = "离线 · 本地缓存";
        out->list.item_count      = 7u;
        out->list.with_covers     = true;
        out->list.get_item        = mock_get_item;
        out->list.toolbar_actions = k_shelf_tb;
        out->list.toolbar_count   = 4u;
    } else {
        out->kind                     = IBR_VIEW_READER;
        out->reader.source            = m->rd_src;
        out->reader.initial_pos.chapter_uid = 100u;
        out->reader.initial_pos.text_offset = 0u;
        out->reader.book_title        = "测试书籍 A";
        out->reader.hooks             = &k_hooks;
        out->reader.doc_ctx           = m;
        out->reader.doc_generation    = 1u;
        out->reader.menu_actions      = k_reader_menu;
        out->reader.menu_action_count = 3u;
    }
    return IKB_OK;
}

static ikb_err_t mock_select(void *raw, uint32_t idx) {
    mock_ctx_t *m = (mock_ctx_t *)raw;
    m->last_selected = idx;
    m->screen = MVIEW_READER;
    return IKB_OK;
}

static ikb_err_t mock_action(void *raw, uint32_t act) {
    mock_ctx_t *m = (mock_ctx_t *)raw;
    m->last_action = act;
    if (act == 101u) m->screen = MVIEW_CARD;
    else if (act == 201u) m->screen = MVIEW_SHELF;
    else if (act == 401u || act == 403u) m->screen = MVIEW_SHELF;
    return IKB_OK;
}

static bool mock_back(void *raw) {
    mock_ctx_t *m = (mock_ctx_t *)raw;
    if (m->screen == MVIEW_READER) {
        m->screen = MVIEW_SHELF;
        return true;
    }
    return false;
}

static const ibr_provider_t k_mock_prov = {
    "mock", "微信读书", IBR_PROVIDER_API_V2,
    mock_init, mock_suspend, mock_resume, mock_shutdown,
    mock_describe, mock_select, mock_action, mock_back, NULL,
    (uint32_t)sizeof(ibr_provider_t), NULL
};

/* Dummy LVGL flush callback (headless) */
static uint16_t s_disp_buf[684 * 32];
static uint32_t s_flush_calls = 0u;
static void dummy_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px) {
    (void)area; (void)px;
    s_flush_calls++;
    lv_display_flush_ready(disp);
}

static uint32_t s_chrome_calls = 0u;
static bool     s_last_fs      = false;
static bool     s_last_sb      = true;
static uint32_t s_refresh_calls = 0u;
static uint32_t s_prefs_saved   = 0u;
static uint32_t s_haptic_attach = 0u;

static void on_chrome(void *ctx, bool fs, bool sb) {
    (void)ctx;
    s_chrome_calls++;
    s_last_fs = fs;
    s_last_sb = sb;
}
static void on_refresh(void *ctx, ibr_waveform_t w) {
    (void)ctx; (void)w;
    s_refresh_calls++;
}
static void on_prefs(void *ctx, const ibr_reader_prefs_t *p) {
    (void)ctx; (void)p;
    s_prefs_saved++;
}
static void on_haptic(void *ctx, lv_obj_t *obj) {
    (void)ctx;
    assert(obj != NULL);
    s_haptic_attach++;
}

static void assert_switch_row_centered(lv_obj_t *row, bool expect_on) {
    assert(row != NULL);
    lv_obj_update_layout(row);
    /* First child of switch row is the pill track; its only child is the circular knob. */
    lv_obj_t *track = lv_obj_get_child(row, 0);
    assert(track != NULL);
    assert(lv_obj_get_child_count(track) == 1u);
    lv_obj_t *knob = lv_obj_get_child(track, 0);
    assert(knob != NULL);

    lv_area_t ta, ka;
    lv_obj_get_coords(track, &ta);
    lv_obj_get_coords(knob, &ka);

    int32_t top_gap    = ka.y1 - ta.y1;
    int32_t bottom_gap = ta.y2 - ka.y2;
    int32_t left_gap   = ka.x1 - ta.x1;
    int32_t right_gap  = ta.x2 - ka.x2;
    assert(top_gap > 0 && bottom_gap > 0);
    assert(top_gap == bottom_gap);
    assert((ka.y1 + ka.y2) == (ta.y1 + ta.y2));
    if (expect_on) {
        assert(right_gap == top_gap);
        assert(left_gap > right_gap);
    } else {
        assert(left_gap == top_gap);
        assert(right_gap > left_gap);
    }
}

static lv_obj_t *find_clickable_with_label(lv_obj_t *root, const char *needle) {
    if (root == NULL || needle == NULL) return NULL;
    uint32_t cnt = lv_obj_get_child_count(root);
    for (uint32_t i = 0u; i < cnt; i++) {
        lv_obj_t *ch = lv_obj_get_child(root, (int32_t)i);
        if (lv_obj_check_type(ch, &lv_label_class)) {
            const char *txt = lv_label_get_text(ch);
            if (txt != NULL && strcmp(txt, needle) == 0) {
                lv_obj_t *p = lv_obj_get_parent(ch);
                while (p != NULL && !lv_obj_has_flag(p, LV_OBJ_FLAG_CLICKABLE)) {
                    p = lv_obj_get_parent(p);
                }
                return p;
            }
        }
        lv_obj_t *found = find_clickable_with_label(ch, needle);
        if (found != NULL) return found;
    }
    return NULL;
}

static void test_prefs_conf_persistence(void) {
    char tmp_dir[] = "/tmp/ibr_conf_test_XXXXXX";
    assert(mkdtemp(tmp_dir) != NULL);

    char conf_path[256];
    snprintf(conf_path, sizeof(conf_path), "%s/ibreader.conf", tmp_dir);

    /* 1) Parser handles UTF-8 BOM, comments, CRLF, unknown keys, clamping */
    ibr_reader_prefs_t p;
    ibr_reader_prefs_default(&p);
    const char raw[] =
        "\xEF\xBB\xBF"
        "# sample config\r\n"
        "  font_file = KaiTi.ttf  \r\n"
        "font_size_px=44\r\n"
        "line_gap_preset=2\r\n"
        "para_gap_preset=0\r\n"
        "margin_preset=3\r\n"
        "indent=false\r\n"
        "justify=0\r\n"
        "image_mode=2\r\n"
        "antialias=true\r\n"
        "aa_strength=2\r\n"
        "show_footer=1\r\n"
        "prefetch_next=no\r\n"
        "line_gap_px=14\r\n"
        "para_gap_px=28\r\n"
        "margin_h_px=30\r\n"
        "margin_v_px=18\r\n"
        "cjk_latin_gap_px=999\r\n"
        "future_unknown_key=42\r\n";
    assert(ibr_reader_prefs_parse_conf(raw, sizeof(raw) - 1u, &p) == IKB_OK);
    assert(strcmp(p.font_file, "KaiTi.ttf") == 0);
    assert(p.font_size_px == 44u);
    assert(p.line_gap_preset == 2u && p.para_gap_preset == 0u && p.margin_preset == 3u);
    assert(!p.indent_enabled && !p.justify_enabled && p.image_mode == 2u);
    assert(p.antialias && p.aa_strength == 2u && p.show_footer && !p.prefetch_next);
    assert(p.line_gap_px == 14 && p.para_gap_px == 28 && p.margin_h_px == 30 && p.margin_v_px == 18);
    assert(p.cjk_latin_gap_px == 64); /* clamped */

    /* 2) Round-trip through ibr_core_create + atomic_write + second ibr_core_create */
    ibr_pal_posix_t *posix = NULL;
    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    ibr_pal_t pal;
    assert(ibr_pal_posix_init(&posix, &pcfg, &pal) == IKB_OK);

    ibr_core_cfg_t ccfg;
    ibr_core_cfg_default(&ccfg);
    ccfg.pal         = &pal;
    ccfg.config_path = conf_path;
    ccfg.initial_prefs.font_size_px = 40u;

    /* First create seeds default ibreader.conf on disk */
    ibr_core_t *c1 = NULL;
    assert(ibr_core_create(&c1, &ccfg) == IKB_OK);
    ibr_reader_prefs_t got1;
    ibr_core_get_reader_prefs(c1, &got1);
    assert(got1.font_size_px == 40u && got1.aa_strength == 1u && got1.cjk_latin_gap_px == 0);

    got1.font_size_px     = 48u;
    got1.antialias        = true;
    got1.aa_strength      = 2u;
    got1.line_gap_preset  = 0u;
    got1.para_gap_px      = 24;
    got1.margin_h_px      = 20;
    got1.cjk_latin_gap_px = 4;
    snprintf(got1.font_file, sizeof(got1.font_file), "%s", "@rom.ttf");
    assert(ibr_core_set_reader_prefs(c1, &got1) == IKB_OK);
    ibr_core_destroy(c1);

    /* Second create with different initial_prefs must load the saved ibreader.conf */
    ccfg.initial_prefs.font_size_px = 28u;
    ibr_core_t *c2 = NULL;
    assert(ibr_core_create(&c2, &ccfg) == IKB_OK);
    ibr_reader_prefs_t got2;
    ibr_core_get_reader_prefs(c2, &got2);
    assert(got2.font_size_px == 48u);
    assert(got2.antialias && got2.aa_strength == 2u);
    assert(got2.line_gap_preset == 0u && got2.para_gap_px == 24 && got2.margin_h_px == 20);
    assert(got2.margin_v_px == -1 && got2.cjk_latin_gap_px == 4);
    assert(strcmp(got2.font_file, "@rom.ttf") == 0);
    ibr_core_destroy(c2);

    ibr_pal_mem_stats_t ms;
    ibr_pal_posix_mem_stats(posix, &ms);
    assert(ms.fast_live_bytes == 0u && ms.large_live_bytes == 0u);
    ibr_pal_posix_destroy(posix);

    (void)remove(conf_path);
    (void)rmdir(tmp_dir);
}

int main(void) {
    test_prefs_conf_persistence();
    lv_init();
    lv_display_t *disp = lv_display_create(684, 1216);
    assert(disp != NULL);
    lv_display_set_flush_cb(disp, dummy_flush_cb);
    lv_display_set_buffers(disp, s_disp_buf, NULL, sizeof(s_disp_buf),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);

    ibr_pal_posix_t *posix = NULL;
    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    ibr_pal_t pal;
    assert(ibr_pal_posix_init(&posix, &pcfg, &pal) == IKB_OK);

    ibr_core_cfg_t ccfg;
    ibr_core_cfg_default(&ccfg);
    ccfg.pal              = &pal;
    ccfg.on_prefs_changed = on_prefs;
    ibr_core_t *core = NULL;
    assert(ibr_core_create(&core, &ccfg) == IKB_OK);

    void *pctx_raw = NULL;
    assert(ibr_core_add_provider(core, &k_mock_prov, &pctx_raw) == IKB_OK);
    mock_ctx_t *m = (mock_ctx_t *)pctx_raw;

    lv_obj_t *scr = lv_screen_active();
    ibr_lvgl_cfg_t lcfg;
    ibr_lvgl_cfg_default(&lcfg);
    lcfg.core                 = core;
    lcfg.owns_core            = false;
    lcfg.parent               = scr;
    lcfg.reader_parent        = scr;
    lcfg.disp_w               = 684u;
    lcfg.disp_h               = 1216u;
    lcfg.status_bar_h         = 40u;
    lcfg.show_own_header      = true;
    lcfg.on_chrome_visibility = on_chrome;
    lcfg.on_request_refresh   = on_refresh;
    lcfg.on_attach_haptic     = on_haptic;

    ibr_lvgl_shell_t *shell = NULL;
    assert(ibr_lvgl_shell_create(&shell, &lcfg) == IKB_OK);

    /* 1) QR Login Modal */
    assert(ibr_lvgl_shell_sync(shell, true) == IKB_OK);
    lv_refr_now(disp);
    assert(!s_last_fs && s_last_sb);
    assert(s_flush_calls > 0u);

    /* 2) Card + Progress + Stacked Buttons Modal */
    assert(ibr_core_trigger_action(core, 101u) == IKB_OK);
    assert(ibr_lvgl_shell_sync(shell, true) == IKB_OK);
    lv_refr_now(disp);
    assert(m->screen == MVIEW_CARD);

    /* 3) Bookshelf List with covers & 2 pages (7 items, 5/page) + Manage bottom sheet */
    assert(ibr_core_trigger_action(core, 201u) == IKB_OK);
    assert(ibr_lvgl_shell_sync(shell, true) == IKB_OK);
    lv_refr_now(disp);
    assert(ibr_core_list_page_count(core) == 2u);
    assert(s_haptic_attach > 0u);

    /* Tap "管理" -> opens full-width list action sheet; Back closes sheet without leaving shelf */
    lv_obj_t *mgr_btn = find_clickable_with_label(scr, "管理");
    assert(mgr_btn != NULL);
    lv_obj_send_event(mgr_btn, LV_EVENT_CLICKED, NULL);
    lv_refr_now(disp);
    assert(find_clickable_with_label(scr, "刷新") != NULL);
    assert(ibr_lvgl_shell_handle_back(shell));
    lv_refr_now(disp);
    assert(find_clickable_with_label(scr, "刷新") == NULL);

    assert(ibr_lvgl_shell_handle_key(shell, IBR_KEY_NEXT));
    assert(ibr_core_list_page(core) == 1u);
    lv_refr_now(disp);
    assert(ibr_lvgl_shell_handle_key(shell, IBR_KEY_PREV));
    assert(ibr_core_list_page(core) == 0u);

    /* 4) Open Book -> Fullscreen Reader (immediate on-open prefetch for Chapter 1!) */
    assert(ibr_core_select_item(core, 0u) == IKB_OK);
    assert(ibr_lvgl_shell_sync(shell, true) == IKB_OK);
    lv_refr_now(disp);
    assert(ibr_core_in_reader(core));
    assert(m->open_count == 1u);
    assert(s_last_fs && !s_last_sb);
    assert(ibr_core_reader_session(core)->cur.layout.page_count >= 3u);
    assert(m->prefetch_calls == 1u);
    assert(m->last_prefetch_idx == 1u && m->last_prefetch_uid == 101u);

    /* Turn pages and verify anchor preservation across rich typography prefs */
    assert(ibr_lvgl_shell_handle_key(shell, IBR_KEY_NEXT));
    lv_refr_now(disp);
    rd_position_t pos_before;
    assert(rd_session_get_position(ibr_core_reader_session(core), &pos_before) == IKB_OK);
    assert(pos_before.text_offset > 0u);

    ibr_reader_prefs_t prefs;
    ibr_core_get_reader_prefs(core, &prefs);
    prefs.font_size_px    = 32u;
    prefs.line_gap_preset = 2u;
    prefs.para_gap_preset = 3u;
    prefs.margin_preset   = 2u;
    prefs.indent_enabled  = false;
    prefs.justify_enabled = false;
    prefs.antialias       = true;
    prefs.show_footer     = true;
    assert(ibr_core_set_reader_prefs(core, &prefs) == IKB_OK);
    assert(s_prefs_saved == 1u);
    assert(ibr_lvgl_shell_sync(shell, true) == IKB_OK);
    lv_refr_now(disp);

    rd_page_info_t pi;
    assert(rd_session_get_page_info(ibr_core_reader_session(core), &pi) == IKB_OK);
    assert(pi.text_offset <= pos_before.text_offset && pos_before.text_offset < pi.text_end_offset);

    /* 5) Toggle Reader Overlay Menu -> cycle Progress / Typo / Typo-More / Actions tabs */
    ibr_lvgl_shell_toggle_menu(shell);
    assert(ibr_lvgl_shell_is_menu_open(shell));
    assert(ibr_lvgl_shell_sync(shell, true) == IKB_OK);
    lv_refr_now(disp);
    assert(s_last_fs && s_last_sb);

    /* Switch to 排版 tab */
    lv_obj_t *tab_typo = find_clickable_with_label(scr, "排版");
    assert(tab_typo != NULL);
    lv_obj_send_event(tab_typo, LV_EVENT_CLICKED, NULL);
    lv_refr_now(disp);
    assert(find_clickable_with_label(scr, "A+") != NULL);

    /* Enter 更多排版与显示 sub-page, verify ALL toggle knobs sit strictly on centerline
     * in both ON and OFF states, and verify toggling prefetch_next OFF->ON retriggers prefetch! */
    lv_obj_t *typo_more = find_clickable_with_label(scr, "更多排版与显示");
    assert(typo_more != NULL);
    lv_obj_send_event(typo_more, LV_EVENT_CLICKED, NULL);
    lv_refr_now(disp);
    lv_obj_t *sw_indent   = find_clickable_with_label(scr, "首行缩进");
    lv_obj_t *sw_prefetch = find_clickable_with_label(scr, "下一章预载");
    assert(sw_indent != NULL && sw_prefetch != NULL);
    assert_switch_row_centered(sw_indent, false);
    assert_switch_row_centered(sw_prefetch, true);

    uint32_t pref_before_toggle = m->prefetch_calls;
    lv_obj_send_event(sw_prefetch, LV_EVENT_CLICKED, NULL); /* ON -> OFF */
    lv_refr_now(disp);
    sw_prefetch = find_clickable_with_label(scr, "下一章预载");
    assert_switch_row_centered(sw_prefetch, false);
    assert(m->prefetch_calls == pref_before_toggle);

    lv_obj_send_event(sw_prefetch, LV_EVENT_CLICKED, NULL); /* OFF -> ON */
    lv_refr_now(disp);
    sw_prefetch = find_clickable_with_label(scr, "下一章预载");
    assert_switch_row_centered(sw_prefetch, true);
    assert(m->prefetch_calls == pref_before_toggle + 1u);

    assert(ibr_lvgl_shell_handle_back(shell));
    assert(ibr_lvgl_shell_is_menu_open(shell));
    lv_refr_now(disp);
    assert(find_clickable_with_label(scr, "A+") != NULL);

    /* Switch to 更多 tab (provider book actions) */
    lv_obj_t *tab_more = find_clickable_with_label(scr, "更多");
    assert(tab_more != NULL);
    lv_obj_send_event(tab_more, LV_EVENT_CLICKED, NULL);
    lv_refr_now(disp);
    assert(find_clickable_with_label(scr, "同步云端进度") != NULL);

    /* Back closes overlay first */
    assert(ibr_lvgl_shell_handle_back(shell));
    assert(!ibr_lvgl_shell_is_menu_open(shell));
    lv_refr_now(disp);

    /* 5b) Turn to penultimate/last page of Chapter 0 while ch1 is still missing -> Stage-2 retry,
     * then mark ch1 ready + notify_chapter_ready -> next_cache warm + page-0 prerender hit! */
    const rd_session_t *rs = ibr_core_reader_session(core);
    uint32_t pref_before_end = m->prefetch_calls;
    while (rs->cur_page + 1u < rs->cur.layout.page_count) {
        assert(ibr_lvgl_shell_handle_key(shell, IBR_KEY_NEXT));
        lv_refr_now(disp);
    }
    assert(m->prefetch_calls == pref_before_end + 1u);

    m->ch1_missing = false;
    assert(m->host.notify_chapter_ready(m->host.host_ctx, m->doc_gen, 101u) == IKB_OK);
    ibr_core_quiesce_prerender(core);
    assert(rs->next_cache.valid && !rs->next_cache.missing && rs->next_cache.chapter_index == 1u);

    ibr_core_stats_t st_before_ch1;
    ibr_core_get_stats(core, &st_before_ch1);
    assert(ibr_lvgl_shell_handle_key(shell, IBR_KEY_NEXT));
    lv_refr_now(disp);
    assert(rs->cur.chapter_index == 1u && rs->cur_page == 0u && !rs->cur.missing);
    assert(rs->last_timings.open_us == 0u && rs->last_timings.read_us == 0u
           && rs->last_timings.layout_us == 0u);
    ibr_core_stats_t st_after_ch1;
    ibr_core_get_stats(core, &st_after_ch1);
    assert(st_after_ch1.prerender_hits > st_before_ch1.prerender_hits);

    /* 6) Standby suspend / resume */
    ibr_lvgl_shell_suspend(shell);
    assert(m->suspend_count == 1u);
    assert(ibr_lvgl_shell_resume(shell) == IKB_OK);
    assert(m->resume_count == 1u);
    lv_refr_now(disp);

    /* Back exits reader -> shelf */
    assert(ibr_lvgl_shell_handle_back(shell));
    assert(!ibr_core_in_reader(core));
    assert(m->close_count == 1u);
    lv_refr_now(disp);

    /* Dark mode switch */
    lcfg.theme.dark_mode = true;
    ibr_lvgl_shell_set_theme(shell, &lcfg.theme);
    lv_refr_now(disp);

    ibr_lvgl_shell_destroy(shell);
    ibr_core_destroy(core);
    ibr_pal_mem_stats_t ms;
    ibr_pal_posix_mem_stats(posix, &ms);
    assert(ms.fast_live_bytes == 0u);
    assert(ms.large_live_bytes == 0u);
    ibr_pal_posix_destroy(posix);
    lv_deinit();

    printf("PASS  test_ui_lvgl (QR, Card, Shelf, Reader, Rich Prefs Anchor, Overlay, Suspend/Resume, Dark Mode)\n");
    return 0;
}
