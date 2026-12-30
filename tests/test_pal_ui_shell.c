#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ibr_pal/ibr_pal_posix.h"
#include "ibr_ui/ibr_local_provider.h"
#include "ibr_ui/ibr_plugin.h"
#include "ibr_ui/ibr_shell.h"
#include "ikb/ikb_book.h"
#include "ikb/ikb_chapter.h"
#include "ikb_stdio.h"

#ifndef IKB_TESTDATA_DIR
#define IKB_TESTDATA_DIR "tests/testdata"
#endif

static int g_tests_run    = 0;
static int g_tests_failed = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    int before = g_tests_failed; \
    g_tests_run++; \
    fn(); \
    if (g_tests_failed == before) { \
        printf("  [PASS] %s\n", #fn); \
    } else { \
        printf("  [FAIL] %s\n", #fn); \
    } \
} while (0)

/* -------------------------------------------------------------------------
 * Filesystem test helpers
 * ------------------------------------------------------------------------- */
static bool file_exists(const char *path) {
    struct stat sb;
    return stat(path, &sb) == 0;
}

static bool write_raw_file(const char *path, const void *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        return false;
    }
    bool ok = (len == 0u) || (fwrite(data, 1u, len, fp) == len);
    if (fclose(fp) != 0) {
        ok = false;
    }
    return ok;
}

static uint8_t *read_raw_file(const char *path, size_t *out_len) {
    *out_len = 0u;
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (buf == NULL) {
        fclose(fp);
        return NULL;
    }
    if (sz > 0 && fread(buf, 1u, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    buf[sz] = 0u;
    fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

static bool copy_file(const char *src, const char *dst) {
    size_t len = 0u;
    uint8_t *buf = read_raw_file(src, &len);
    if (buf == NULL) {
        return false;
    }
    bool ok = write_raw_file(dst, buf, len);
    free(buf);
    return ok;
}

static void rm_rf(const char *path) {
    struct stat sb;
    if (lstat(path, &sb) != 0) {
        return;
    }
    if (!S_ISDIR(sb.st_mode) || S_ISLNK(sb.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *dir = opendir(path);
    if (dir != NULL) {
        struct dirent *de = NULL;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            char child[1024];
            snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
            rm_rf(child);
        }
        closedir(dir);
    }
    (void)rmdir(path);
}

static void make_temp_dir(const char *tag, char *out, size_t cap) {
    snprintf(out, cap, "/tmp/ibr_test_%s_%ld", tag, (long)getpid());
    rm_rf(out);
    (void)mkdir(out, 0755);
}

static uint64_t fnv1a_bytes(const uint8_t *data, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0u; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* -------------------------------------------------------------------------
 * Test 1: PAL Quota, Concurrent Read, Detach/Reattach, and Scoped Recovery
 * ------------------------------------------------------------------------- */
typedef struct {
    ikb_io_t       *io;
    const uint8_t  *ref_bytes;
    size_t          ref_len;
    bool            failed;
} concurrent_reader_arg_t;

static void *concurrent_read_worker(void *raw) {
    concurrent_reader_arg_t *a = (concurrent_reader_arg_t *)raw;
    uint8_t slice[96];
    for (uint32_t iter = 0u; iter < 120u; iter++) {
        size_t off = ((size_t)iter * 37u) % (a->ref_len - sizeof(slice));
        if (a->io->read_at(a->io->ctx, (uint64_t)off, slice, sizeof(slice)) != IKB_OK
            || memcmp(slice, a->ref_bytes + off, sizeof(slice)) != 0) {
            a->failed = true;
            break;
        }
    }
    return NULL;
}

static void test_pal_posix_quota_fs_and_scoped_recovery(void) {
    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.large_quota_bytes = 64u * 1024u;

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    /* 1A: large_alloc quota enforcement & byte accounting */
    CHECK(pal.large_free_bytes(pal.mem_ctx) == 64u * 1024u);
    void *b1 = pal.large_alloc.alloc(pal.large_alloc.ctx, 48u * 1024u);
    CHECK(b1 != NULL);
    CHECK(pal.large_free_bytes(pal.mem_ctx) == 16u * 1024u);

    void *b2 = pal.large_alloc.alloc(pal.large_alloc.ctx, 24u * 1024u);
    CHECK(b2 == NULL); /* Exceeds remaining 16 KiB quota */

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.large_live_bytes == 48u * 1024u);
    CHECK(mst.large_live_blocks == 1u);
    CHECK(mst.large_oom_count == 1u);

    pal.large_alloc.free(pal.large_alloc.ctx, b1);
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.large_live_bytes == 0u && mst.large_live_blocks == 0u);

    /* 1B: Concurrent read_at + detach_all (0 open FILE*) + reattach_all */
    char sample_path[512];
    snprintf(sample_path, sizeof(sample_path), "%s/sample_book.ikb", IKB_TESTDATA_DIR);
    size_t ref_len = 0u;
    uint8_t *ref_data = read_raw_file(sample_path, &ref_len);
    CHECK(ref_data != NULL && ref_len > 256u);

    ikb_io_t io;
    CHECK(pal.fs.open_read(pal.fs.ctx, sample_path, &io) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 1u);

    pthread_t workers[4];
    concurrent_reader_arg_t wargs[4];
    for (int i = 0; i < 4; i++) {
        wargs[i].io        = &io;
        wargs[i].ref_bytes = ref_data;
        wargs[i].ref_len   = ref_len;
        wargs[i].failed    = false;
        CHECK(pthread_create(&workers[i], NULL, concurrent_read_worker, &wargs[i]) == 0);
    }
    for (int i = 0; i < 4; i++) {
        (void)pthread_join(workers[i], NULL);
        CHECK(!wargs[i].failed);
    }

    pal.fs.detach_all(pal.fs.ctx);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    uint8_t magic[4];
    CHECK(io.read_at(io.ctx, 0ull, magic, 4u) == IKB_ERR_IO);

    CHECK(pal.fs.reattach_all(pal.fs.ctx) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 1u);
    CHECK(io.read_at(io.ctx, 0ull, magic, 4u) == IKB_OK);
    CHECK(memcmp(magic, "IKB1", 4u) == 0);

    pal.fs.close_io(pal.fs.ctx, &io);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_registered_io_count(pal_p) == 0u);
    free(ref_data);

    /* 1C: atomic_write + InkBook-scoped recursive recover_dir */
    char tdir[512];
    make_temp_dir("recover", tdir, sizeof(tdir));
    char subdir[600];
    snprintf(subdir, sizeof(subdir), "%s/nested", tdir);
    CHECK(mkdir(subdir, 0755) == 0);

    char aw_path[640];
    snprintf(aw_path, sizeof(aw_path), "%s/atomic.txt", tdir);
    const char *aw_payload = "crash-safe-atomic-payload";
    CHECK(pal.fs.atomic_write(pal.fs.ctx, aw_path, aw_payload, strlen(aw_payload)) == IKB_OK);
    size_t aw_got_len = 0u;
    uint8_t *aw_got = read_raw_file(aw_path, &aw_got_len);
    CHECK(aw_got != NULL && aw_got_len == strlen(aw_payload));
    CHECK(memcmp(aw_got, aw_payload, aw_got_len) == 0);
    free(aw_got);

    char rich_ikc_src[512];
    snprintf(rich_ikc_src, sizeof(rich_ikc_src), "%s/rich_illustrated.ikc", IKB_TESTDATA_DIR);

    /* Case 1: corrupt base .ikc + valid .ikc.tmp -> promote .tmp to base */
    char c1_base[640], c1_tmp[640];
    snprintf(c1_base, sizeof(c1_base), "%s/ch10.ikc", tdir);
    snprintf(c1_tmp,  sizeof(c1_tmp),  "%s/ch10.ikc.tmp", tdir);
    CHECK(write_raw_file(c1_base, "CORRUPT_HEADER", 14u));
    CHECK(copy_file(rich_ikc_src, c1_tmp));

    /* Case 2 (in nested subdir): missing base .ikb + corrupt .ikb.tmp + valid .ikb.bak -> rollback .bak */
    char c2_base[640], c2_tmp[640], c2_bak[640];
    snprintf(c2_base, sizeof(c2_base), "%s/book.ikb", subdir);
    snprintf(c2_tmp,  sizeof(c2_tmp),  "%s/book.ikb.tmp", subdir);
    snprintf(c2_bak,  sizeof(c2_bak),  "%s/book.ikb.bak", subdir);
    CHECK(write_raw_file(c2_tmp, "TRUNCATED_TMP", 13u));
    CHECK(copy_file(sample_path, c2_bak));

    /* Case 3: missing base .ikc + .ikc.tmp with corrupted trailing image payload (bad image data_crc32) */
    char c3_base[640], c3_tmp[640];
    snprintf(c3_base, sizeof(c3_base), "%s/bad_img.ikc", tdir);
    snprintf(c3_tmp,  sizeof(c3_tmp),  "%s/bad_img.ikc.tmp", tdir);
    size_t rich_len = 0u;
    uint8_t *rich_bytes = read_raw_file(rich_ikc_src, &rich_len);
    CHECK(rich_bytes != NULL && rich_len > 128u);
    rich_bytes[rich_len - 4u] ^= 0xFFu; /* Corrupt image data byte while header & meta_text stay untouched */
    CHECK(write_raw_file(c3_tmp, rich_bytes, rich_len));
    free(rich_bytes);

    /* Case 4: Non-InkBook .bak files MUST NEVER be touched */
    const char *foreign_baks[] = {
        "progress.wrp.bak",
        "offline.wrq.bak",
        "legacy.wrt.bak",
        "sample.ikb.pos.bak",
        "toc.jsonl.bak"
    };
    for (size_t i = 0u; i < sizeof(foreign_baks) / sizeof(foreign_baks[0]); i++) {
        char fp[640];
        snprintf(fp, sizeof(fp), "%s/%s", subdir, foreign_baks[i]);
        CHECK(write_raw_file(fp, "KEEP_ME", 7u));
    }

    CHECK(pal.fs.recover_dir(pal.fs.ctx, tdir) == IKB_OK);

    /* Verify Case 1 promoted .tmp -> ch10.ikc */
    CHECK(file_exists(c1_base) && !file_exists(c1_tmp));
    size_t c1_len = 0u, rich_orig_len = 0u;
    uint8_t *c1_bytes = read_raw_file(c1_base, &c1_len);
    uint8_t *rich_orig = read_raw_file(rich_ikc_src, &rich_orig_len);
    CHECK(c1_bytes != NULL && rich_orig != NULL && c1_len == rich_orig_len);
    CHECK(memcmp(c1_bytes, rich_orig, c1_len) == 0);
    free(c1_bytes);
    free(rich_orig);

    /* Verify Case 2 deleted corrupt .tmp and rolled back valid .bak -> nested/book.ikb */
    CHECK(file_exists(c2_base) && !file_exists(c2_tmp) && !file_exists(c2_bak));

    /* Verify Case 3 rejected image-CRC-corrupted .tmp */
    CHECK(!file_exists(c3_base) && !file_exists(c3_tmp));

    /* Verify Case 4 kept every non-InkBook .bak untouched */
    for (size_t i = 0u; i < sizeof(foreign_baks) / sizeof(foreign_baks[0]); i++) {
        char fp[640];
        snprintf(fp, sizeof(fp), "%s/%s", subdir, foreign_baks[i]);
        CHECK(file_exists(fp));
    }

    rm_rf(tdir);
    ibr_pal_posix_destroy(pal_p);
}

/* -------------------------------------------------------------------------
 * Test 2: local_provider Scan Filtering (.ikb vs .ikc vs cache_dir),
 *         Anchor Persistence Across Font Resize (28px -> 36px), TOC & Pre-render
 * ------------------------------------------------------------------------- */
static void test_local_provider_scan_and_anchor_persistence(void) {
    char tdir[512];
    make_temp_dir("local_prov", tdir, sizeof(tdir));

    char books_dir[560], sub_dir[600], cache_dir[600], cache_book_dir[680];
    snprintf(books_dir,      sizeof(books_dir),      "%s/books", tdir);
    snprintf(sub_dir,        sizeof(sub_dir),        "%s/books/literature", tdir);
    snprintf(cache_dir,      sizeof(cache_dir),      "%s/books/weread_cache", tdir);
    snprintf(cache_book_dir, sizeof(cache_book_dir), "%s/books/weread_cache/77001", tdir);
    CHECK(mkdir(books_dir, 0755) == 0);
    CHECK(mkdir(sub_dir, 0755) == 0);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(mkdir(cache_book_dir, 0755) == 0);
    snprintf(cache_book_dir, sizeof(cache_book_dir), "%s/books/weread_cache/77001/books", tdir);
    CHECK(mkdir(cache_book_dir, 0755) == 0);
    snprintf(cache_book_dir, sizeof(cache_book_dir), "%s/books/weread_cache/77001/books/B1", tdir);
    CHECK(mkdir(cache_book_dir, 0755) == 0);
    snprintf(cache_book_dir, sizeof(cache_book_dir), "%s/books/weread_cache/77001/books/B1/v1", tdir);
    CHECK(mkdir(cache_book_dir, 0755) == 0);

    char src_ikb[512], src_min_ikc[512], src_rich_ikc[512];
    snprintf(src_ikb,      sizeof(src_ikb),      "%s/sample_book.ikb", IKB_TESTDATA_DIR);
    snprintf(src_min_ikc,  sizeof(src_min_ikc),  "%s/minimal.ikc", IKB_TESTDATA_DIR);
    snprintf(src_rich_ikc, sizeof(src_rich_ikc), "%s/rich_illustrated.ikc", IKB_TESTDATA_DIR);

    char target_ikb[640], ignored_ikc1[640], ignored_ikc2[640], skipped_cache_ikb[720];
    snprintf(target_ikb,        sizeof(target_ikb),        "%s/sample_book.ikb", sub_dir);
    snprintf(ignored_ikc1,      sizeof(ignored_ikc1),      "%s/minimal.ikc", books_dir);
    snprintf(ignored_ikc2,      sizeof(ignored_ikc2),      "%s/rich_illustrated.ikc", sub_dir);
    snprintf(skipped_cache_ikb, sizeof(skipped_cache_ikb), "%s/book.ikb", cache_book_dir);

    CHECK(copy_file(src_ikb, target_ikb));
    CHECK(copy_file(src_min_ikc, ignored_ikc1));
    CHECK(copy_file(src_rich_ikc, ignored_ikc2));
    CHECK(copy_file(src_ikb, skipped_cache_ikb));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_CUSTOM);
    pcfg.custom_width       = 400u;
    pcfg.custom_height      = 520u;
    pcfg.custom_fmt         = IKB_PIX_I4;
    pcfg.custom_gray_levels = 16u;
    pcfg.custom_has_touch   = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal                  = &pal;
    scfg.books_dir            = books_dir;
    scfg.cache_dir            = cache_dir;
    scfg.default_font_size_px = 28u;

    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    void *local_ctx = NULL;
    CHECK(ibr_shell_add_provider(shell, ibr_local_provider_get(), &local_ctx) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* Must find ONLY literature/sample_book.ikb (ignoring .ikc and skipping cache_dir) */
    CHECK(ibr_local_provider_book_count(local_ctx) == 1u);
    CHECK(strcmp(ibr_local_provider_book_path(local_ctx, 0u), target_ikb) == 0);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u); /* closed right after shelf scan */

    /* Open sample_book.ikb at 28px */
    ibr_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = IBR_EVT_KEY;
    ev.key  = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);

    /* Turn forward until we land on an interior page with text_offset > 0
     * (and step prev/next within that multi-page chapter to verify pre-render hits!) */
    ev.key = IBR_KEY_NEXT;
    const rd_session_t *sess = NULL;
    for (int step = 0; step < 12; step++) {
        pal.task.wait_prerender(pal.task.ctx);
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
        sess = ibr_shell_reader_session(shell);
        if (sess != NULL && !sess->cur.missing && sess->cur_page > 0u) {
            rd_position_t probe;
            if (rd_session_get_position(sess, &probe) == IKB_OK && probe.text_offset > 0u) {
                break;
            }
        }
    }
    /* Step back 1 page and forward 1 page inside the same chapter to hit pre-render pool */
    pal.task.wait_prerender(pal.task.ctx);
    ev.key = IBR_KEY_PREV;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    pal.task.wait_prerender(pal.task.ctx);
    ev.key = IBR_KEY_NEXT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->active && !sess->cur.missing);
    CHECK(sess->layout_cfg.base_size_px == 28u);

    rd_position_t saved_pos;
    CHECK(rd_session_get_position(sess, &saved_pos) == IKB_OK);
    CHECK(saved_pos.text_offset > 0u);
    CHECK(saved_pos.text_offset + 8u <= sess->cur.view.text_size);

    char anchor_utf8[16];
    size_t anchor_len = 12u;
    if (saved_pos.text_offset + anchor_len > sess->cur.view.text_size) {
        anchor_len = sess->cur.view.text_size - saved_pos.text_offset;
    }
    memcpy(anchor_utf8, sess->cur.view.text + saved_pos.text_offset, anchor_len);

    ibr_shell_stats_t st_mid;
    ibr_shell_get_stats(shell, &st_mid);
    CHECK(st_mid.prerender_hits >= 1u); /* Pre-render pool served adjacent page turns! */

    /* Close book via BACK -> verify .pos file persisted */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

    char pos_file[660];
    snprintf(pos_file, sizeof(pos_file), "%s.pos", target_ikb);
    CHECK(file_exists(pos_file));

    /* Change font size 28px -> 36px while on shelf, then reopen sample_book.ikb */
    CHECK(ibr_shell_set_font_size(shell, 36u) == IKB_OK);
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);

    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->layout_cfg.base_size_px == 36u);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(pinfo.chapter_uid == saved_pos.chapter_uid);
    CHECK(saved_pos.text_offset >= pinfo.text_offset);
    CHECK(saved_pos.text_offset < pinfo.text_end_offset);
    /* Exact saved UTF-8 anchor bytes appear inside the restored 36px page's text span! */
    CHECK(memcmp(sess->cur.view.text + saved_pos.text_offset, anchor_utf8, anchor_len) == 0);

    /* Open reader sheet drawer -> trigger local_provider TOC -> jump via TOC */
    ev.key = IBR_KEY_MENU;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    /* Focus item 4 ("书籍目录 / TOC") in sheet: 0=dec, 1=inc, 2=img, 3=fn, 4=TOC */
    ev.key = IBR_KEY_NEXT;
    for (int k = 0; k < 4; k++) {
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    }
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST); /* TOC compact list */

    /* Select first TOC item -> returns to READER at chapter 0 */
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.fast_live_blocks == 0u);
    CHECK(mst.large_live_bytes == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);

    ibr_pal_posix_destroy(pal_p);
    rm_rf(tdir);
}

/* -------------------------------------------------------------------------
 * Test 3: Hardware Profiles S31 (684x1216 I4) & S3 (480x800 I1 48,000B)
 *         Across MODAL (QR + Progress), LIST (Covers & Compact), READER & SHEET
 * ------------------------------------------------------------------------- */
typedef struct {
    int            stage; /* 0=modal, 1=cover_list, 2=compact_list, 3=reader */
    uint8_t        qr_pixels[64 * 64];
    rd_bitmap_t    qr_bmp;
    uint8_t        cov_pixels[48 * 64];
    rd_bitmap_t    cov_bmp;
    ikb_stdio_file_t book_file;
    ikb_io_t       book_io;
    ikb_reader_t   book_reader;
    rd_ikb_source_t ikb_src;
    rd_source_t    source;
} profile_mock_ctx_t;

static const ibr_action_item_t k_prof_modal_btns[] = {
    { 10u, "继续到书架", true },
    { 11u, "网络设置",   false }
};

static bool prof_get_item(void *raw, uint32_t idx, ibr_list_item_t *out) {
    profile_mock_ctx_t *c = (profile_mock_ctx_t *)raw;
    memset(out, 0, sizeof(*out));
    if (idx >= 3u) return false;
    out->title        = (idx == 0u) ? "三体 · 地球往事" : ((idx == 1u) ? "黑暗森林" : "死神永生");
    out->subtitle     = "刘慈欣";
    out->meta_right   = "已缓存";
    out->badge        = "IKB";
    out->indent_level = (uint8_t)idx;
    out->cover        = &c->cov_bmp;
    return true;
}

static ikb_err_t prof_init(void **out_ctx, const ibr_host_t *host) {
    (void)host;
    profile_mock_ctx_t *c = (profile_mock_ctx_t *)calloc(1u, sizeof(*c));
    if (c == NULL) return IKB_ERR_NOMEM;

    /* Synthetic high-contrast QR + gradient border */
    for (uint32_t y = 0u; y < 64u; y++) {
        for (uint32_t x = 0u; x < 64u; x++) {
            bool cell = (((x / 4u) ^ (y / 4u)) & 1u) != 0u;
            c->qr_pixels[y * 64u + x] = cell ? 0x00u : 0xFFu;
        }
    }
    c->qr_bmp.pixels = c->qr_pixels;
    c->qr_bmp.width  = 64u;
    c->qr_bmp.height = 64u;
    c->qr_bmp.stride = 64u;

    /* Mid-gray gradient cover to verify Bayer4 ordered dithering on I1 & I4 */
    for (uint32_t y = 0u; y < 64u; y++) {
        for (uint32_t x = 0u; x < 48u; x++) {
            c->cov_pixels[y * 48u + x] = (uint8_t)((y * 255u) / 63u);
        }
    }
    c->cov_bmp.pixels = c->cov_pixels;
    c->cov_bmp.width  = 48u;
    c->cov_bmp.height = 64u;
    c->cov_bmp.stride = 48u;

    char spath[512];
    snprintf(spath, sizeof(spath), "%s/sample_book.ikb", IKB_TESTDATA_DIR);
    if (ikb_stdio_open_read(&c->book_file, spath, &c->book_io) != IKB_OK
        || ikb_open(&c->book_reader, &c->book_io, NULL) != IKB_OK
        || rd_source_from_ikb(&c->ikb_src, &c->book_reader, ikb_stdio_alloc_ptr(), &c->source) != IKB_OK) {
        ikb_stdio_close(&c->book_file);
        free(c);
        return IKB_ERR_IO;
    }

    *out_ctx = c;
    return IKB_OK;
}

static void prof_shutdown(void *raw) {
    profile_mock_ctx_t *c = (profile_mock_ctx_t *)raw;
    if (c == NULL) return;
    rd_source_ikb_free(&c->ikb_src);
    ikb_stdio_close(&c->book_file);
    free(c);
}

static ikb_err_t prof_describe(void *raw, ibr_view_desc_t *out) {
    profile_mock_ctx_t *c = (profile_mock_ctx_t *)raw;
    memset(out, 0, sizeof(*out));
    if (c->stage == 0) {
        out->kind                    = IBR_VIEW_MODAL;
        out->modal.title             = "扫码登录与同步进度";
        out->modal.body              = "请使用手机微信扫描下方二维码，正在同步离线章节缓存...";
        out->modal.center_image      = &c->qr_bmp;
        out->modal.progress_permille = 625;
        out->modal.buttons           = k_prof_modal_btns;
        out->modal.button_count      = 2u;
    } else if (c->stage == 1 || c->stage == 2) {
        out->kind             = IBR_VIEW_LIST;
        out->list.heading     = (c->stage == 1) ? "封面书架" : "多级目录";
        out->list.status_text = "3 项";
        out->list.item_count  = 3u;
        out->list.with_covers = (c->stage == 1);
        out->list.get_item    = prof_get_item;
    } else {
        out->kind                     = IBR_VIEW_READER;
        out->reader.source            = c->source;
        out->reader.initial_pos.chapter_uid = c->ikb_src.chapter_uids[1]; /* rich_illustrated */
        out->reader.book_title        = "三体";
    }
    return IKB_OK;
}

static ikb_err_t prof_on_action(void *raw, uint32_t act) {
    profile_mock_ctx_t *c = (profile_mock_ctx_t *)raw;
    if (act == 10u) c->stage = 1;
    return IKB_OK;
}

static ikb_err_t prof_on_select(void *raw, uint32_t idx) {
    (void)idx;
    profile_mock_ctx_t *c = (profile_mock_ctx_t *)raw;
    if (c->stage == 1) c->stage = 2;
    else if (c->stage == 2) c->stage = 3;
    return IKB_OK;
}

static bool prof_on_back(void *raw) {
    profile_mock_ctx_t *c = (profile_mock_ctx_t *)raw;
    if (c->stage > 0) {
        c->stage--;
        return true;
    }
    return false;
}

static const ibr_provider_t k_prof_provider = {
    "prof_mock", "ProfileTest", IBR_PROVIDER_API_V1,
    prof_init, NULL, NULL, prof_shutdown,
    prof_describe, prof_on_select, prof_on_action, prof_on_back, NULL
};

static void verify_profile_all_views(ibr_hw_profile_t prof,
                                     uint16_t exp_w, uint16_t exp_h,
                                     ikb_pixel_fmt_t exp_fmt, size_t exp_fb_bytes) {
    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, prof);
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    CHECK(ibr_shell_add_provider(shell, &k_prof_provider, NULL) == IKB_OK);

    size_t pix_cnt = (size_t)exp_w * (size_t)exp_h;
    uint8_t *l8 = (uint8_t *)malloc(pix_cnt);
    CHECK(l8 != NULL);

    /* View 1: MODAL (QR + progress bar) */
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    rd_fb_t fb;
    uint32_t pcnt = 0u;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb, NULL, &pcnt));
    CHECK(fb.width == exp_w && fb.height == exp_h && fb.fmt == exp_fmt);
    CHECK((size_t)fb.stride * (size_t)fb.height == exp_fb_bytes);
    uint64_t h_modal = fnv1a_bytes(fb.pixels, exp_fb_bytes);

    /* View 2: LIST with covers */
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_SELECT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb, NULL, &pcnt));
    uint64_t h_list_cov = fnv1a_bytes(fb.pixels, exp_fb_bytes);
    CHECK(h_list_cov != h_modal);

    /* View 3: LIST compact indented TOC */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb, NULL, &pcnt));
    uint64_t h_list_cmp = fnv1a_bytes(fb.pixels, exp_fb_bytes);
    CHECK(h_list_cmp != h_list_cov);

    /* View 4: READER */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb, NULL, &pcnt));
    uint64_t h_reader = fnv1a_bytes(fb.pixels, exp_fb_bytes);
    CHECK(h_reader != h_list_cmp);

    /* View 5: SHEET (overlay drawer + footnotes sub-sheet) */
    ibr_event_t tap_center = { IBR_EVT_TAP, IBR_KEY_NONE, (int16_t)(exp_w / 2u), (int16_t)(exp_h / 2u) };
    CHECK(ibr_shell_handle_event(shell, &tap_center, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb, NULL, &pcnt));
    uint64_t h_sheet = fnv1a_bytes(fb.pixels, exp_fb_bytes);
    CHECK(h_sheet != h_reader);

    CHECK(ibr_pal_posix_copy_last_frame_l8(pal_p, l8, pix_cnt) == IKB_OK);
    size_t n_black = 0u, n_white = 0u, n_mid = 0u;
    for (size_t i = 0u; i < pix_cnt; i++) {
        if (l8[i] == 0x00u) n_black++;
        else if (l8[i] == 0xFFu) n_white++;
        else n_mid++;
    }
    CHECK(n_black > 500u && n_white > 500u);
    if (exp_fmt == IKB_PIX_I1) {
        CHECK(n_mid == 0u); /* Strictly binary 1bpp framebuffer! */
    } else {
        CHECK(n_mid > 0u);
    }

    free(l8);
    ibr_shell_destroy(shell);
    ibr_pal_posix_destroy(pal_p);
}

static void test_hardware_profiles_s31_and_s3(void) {
    /* S31: 684x1216 I4 -> stride 342 * 1216 = 415,872 bytes */
    verify_profile_all_views(IBR_PROFILE_S31, 684u, 1216u, IKB_PIX_I4, 342u * 1216u);
    /* S3:  480x800  I1 -> stride 60  * 800  = 48,000 bytes */
    verify_profile_all_views(IBR_PROFILE_S3,  480u, 800u,  IKB_PIX_I1, 48000u);
}

/* -------------------------------------------------------------------------
 * Test 4: Monotonic doc_generation Cross-Book Same-UID Race & Reload I/O Faults
 * ------------------------------------------------------------------------- */
static bool write_test_ikc_file(const char *path, uint32_t uid, const char *repeat_line,
                                uint32_t repeat_count) {
    size_t line_len = strlen(repeat_line);
    size_t tot_len  = line_len * (size_t)repeat_count + (size_t)(repeat_count > 0u ? (repeat_count - 1u) : 0u);
    char *text = (char *)malloc(tot_len + 1u);
    if (text == NULL) return false;
    size_t pos = 0u;
    for (uint32_t i = 0u; i < repeat_count; i++) {
        if (i > 0u) {
            text[pos++] = '\n';
        }
        memcpy(text + pos, repeat_line, line_len);
        pos += line_len;
    }
    text[pos] = '\0';

    ikb_atomic_file_t af;
    ikb_io_t wio;
    if (ikb_atomic_begin(&af, path, &wio) != IKB_OK) {
        free(text);
        return false;
    }
    ikc_build_meta_t bm;
    memset(&bm, 0, sizeof(bm));
    bm.chapter_uid   = uid;
    bm.text_codec    = (uint8_t)IKB_CODEC_RAW;
    bm.compute_utf16 = true;
    bm.text          = text;
    bm.text_size     = (uint32_t)tot_len;

    ikc_header_t hdr;
    ikb_err_t err = ikc_write(&wio, &bm, NULL, NULL, ikb_stdio_alloc_ptr(), &hdr);
    free(text);
    if (err != IKB_OK) {
        ikb_atomic_abort(&af);
        return false;
    }
    return ikb_atomic_commit(&af) == IKB_OK;
}

typedef struct {
    char             ikc_path[640];
    bool             ready;
    uint32_t         uid;
    uint32_t         init_offset;
    uint64_t         doc_gen;
    const ibr_pal_t *pal;
} race_doc_t;

typedef struct {
    ikb_io_t io;
} race_ch_handle_t;

typedef struct {
    ibr_host_t *host;
    race_doc_t *doc;
    uint64_t    captured_gen;
    uint32_t    captured_uid;
} race_job_t;

typedef struct {
    ibr_host_t  host;
    race_doc_t  doc_a;
    race_doc_t  doc_b;
    int         active_which; /* 0 = list, 1 = doc_a, 2 = doc_b */
    uint64_t    prov_token;
    race_job_t  jobs[8];
    uint32_t    job_count;
} race_prov_ctx_t;

static uint32_t race_src_count(void *ctx) {
    (void)ctx;
    return 1u;
}

static ikb_err_t race_src_meta(void *ctx, uint32_t idx, rd_chapter_meta_t *out) {
    race_doc_t *d = (race_doc_t *)ctx;
    if (idx != 0u) return IKB_ERR_NOT_FOUND;
    memset(out, 0, sizeof(*out));
    out->chapter_uid   = d->uid;
    out->text_raw_size = 2048u;
    out->missing       = !d->ready;
    return IKB_OK;
}

static ikb_err_t race_src_open(void *ctx, uint32_t idx, ikc_reader_t *out_ch) {
    race_doc_t *d = (race_doc_t *)ctx;
    if (idx != 0u || !d->ready) {
        return IKB_ERR_NOT_FOUND;
    }
    ikb_io_t io;
    ikb_err_t err = d->pal->fs.open_read(d->pal->fs.ctx, d->ikc_path, &io);
    if (err != IKB_OK) {
        return err;
    }
    err = ikc_open(out_ch, &io, NULL);
    if (err != IKB_OK) {
        d->pal->fs.close_io(d->pal->fs.ctx, &io);
        return err;
    }
    return IKB_OK;
}

static void race_src_close(void *ctx, uint32_t idx, ikc_reader_t *ch) {
    (void)idx;
    race_doc_t *d = (race_doc_t *)ctx;
    if (ch != NULL && ch->io.ctx != NULL) {
        d->pal->fs.close_io(d->pal->fs.ctx, &ch->io);
    }
}

static void race_io_worker_job(void *raw) {
    race_job_t *j = (race_job_t *)raw;
    j->doc->ready = true;
    j->host->notify_chapter_ready(j->host->host_ctx, j->captured_gen, j->captured_uid);
}

static void race_on_doc_opened(void *doc_ctx, uint64_t gen) {
    race_doc_t *d = (race_doc_t *)doc_ctx;
    d->doc_gen = gen;
}

static race_prov_ctx_t *g_active_race_prov = NULL;

static void race_on_missing(void *doc_ctx, uint32_t ch_idx, uint32_t ch_uid) {
    (void)ch_idx;
    race_doc_t *d = (race_doc_t *)doc_ctx;
    race_prov_ctx_t *p = g_active_race_prov;
    if (p == NULL || p->job_count >= 8u) return;
    race_job_t *j = &p->jobs[p->job_count++];
    j->host         = &p->host;
    j->doc          = d;
    j->captured_gen = d->doc_gen;
    j->captured_uid = ch_uid;
    (void)p->host.pal->task.submit_io(p->host.pal->task.ctx, race_io_worker_job, j);
}

static const ibr_doc_hooks_t k_race_hooks = {
    race_on_doc_opened, NULL, race_on_missing, NULL, NULL, NULL
};

static ikb_err_t race_prov_init(void **out_ctx, const ibr_host_t *host) {
    race_prov_ctx_t *p = g_active_race_prov;
    p->host = *host;
    p->doc_a.pal = host->pal;
    p->doc_b.pal = host->pal;
    *out_ctx = p;
    return IKB_OK;
}

static void race_prov_shutdown(void *raw) {
    (void)raw;
}

static ikb_err_t race_prov_describe(void *raw, ibr_view_desc_t *out) {
    race_prov_ctx_t *p = (race_prov_ctx_t *)raw;
    memset(out, 0, sizeof(*out));
    if (p->active_which == 0) {
        out->kind         = IBR_VIEW_LIST;
        out->list.heading = "RaceTest";
        return IKB_OK;
    }
    race_doc_t *d = (p->active_which == 1) ? &p->doc_a : &p->doc_b;
    out->kind                           = IBR_VIEW_READER;
    out->reader.source.chapter_count    = race_src_count;
    out->reader.source.chapter_meta     = race_src_meta;
    out->reader.source.open_chapter     = race_src_open;
    out->reader.source.close_chapter    = race_src_close;
    out->reader.source.ctx              = d;
    out->reader.initial_pos.chapter_uid = d->uid;
    out->reader.initial_pos.text_offset = d->init_offset;
    out->reader.book_title              = (p->active_which == 1) ? "DocA" : "DocB";
    out->reader.hooks                   = &k_race_hooks;
    out->reader.doc_ctx                 = d;
    out->reader.doc_generation          = p->prov_token;
    return IKB_OK;
}

static bool race_prov_back(void *raw) {
    race_prov_ctx_t *p = (race_prov_ctx_t *)raw;
    if (p->active_which != 0) {
        p->active_which = 0;
        return true;
    }
    return false;
}

static const ibr_provider_t k_race_provider = {
    "race", "RaceProvider", IBR_PROVIDER_API_V1,
    race_prov_init, NULL, NULL, race_prov_shutdown,
    race_prov_describe, NULL, NULL, race_prov_back, NULL
};

static void test_doc_generation_and_reload_fault_injection(void) {
    char tdir[512];
    make_temp_dir("doc_gen", tdir, sizeof(tdir));

    race_prov_ctx_t rctx;
    memset(&rctx, 0, sizeof(rctx));
    rctx.doc_a.uid = 42u;
    rctx.doc_b.uid = 42u; /* Identical chapter_uid = 42 across DocA and DocB! */
    snprintf(rctx.doc_a.ikc_path, sizeof(rctx.doc_a.ikc_path), "%s/doc_a_42.ikc", tdir);
    snprintf(rctx.doc_b.ikc_path, sizeof(rctx.doc_b.ikc_path), "%s/doc_b_42.ikc", tdir);

    CHECK(write_test_ikc_file(rctx.doc_a.ikc_path, 42u,
                              "Alpha book chapter forty-two paragraph line for anchor testing.", 120u));
    CHECK(write_test_ikc_file(rctx.doc_b.ikc_path, 42u,
                              "Bravo distinct second book sharing UID 42 completely untouched.", 40u));

    rctx.doc_a.ready = false; /* DocA starts uncached */
    rctx.doc_b.ready = true;  /* DocB is already cached */
    g_active_race_prov = &rctx;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    pcfg.manual_io_mode = true; /* Hold background IO jobs for deterministic interleaving */

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    CHECK(ibr_shell_add_provider(shell, &k_race_provider, NULL) == IKB_OK);

    /* Step 1: Open DocA (uid=42, missing) -> mints doc_generation = 1 and queues IO job */
    rctx.active_which = 1;
    rctx.prov_token   = 101ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.missing);
    CHECK(rctx.doc_a.doc_gen == 1ull);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    /* Step 2: Switch directly to DocB (uid=42, ready) -> mints doc_generation = 2 */
    rctx.active_which = 2;
    rctx.prov_token   = 102ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(rctx.doc_b.doc_gen == 2ull);
    CHECK(memcmp(sess->cur.view.text, "Bravo distinct", 14u) == 0);

    rd_fb_t fb_before;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_before, NULL, NULL));
    size_t fb_bytes = (size_t)fb_before.stride * (size_t)fb_before.height;
    uint64_t hash_doc_b = fnv1a_bytes(fb_before.pixels, fb_bytes);

    /* Step 3: Complete DocA's stale IO job (gen=1, uid=42) while DocB (gen=2, uid=42) is open! */
    CHECK(ibr_pal_posix_step_io(pal_p));
    ibr_shell_stats_t stats;
    ibr_shell_get_stats(shell, &stats);
    CHECK(stats.stale_notifications_dropped == 1u);
    CHECK(stats.chapter_reloads_ok == 0u);

    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && memcmp(sess->cur.view.text, "Bravo distinct", 14u) == 0);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    rd_fb_t fb_after;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_after, NULL, NULL));
    CHECK(fnv1a_bytes(fb_after.pixels, fb_bytes) == hash_doc_b);

    /* Step 4: Close & reopen DocA (still simulate missing -> materializes on gen=3) */
    rctx.doc_a.ready        = false;
    rctx.doc_a.init_offset  = 2500u;
    rctx.active_which       = 1;
    rctx.prov_token         = 103ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    CHECK(rctx.doc_a.doc_gen == 3ull);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.missing);

    /* Stale gen=1 notification again -> MUST NOT reload gen=3! */
    rctx.doc_a.ready = true;
    rctx.host.notify_chapter_ready(rctx.host.host_ctx, 1ull, 42u);
    ibr_shell_get_stats(shell, &stats);
    CHECK(stats.stale_notifications_dropped == 2u);
    CHECK(ibr_shell_reader_session(shell)->cur.missing);

    /* Now step gen=3's real IO completion -> reloads DocA cleanly at init_offset=2500! */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &stats);
    CHECK(stats.chapter_reloads_ok == 1u);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(2500u >= pinfo.text_offset && 2500u < pinfo.text_end_offset);
    uint32_t anchor_before_update = sess->anchor_offset;
    CHECK(anchor_before_update > 0u);

    /* Step 5: Reload I/O fault injection -> preserves readable page, retry succeeds! */
    CHECK(write_test_ikc_file(rctx.doc_a.ikc_path, 42u,
                              "Alpha UPDATED chapter forty-two paragraph line for anchor testing.", 120u));
    ibr_pal_posix_inject_io_error(pal_p, 1u);
    rctx.host.notify_chapter_updated(rctx.host.host_ctx, 3ull, 42u);

    ibr_shell_get_stats(shell, &stats);
    CHECK(stats.chapter_reloads_failed == 1u);
    CHECK(stats.last_reload_err == IKB_ERR_IO);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(sess->anchor_offset == anchor_before_update);
    CHECK(memcmp(sess->cur.view.text, "Alpha book", 10u) == 0); /* Old readable chapter intact! */

    /* Clear fault (already consumed) & retry notify_chapter_updated -> succeeds & preserves anchor! */
    rctx.host.notify_chapter_updated(rctx.host.host_ctx, 3ull, 42u);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &stats);
    CHECK(stats.chapter_reloads_ok == 2u);
    CHECK(stats.last_reload_err == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(sess->anchor_offset == anchor_before_update);
    CHECK(memcmp(sess->cur.view.text, "Alpha UPDATED", 13u) == 0);

    ibr_shell_destroy(shell);
    ibr_pal_posix_destroy(pal_p);
    g_active_race_prov = NULL;
    rm_rf(tdir);
}

/* -------------------------------------------------------------------------
 * Test 5: Suspend / Resume (0 Open FILE* Handles) & Dynamic .so Plugin Unload
 * ------------------------------------------------------------------------- */
static void test_suspend_resume_and_dynamic_plugin_unload(void) {
    char tdir[512];
    make_temp_dir("suspend_plug", tdir, sizeof(tdir));
    char books_dir[560], cache_dir[560], target_ikb[620], src_ikb[512];
    snprintf(books_dir,  sizeof(books_dir),  "%s/books", tdir);
    snprintf(cache_dir,  sizeof(cache_dir),  "%s/cache", tdir);
    snprintf(target_ikb, sizeof(target_ikb), "%s/books/sample_book.ikb", tdir);
    snprintf(src_ikb,    sizeof(src_ikb),    "%s/sample_book.ikb", IKB_TESTDATA_DIR);
    CHECK(mkdir(books_dir, 0755) == 0);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(copy_file(src_ikb, target_ikb));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_CUSTOM);
    pcfg.custom_width       = 400u;
    pcfg.custom_height      = 520u;
    pcfg.custom_fmt         = IKB_PIX_I4;
    pcfg.custom_gray_levels = 16u;
    pcfg.custom_has_touch   = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal       = &pal;
    scfg.books_dir = books_dir;
    scfg.cache_dir = cache_dir;

    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    CHECK(ibr_shell_add_provider(shell, ibr_local_provider_get(), NULL) == IKB_OK);

    /* Load dynamic plugin module via dlopen */
    ibr_plugin_t plug;
    CHECK(ibr_plugin_load(IBR_MOCK_PLUGIN_PATH, &plug) == IKB_OK);
    CHECK(plug.provider != NULL && strcmp(plug.provider->id, "mock_plugin") == 0);
    CHECK(ibr_shell_add_provider(shell, plug.provider, NULL) == IKB_OK);
    CHECK(ibr_shell_provider_count(shell) == 2u);

    /* Open local_provider book & turn to illustrated chapter 2 */
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_SELECT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_NEXT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) >= 1u);

    /* Suspend while reading -> MUST detach all FILE* handles (open_file_count == 0)! */
    ibr_event_t sus_ev = { IBR_EVT_SUSPEND, IBR_KEY_NONE, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &sus_ev, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);

    /* Resume -> reattaches FILE* and continues turning pages seamlessly! */
    ibr_event_t res_ev = { IBR_EVT_RESUME, IBR_KEY_NONE, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &res_ev, NULL) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) >= 1u);
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK); /* turn page after wake */

    /* Switch to dynamic plugin (provider index 1) via HOME key */
    ev.key = IBR_KEY_HOME;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    CHECK(st.active_provider_index == 1u);

    /* Verify plugin received host->cache_dir inside init() */
    ibr_list_item_t pitem;
    void *pctx = ibr_shell_provider_ctx(shell, 1u);
    ibr_view_desc_t pview;
    CHECK(plug.provider->describe_view(pctx, &pview) == IKB_OK);
    CHECK(pview.list.get_item(pctx, 0u, &pitem));
    CHECK(strcmp(pitem.subtitle, "cache_dir=ok") == 0);

    /* Open plugin book -> starts missing -> background IO thread wakes UI -> reloads! */
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);

    /* Step shell event loop to receive background wake_ui() and reload chapter 777 */
    for (int tries = 0; tries < 20; tries++) {
        const rd_session_t *ps = ibr_shell_reader_session(shell);
        if (ps != NULL && !ps->cur.missing) {
            break;
        }
        (void)ibr_shell_step(shell, 50, NULL);
    }
    const rd_session_t *ps = ibr_shell_reader_session(shell);
    CHECK(ps != NULL && !ps->cur.missing);
    CHECK(memcmp(ps->cur.view.text, "Dynamic dlopen plugin", 21u) == 0);

    /* Back out of plugin reader, unmount provider, and dlclose plugin cleanly */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_remove_provider(shell, plug.provider) == IKB_OK);
    ibr_plugin_unload(&plug);
    CHECK(plug.dl_handle == NULL && plug.provider == NULL);

    /* Destroy shell & verify zero leaked blocks or open handles */
    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.fast_live_blocks == 0u);
    CHECK(mst.large_live_bytes == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_registered_io_count(pal_p) == 0u);

    ibr_pal_posix_destroy(pal_p);
    rm_rf(tdir);
}

/* -------------------------------------------------------------------------
 * Test 6: Regressions for Zero-Toolbar Transition, List Cursor Isolation,
 *         and Corrupt Initial Chapter Recovery in `ibr_shell_run()`
 * ------------------------------------------------------------------------- */
typedef struct {
    int            screen; /* 0=shelf(tb=2), 1=sublist(tb=0), 2=toc(tb=0), 3=reader */
    uint32_t       active_book;
    uint32_t       active_ch_uid;
    uint32_t       last_sublist_sel;
    bool           corrupt_book0;
    ikb_stdio_file_t ch_file;
    ikb_io_t       ch_io;
    ikc_reader_t   ch_reader;
} nav_reg_ctx_t;

static const ibr_action_item_t k_nav_shelf_tb[] = {
    { 1u, "刷新", false },
    { 2u, "离线管理", false }
};

static const ibr_action_item_t k_nav_reader_menu[] = {
    { 3u, "目录", false }
};

static uint32_t nav_src_count(void *ctx) {
    (void)ctx;
    return 3u;
}

static ikb_err_t nav_src_meta(void *ctx, uint32_t index, rd_chapter_meta_t *out) {
    (void)ctx;
    if (index >= 3u) return IKB_ERR_NOT_FOUND;
    memset(out, 0, sizeof(*out));
    out->chapter_uid   = 10u + index;
    out->text_raw_size = 64u;
    out->missing       = false;
    return IKB_OK;
}

static ikb_err_t nav_src_open(void *ctx, uint32_t index, ikc_reader_t *out_ch) {
    nav_reg_ctx_t *c = (nav_reg_ctx_t *)ctx;
    if (index >= 3u) return IKB_ERR_NOT_FOUND;
    if (c->active_book == 0u && c->corrupt_book0) {
        return IKB_ERR_FORMAT; /* Simulate corrupt chapter on SD card */
    }
    *out_ch = c->ch_reader;
    out_ch->hdr.chapter_uid = 10u + index;
    return IKB_OK;
}

static void nav_src_close(void *ctx, uint32_t index, ikc_reader_t *ch) {
    (void)ctx;
    (void)index;
    (void)ch;
}

static void nav_on_close_doc(void *doc_ctx) {
    nav_reg_ctx_t *c = (nav_reg_ctx_t *)doc_ctx;
    if (c->screen == 3) {
        c->screen = 0;
    }
}

static const ibr_doc_hooks_t k_nav_doc_hooks = {
    NULL, NULL, NULL, NULL, NULL, nav_on_close_doc
};

static bool nav_get_shelf_item(void *raw, uint32_t idx, ibr_list_item_t *out) {
    (void)raw;
    if (idx >= 3u) return false;
    memset(out, 0, sizeof(*out));
    out->title    = (idx == 0u) ? "Book Zero" : ((idx == 1u) ? "Book One" : "Book Two");
    out->subtitle = "Author";
    return true;
}

static bool nav_get_toc_item(void *raw, uint32_t idx, ibr_list_item_t *out) {
    (void)raw;
    if (idx >= 3u) return false;
    memset(out, 0, sizeof(*out));
    out->title = (idx == 0u) ? "Ch 10" : ((idx == 1u) ? "Ch 11" : "Ch 12");
    return true;
}

static ikb_err_t nav_init(void **out_ctx, const ibr_host_t *host) {
    (void)host;
    nav_reg_ctx_t *c = (nav_reg_ctx_t *)calloc(1u, sizeof(*c));
    if (c == NULL) return IKB_ERR_NOMEM;
    char min_path[512];
    snprintf(min_path, sizeof(min_path), "%s/minimal.ikc", IKB_TESTDATA_DIR);
    if (ikb_stdio_open_read(&c->ch_file, min_path, &c->ch_io) != IKB_OK
        || ikc_open(&c->ch_reader, &c->ch_io, NULL) != IKB_OK) {
        ikb_stdio_close(&c->ch_file);
        free(c);
        return IKB_ERR_IO;
    }
    c->last_sublist_sel = UINT32_MAX;
    *out_ctx = c;
    return IKB_OK;
}

static void nav_shutdown(void *raw) {
    nav_reg_ctx_t *c = (nav_reg_ctx_t *)raw;
    if (c == NULL) return;
    ikb_stdio_close(&c->ch_file);
    free(c);
}

static ikb_err_t nav_describe(void *raw, ibr_view_desc_t *out) {
    nav_reg_ctx_t *c = (nav_reg_ctx_t *)raw;
    memset(out, 0, sizeof(*out));
    if (c->screen == 0) {
        out->kind                 = IBR_VIEW_LIST;
        out->list.heading         = "书架";
        out->list.item_count      = 3u;
        out->list.with_covers     = true;
        out->list.get_item        = nav_get_shelf_item;
        out->list.toolbar_actions = k_nav_shelf_tb;
        out->list.toolbar_count   = 2u;
    } else if (c->screen == 1) {
        out->kind                 = IBR_VIEW_LIST;
        out->list.heading         = "离线缓存管理 · 选择书籍";
        out->list.item_count      = 3u;
        out->list.with_covers     = true;
        out->list.get_item        = nav_get_shelf_item;
        out->list.toolbar_actions = NULL;
        out->list.toolbar_count   = 0u;
    } else if (c->screen == 2) {
        out->kind                 = IBR_VIEW_LIST;
        out->list.heading         = "目录";
        out->list.item_count      = 3u;
        out->list.with_covers     = false;
        out->list.get_item        = nav_get_toc_item;
    } else {
        out->kind                          = IBR_VIEW_READER;
        out->reader.source.chapter_count   = nav_src_count;
        out->reader.source.chapter_meta    = nav_src_meta;
        out->reader.source.open_chapter    = nav_src_open;
        out->reader.source.close_chapter   = nav_src_close;
        out->reader.source.ctx             = c;
        out->reader.initial_pos.chapter_uid = c->active_ch_uid;
        out->reader.book_title             = "TestBook";
        out->reader.hooks                  = &k_nav_doc_hooks;
        out->reader.doc_ctx                = c;
        out->reader.menu_actions           = k_nav_reader_menu;
        out->reader.menu_action_count      = 1u;
    }
    return IKB_OK;
}

static ikb_err_t nav_on_select(void *raw, uint32_t idx) {
    nav_reg_ctx_t *c = (nav_reg_ctx_t *)raw;
    if (c->screen == 0) {
        c->active_book   = idx;
        c->active_ch_uid = 10u;
        c->screen        = 3;
    } else if (c->screen == 1) {
        c->last_sublist_sel = idx;
        c->screen           = 0;
    } else if (c->screen == 2) {
        c->active_ch_uid = 10u + idx;
        c->screen        = 3;
    }
    return IKB_OK;
}

static ikb_err_t nav_on_action(void *raw, uint32_t act) {
    nav_reg_ctx_t *c = (nav_reg_ctx_t *)raw;
    if (act == 2u) c->screen = 1;
    else if (act == 3u) c->screen = 2;
    return IKB_OK;
}

static bool nav_on_back(void *raw) {
    nav_reg_ctx_t *c = (nav_reg_ctx_t *)raw;
    if (c->screen != 0) {
        c->screen = 0;
        return true;
    }
    return false;
}

static const ibr_provider_t k_nav_reg_provider = {
    "nav_reg", "NavRegression", IBR_PROVIDER_API_V1,
    nav_init, NULL, NULL, nav_shutdown,
    nav_describe, nav_on_select, nav_on_action, nav_on_back, NULL
};

static void test_toolbar_zero_div_list_isolation_and_corrupt_open_recovery(void) {
    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    void *raw_ctx = NULL;
    CHECK(ibr_shell_add_provider(shell, &k_nav_reg_provider, &raw_ctx) == IKB_OK);
    nav_reg_ctx_t *nctx = (nav_reg_ctx_t *)raw_ctx;
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    /* 6A (Defect 1): Focus Shelf toolbar -> select "离线管理" (screen 1, toolbar_count == 0)
     * -> press NEXT/PREV/SELECT -> MUST NOT divide by zero, MUST move row 0 -> 1! */
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_MENU, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_NEXT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_SELECT; /* triggers action 2 -> screen 1 (zero toolbar!) */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_NEXT; /* moves sublist row 0 -> 1 without SIGFPE! */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(nctx->last_sublist_sel == 1u && nctx->screen == 0);

    /* 6B (Defect 2): Select Shelf Book #1 (index 1) -> open TOC -> immediate SELECT
     * MUST open Chapter 0 (uid=10), NOT Chapter 1! Then select TOC Chapter 2 (uid=12),
     * press BACK to Shelf -> Shelf cursor MUST still be on Book #1 (index 1), NOT 2! */
    ev.key = IBR_KEY_NEXT; /* Shelf row 0 -> 1 */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_SELECT; /* open Book #1 */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(nctx->active_book == 1u && ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);

    /* Open Reader Sheet -> item 4 ("目录") */
    ev.key = IBR_KEY_MENU;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_NEXT;
    for (int i = 0; i < 4; i++) {
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    }
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

    /* Immediate SELECT on TOC -> MUST pick TOC index 0 (uid = 10)! */
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    CHECK(ibr_shell_reader_session(shell)->cur.chapter_index == 0u);

    /* Re-open TOC, select index 2 (Chapter 3), then BACK to Shelf */
    ev.key = IBR_KEY_MENU;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_NEXT;
    for (int i = 0; i < 4; i++) {
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    }
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_NEXT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK); /* TOC row 2 */
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_reader_session(shell)->cur.chapter_index == 2u);

    ev.key = IBR_KEY_BACK; /* Exit Reader -> Shelf */
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

    /* Immediate SELECT on Shelf -> MUST reopen Book #1 (index 1), NOT Book #2! */
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(nctx->active_book == 1u);
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    /* 6C (Defect 3): Move to Book #0, mark Book #0 corrupt (IKB_ERR_FORMAT),
     * queue SELECT + QUIT, and verify `ibr_shell_run()` recovers to Shelf
     * cleanly with IKB_OK instead of aborting the UI event loop! */
    nctx->corrupt_book0 = true;
    CHECK(ibr_pal_posix_push_key(pal_p, IBR_KEY_PREV));   /* Shelf row 1 -> 0 */
    CHECK(ibr_pal_posix_push_key(pal_p, IBR_KEY_SELECT)); /* Open corrupt Book #0 */
    ibr_event_t qev = { IBR_EVT_QUIT, IBR_KEY_NONE, 0, 0 };
    CHECK(ibr_pal_posix_push_event(pal_p, &qev));

    CHECK(ibr_shell_run(shell) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);
    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    CHECK(!st.in_reader && st.last_reload_err == IKB_ERR_FORMAT);

    ibr_shell_destroy(shell);
    ibr_pal_posix_destroy(pal_p);
}

/* -------------------------------------------------------------------------
 * 7. Narrow 480x800 (ESP32-S3 397) 25px Font Toolbar Wrapping Regression
 * ------------------------------------------------------------------------- */
static int16_t wide25_measure(void *ctx, uint32_t cp) {
    (void)ctx;
    return (cp < 0x80u) ? 14 : 25;
}

static bool wide25_glyph(void *ctx, uint32_t cp, rd_glyph_t *out) {
    (void)ctx;
    static const uint8_t dot[4] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu };
    memset(out, 0, sizeof(*out));
    out->width     = 2u;
    out->height    = 2u;
    out->stride    = 2u;
    out->bearing_x = 1;
    out->bearing_y = 14;
    out->advance   = wide25_measure(NULL, cp);
    out->bitmap    = dot;
    out->is_a8     = 1u;
    return true;
}

static const rd_face_t *wide25_resolve(void *ctx, const rd_text_style_t *style) {
    (void)style;
    return (const rd_face_t *)ctx;
}

typedef struct {
    const char              *heading;
    const ibr_action_item_t *toolbar;
    uint8_t                  toolbar_cnt;
    uint32_t                 last_action;
} narrow_prov_ctx_t;

static ikb_err_t narrow_prov_init(void **out, const ibr_host_t *host) {
    (void)host;
    narrow_prov_ctx_t *p = (narrow_prov_ctx_t *)calloc(1u, sizeof(*p));
    if (p == NULL) return IKB_ERR_NOMEM;
    *out = p;
    return IKB_OK;
}

static void narrow_prov_shutdown(void *ctx) { free(ctx); }

static bool narrow_prov_get_item(void *ctx, uint32_t idx, ibr_list_item_t *out) {
    (void)ctx;
    if (idx > 0u) return false;
    out->title = "示例书籍";
    return true;
}

static ikb_err_t narrow_prov_describe(void *raw, ibr_view_desc_t *out) {
    narrow_prov_ctx_t *p = (narrow_prov_ctx_t *)raw;
    memset(out, 0, sizeof(*out));
    out->kind                 = IBR_VIEW_LIST;
    out->list.heading         = p->heading ? p->heading : "书架";
    out->list.item_count      = 1u;
    out->list.with_covers     = true;
    out->list.get_item        = narrow_prov_get_item;
    out->list.toolbar_actions = p->toolbar;
    out->list.toolbar_count   = p->toolbar_cnt;
    return IKB_OK;
}

static ikb_err_t narrow_prov_action(void *raw, uint32_t act) {
    ((narrow_prov_ctx_t *)raw)->last_action = act;
    return IKB_OK;
}

static const ibr_provider_t k_narrow_prov_a = {
    "p_a", "微信读书", IBR_PROVIDER_API_V1,
    narrow_prov_init, NULL, NULL, narrow_prov_shutdown,
    narrow_prov_describe, NULL, narrow_prov_action, NULL, NULL
};
static const ibr_provider_t k_narrow_prov_b = {
    "p_b", "本地书库", IBR_PROVIDER_API_V1,
    narrow_prov_init, NULL, NULL, narrow_prov_shutdown,
    narrow_prov_describe, NULL, narrow_prov_action, NULL, NULL
};

static void test_narrow_480_toolbar_wraps_provider_switch(void) {
    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S3);

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    /* Simulate 397-reader's 25px minimum flash fontpack UI face */
    rd_face_t face25;
    memset(&face25, 0, sizeof(face25));
    face25.size_px         = 25u;
    face25.line_height     = 30;
    face25.ascent          = 24;
    face25.em_width        = 25;
    face25.measure_advance = wide25_measure;
    face25.get_glyph       = wide25_glyph;
    pal.ui_font.resolve    = wide25_resolve;
    pal.ui_font.ctx        = &face25;

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;

    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);

    static const ibr_action_item_t k_four_btns[4] = {
        { 1u, "刷新",      false },
        { 2u, "目录/离线", false },
        { 3u, "同步进度",  false },
        { 4u, "账号",      false }
    };
    void *ctx_a = NULL;
    void *ctx_b = NULL;
    CHECK(ibr_shell_add_provider(shell, &k_narrow_prov_a, &ctx_a) == IKB_OK);
    CHECK(ibr_shell_add_provider(shell, &k_narrow_prov_b, &ctx_b) == IKB_OK);
    ((narrow_prov_ctx_t *)ctx_a)->heading     = "微信读书 · 书架";
    ((narrow_prov_ctx_t *)ctx_a)->toolbar     = k_four_btns;
    ((narrow_prov_ctx_t *)ctx_a)->toolbar_cnt = 4u;
    ((narrow_prov_ctx_t *)ctx_b)->heading     = "本地书库";

    CHECK(ibr_shell_force_present(shell) == IKB_OK);

    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    CHECK(st.active_provider_index == 0u);

    /* Toolbar navigation: MENU focuses btn 0 ("刷新"), 4x NEXT MUST reach
     * wrapped row-2 synthetic btn 4 ("书源 1/2"), and SELECT switches to provider 1! */
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_MENU, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ev.key = IBR_KEY_NEXT;
    for (int i = 0; i < 4; i++) {
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    }
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    ibr_shell_get_stats(shell, &st);
    CHECK(st.active_provider_index == 1u);

    /* Switch back via tap on row-2 wrapped button after returning to provider 0 */
    ev.key = IBR_KEY_HOME;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.active_provider_index == 0u);

    /* Tap inside row 2 left side (top_bar=46, row1=44 -> row2 y~[94..130], x=40) */
    ibr_event_t tap = { IBR_EVT_TAP, IBR_KEY_NONE, 40, 110 };
    CHECK(ibr_shell_handle_event(shell, &tap, NULL) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.active_provider_index == 1u);

    ibr_shell_destroy(shell);
    ibr_pal_posix_destroy(pal_p);
}

int main(void) {
    printf("Running ibreader PAL, 5-View UI Shell, and Local Provider test suite...\n");
    RUN_TEST(test_pal_posix_quota_fs_and_scoped_recovery);
    RUN_TEST(test_local_provider_scan_and_anchor_persistence);
    RUN_TEST(test_hardware_profiles_s31_and_s3);
    RUN_TEST(test_doc_generation_and_reload_fault_injection);
    RUN_TEST(test_suspend_resume_and_dynamic_plugin_unload);
    RUN_TEST(test_toolbar_zero_div_list_isolation_and_corrupt_open_recovery);
    RUN_TEST(test_narrow_480_toolbar_wraps_provider_switch);

    if (g_tests_failed > 0) {
        fprintf(stderr, "FAILED: %d / %d test groups failed\n", g_tests_failed, g_tests_run);
        return 1;
    }
    printf("ALL %d TEST GROUPS PASSED!\n", g_tests_run);
    return 0;
}
