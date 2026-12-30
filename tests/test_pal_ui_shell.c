#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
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
    "prof_mock", "ProfileTest", IBR_PROVIDER_API_V2,
    prof_init, NULL, NULL, prof_shutdown,
    prof_describe, prof_on_select, prof_on_action, prof_on_back, NULL,
    (uint32_t)sizeof(ibr_provider_t), NULL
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
    (void)j->host->notify_chapter_ready(j->host->host_ctx, j->captured_gen, j->captured_uid);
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
    "race", "RaceProvider", IBR_PROVIDER_API_V2,
    race_prov_init, NULL, NULL, race_prov_shutdown,
    race_prov_describe, NULL, NULL, race_prov_back, NULL,
    (uint32_t)sizeof(ibr_provider_t), NULL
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
    CHECK(rctx.host.notify_chapter_ready(rctx.host.host_ctx, 1ull, 42u) == IKB_ERR_ABORTED);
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
    CHECK(rctx.host.notify_chapter_updated(rctx.host.host_ctx, 3ull, 42u) == IKB_ERR_IO);

    ibr_shell_get_stats(shell, &stats);
    CHECK(stats.chapter_reloads_failed == 1u);
    CHECK(stats.last_reload_err == IKB_ERR_IO);
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(sess->anchor_offset == anchor_before_update);
    CHECK(memcmp(sess->cur.view.text, "Alpha book", 10u) == 0); /* Old readable chapter intact! */

    /* Clear fault (already consumed) & retry notify_chapter_updated -> succeeds & preserves anchor! */
    CHECK(rctx.host.notify_chapter_updated(rctx.host.host_ctx, 3ull, 42u) == IKB_OK);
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
    "nav_reg", "NavRegression", IBR_PROVIDER_API_V2,
    nav_init, NULL, NULL, nav_shutdown,
    nav_describe, nav_on_select, nav_on_action, nav_on_back, NULL,
    (uint32_t)sizeof(ibr_provider_t), NULL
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
    "p_a", "微信读书", IBR_PROVIDER_API_V2,
    narrow_prov_init, NULL, NULL, narrow_prov_shutdown,
    narrow_prov_describe, NULL, narrow_prov_action, NULL, NULL,
    (uint32_t)sizeof(ibr_provider_t), NULL
};
static const ibr_provider_t k_narrow_prov_b = {
    "p_b", "本地书库", IBR_PROVIDER_API_V2,
    narrow_prov_init, NULL, NULL, narrow_prov_shutdown,
    narrow_prov_describe, NULL, narrow_prov_action, NULL, NULL,
    (uint32_t)sizeof(ibr_provider_t), NULL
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

/* -------------------------------------------------------------------------
 * 8. Host Regression Suite (`docs/architecture.md` §6 Cases 1-5)
 *    Verified across BOTH S31 (684x1216 I4) AND S3 (480x800 I1) profiles
 *    using a generic mock provider (zero libweread dependency).
 * ------------------------------------------------------------------------- */
static const char *s6_profile_name(ibr_hw_profile_t prof) {
    return (prof == IBR_PROFILE_S31) ? "S31(684x1216 I4)" : "S3(480x800 I1)";
}

static void s6_log_state(const char *case_tag, ibr_hw_profile_t prof,
                         const char *step, const ibr_shell_t *shell) {
    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    uint32_t ch_uid  = 0u;
    uint32_t txt_off = 0u;
    uint32_t missing = 0u;
    if (sess != NULL) {
        rd_position_t pos;
        if (rd_session_get_position(sess, &pos) == IKB_OK) {
            ch_uid  = pos.chapter_uid;
            txt_off = pos.text_offset;
        }
        missing = sess->cur.missing ? 1u : 0u;
    }
    printf("    [%s | %s | %s] doc_gen=%llu ch_uid=%u text_off=%u missing=%u "
           "reloads_ok=%u reloads_fail=%u stale_drop=%u\n",
           case_tag, s6_profile_name(prof), step,
           (unsigned long long)st.active_doc_generation,
           (unsigned)ch_uid, (unsigned)txt_off, (unsigned)missing,
           (unsigned)st.chapter_reloads_ok, (unsigned)st.chapter_reloads_failed,
           (unsigned)st.stale_notifications_dropped);
}

typedef struct {
    ibr_pal_fs_t orig;
    bool         fail_reattach;
    uint32_t     open_read_calls;
    uint32_t     reattach_calls;
} s6_fs_wrap_t;

static ikb_err_t s6_wrap_open_read(void *ctx, const char *path, ikb_io_t *out_io) {
    s6_fs_wrap_t *w = (s6_fs_wrap_t *)ctx;
    w->open_read_calls++;
    return w->orig.open_read(w->orig.ctx, path, out_io);
}

static void s6_wrap_close_io(void *ctx, ikb_io_t *io) {
    s6_fs_wrap_t *w = (s6_fs_wrap_t *)ctx;
    w->orig.close_io(w->orig.ctx, io);
}

static void s6_wrap_detach_all(void *ctx) {
    s6_fs_wrap_t *w = (s6_fs_wrap_t *)ctx;
    w->orig.detach_all(w->orig.ctx);
}

static ikb_err_t s6_wrap_reattach_all(void *ctx) {
    s6_fs_wrap_t *w = (s6_fs_wrap_t *)ctx;
    w->reattach_calls++;
    if (w->fail_reattach) {
        return IKB_ERR_IO;
    }
    return w->orig.reattach_all(w->orig.ctx);
}

static ikb_err_t s6_wrap_atomic_write(void *ctx, const char *path,
                                      const void *data, size_t len) {
    s6_fs_wrap_t *w = (s6_fs_wrap_t *)ctx;
    return w->orig.atomic_write(w->orig.ctx, path, data, len);
}

static ikb_err_t s6_wrap_recover_dir(void *ctx, const char *dir_path) {
    s6_fs_wrap_t *w = (s6_fs_wrap_t *)ctx;
    return w->orig.recover_dir(w->orig.ctx, dir_path);
}

static ikb_err_t s6_wrap_list_dir(void *ctx, const char *dir_path,
                                  ibr_fs_dir_cb cb, void *cb_ctx) {
    s6_fs_wrap_t *w = (s6_fs_wrap_t *)ctx;
    return w->orig.list_dir(w->orig.ctx, dir_path, cb, cb_ctx);
}

static bool s6_wrap_is_subpath(void *ctx, const char *candidate_path,
                               const char *root_dir) {
    s6_fs_wrap_t *w = (s6_fs_wrap_t *)ctx;
    return w->orig.is_subpath(w->orig.ctx, candidate_path, root_dir);
}

static void s6_install_fs_wrap(ibr_pal_t *pal, s6_fs_wrap_t *wrap) {
    memset(wrap, 0, sizeof(*wrap));
    wrap->orig             = pal->fs;
    pal->fs.open_read      = s6_wrap_open_read;
    pal->fs.close_io       = s6_wrap_close_io;
    pal->fs.detach_all     = s6_wrap_detach_all;
    pal->fs.reattach_all   = s6_wrap_reattach_all;
    pal->fs.atomic_write   = s6_wrap_atomic_write;
    pal->fs.recover_dir    = s6_wrap_recover_dir;
    pal->fs.list_dir       = s6_wrap_list_dir;
    pal->fs.is_subpath     = s6_wrap_is_subpath;
    pal->fs.ctx            = wrap;
}

enum {
    S6_EV_CLOSE_CHAPTER = 1,
    S6_EV_ON_CLOSE_DOC  = 2,
    S6_EV_SHUTDOWN      = 3
};

typedef struct {
    uint64_t doc_gen;
    uint32_t suspend_epoch;
    uint32_t chapter_uid;
    bool     use_offset;
    uint32_t text_offset;
} s6_pending_notif_t;

typedef struct s6_prov_ctx_s s6_prov_ctx_t;

typedef struct {
    s6_prov_ctx_t *prov;
    uint64_t       captured_gen;
    uint32_t       captured_epoch;
    uint32_t       chapter_index;
    uint32_t       chapter_uid;
} s6_io_job_t;

struct s6_prov_ctx_s {
    ibr_host_t          host;
    ibr_shell_t        *shell_ref;
    uint32_t            uids[3];
    char                paths[3][640];
    bool                ch_ready[3];
    bool                ch_fail_open[3];
    char                publish_text_102[128];
    bool                in_reader;
    uint32_t            init_uid;
    uint32_t            init_offset;
    uint64_t            prov_token;
    uint64_t            opened_gen;

    /* Optional registered book metadata handle to verify detach/reattach */
    char                meta_path[640];
    ikb_io_t            meta_io;
    bool                meta_io_open;

    /* Counters & state */
    uint32_t            open_chapter_calls;
    uint32_t            close_chapter_calls;
    uint32_t            live_chapter_handles;
    uint32_t            missing_events;
    uint32_t            waiting_missing_uid;
    uint32_t            download_count;
    uint32_t            pos_changed_calls;
    rd_position_t       last_pos;
    uint32_t            last_page_idx;
    uint32_t            last_page_cnt;
    uint32_t            suspend_calls;
    uint32_t            resume_calls;
    uint32_t            suspend_epoch;

    /* Behavior switches */
    bool                auto_queue_io_on_missing;
    bool                io_job_publishes_only;
    bool                resume_checks_placeholder;
    bool                resume_use_ready_at;
    uint32_t            resume_ready_at_offset;

    /* Pending completion queue for poll/suspend tests */
    pthread_mutex_t     q_lock;
    s6_pending_notif_t  pending[8];
    uint32_t            pending_count;
    uint32_t            pre_sleep_dropped;
    s6_io_job_t         jobs[8];
    uint32_t            job_count;

    /* Teardown ordering verification (Case 5) */
    bool                track_teardown;
    bool                emit_stale_in_close_chapter;
    uint64_t            stale_gen_to_emit;
    int                 teardown_ev[16];
    uint64_t            teardown_gen[16];
    uint32_t            teardown_len;
    bool                on_close_saw_zero_handles;
    bool                on_close_saw_null_session;
    bool                bg_io_done;
    bool                shutdown_saw_bg_io_done;
};

static s6_prov_ctx_t *g_s6_prov = NULL;

static uint32_t s6_src_count(void *ctx) {
    (void)ctx;
    return 3u;
}

static ikb_err_t s6_src_meta(void *ctx, uint32_t idx, rd_chapter_meta_t *out) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)ctx;
    if (idx >= 3u || out == NULL) {
        return IKB_ERR_NOT_FOUND;
    }
    memset(out, 0, sizeof(*out));
    out->chapter_uid   = p->uids[idx];
    out->text_raw_size = 4096u;
    out->missing       = !p->ch_ready[idx];
    return IKB_OK;
}

static ikb_err_t s6_src_open(void *ctx, uint32_t idx, ikc_reader_t *out_ch) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)ctx;
    p->open_chapter_calls++;
    if (idx >= 3u) {
        return IKB_ERR_NOT_FOUND;
    }
    if (p->ch_fail_open[idx]) {
        return IKB_ERR_IO;
    }
    if (!p->ch_ready[idx]) {
        return IKB_ERR_NOT_FOUND;
    }
    ikb_io_t io;
    ikb_err_t err = p->host.pal->fs.open_read(p->host.pal->fs.ctx, p->paths[idx], &io);
    if (err != IKB_OK) {
        return err;
    }
    err = ikc_open(out_ch, &io, NULL);
    if (err != IKB_OK) {
        p->host.pal->fs.close_io(p->host.pal->fs.ctx, &io);
        return err;
    }
    p->live_chapter_handles++;
    return IKB_OK;
}

static void s6_src_close(void *ctx, uint32_t idx, ikc_reader_t *ch) {
    (void)idx;
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)ctx;
    p->close_chapter_calls++;
    if (p->track_teardown && p->teardown_len < 16u) {
        p->teardown_ev[p->teardown_len]  = S6_EV_CLOSE_CHAPTER;
        p->teardown_gen[p->teardown_len] = p->host.active_doc_generation(p->host.host_ctx);
        p->teardown_len++;
    }
    if (p->emit_stale_in_close_chapter) {
        p->emit_stale_in_close_chapter = false;
        (void)p->host.notify_chapter_ready(p->host.host_ctx, p->stale_gen_to_emit, 102u);
    }
    if (ch != NULL && ch->io.ctx != NULL) {
        p->host.pal->fs.close_io(p->host.pal->fs.ctx, &ch->io);
        if (p->live_chapter_handles > 0u) {
            p->live_chapter_handles--;
        }
    }
}

static void s6_io_worker_job(void *raw) {
    s6_io_job_t *j = (s6_io_job_t *)raw;
    s6_prov_ctx_t *p = j->prov;
    if (p->io_job_publishes_only) {
        if (j->chapter_index == 1u && p->publish_text_102[0] != '\0') {
            (void)write_test_ikc_file(p->paths[1], p->uids[1], p->publish_text_102, 160u);
        }
        p->ch_ready[j->chapter_index] = true;
        pthread_mutex_lock(&p->q_lock);
        if (p->pending_count < 8u) {
            s6_pending_notif_t *n = &p->pending[p->pending_count++];
            n->doc_gen       = j->captured_gen;
            n->suspend_epoch = j->captured_epoch;
            n->chapter_uid   = j->chapter_uid;
            n->use_offset    = false;
            n->text_offset   = 0u;
        }
        pthread_mutex_unlock(&p->q_lock);
        if (p->host.pal != NULL && p->host.pal->input.wake_ui != NULL) {
            p->host.pal->input.wake_ui(p->host.pal->input.ctx);
        }
        return;
    }

    p->ch_ready[j->chapter_index] = true;
    (void)p->host.notify_chapter_ready(p->host.host_ctx, j->captured_gen, j->chapter_uid);
}

static void s6_on_doc_opened(void *doc_ctx, uint64_t doc_gen) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)doc_ctx;
    p->opened_gen = doc_gen;
}

static void s6_on_position_changed(void *doc_ctx, uint32_t ch_idx, rd_position_t pos,
                                   uint32_t page_idx, uint32_t page_cnt, uint32_t delta_sec) {
    (void)ch_idx;
    (void)delta_sec;
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)doc_ctx;
    p->pos_changed_calls++;
    p->last_pos      = pos;
    p->last_page_idx = page_idx;
    p->last_page_cnt = page_cnt;
    if (p->waiting_missing_uid == pos.chapter_uid) {
        p->waiting_missing_uid = 0u;
    }
}

static void s6_on_missing_chapter(void *doc_ctx, uint32_t ch_idx, uint32_t ch_uid) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)doc_ctx;
    p->missing_events++;
    p->waiting_missing_uid = ch_uid;
    if (p->auto_queue_io_on_missing && p->job_count < 8u) {
        p->download_count++;
        s6_io_job_t *j = &p->jobs[p->job_count++];
        j->prov           = p;
        j->captured_gen   = p->opened_gen;
        j->captured_epoch = p->suspend_epoch;
        j->chapter_index  = ch_idx;
        j->chapter_uid    = ch_uid;
        (void)p->host.pal->task.submit_io(p->host.pal->task.ctx, s6_io_worker_job, j);
    }
}

static void s6_on_close_doc(void *doc_ctx) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)doc_ctx;
    p->on_close_saw_zero_handles = (p->live_chapter_handles == 0u);
    p->on_close_saw_null_session = (p->shell_ref != NULL
                                    && ibr_shell_reader_session(p->shell_ref) == NULL);
    if (p->track_teardown && p->teardown_len < 16u) {
        p->teardown_ev[p->teardown_len]  = S6_EV_ON_CLOSE_DOC;
        p->teardown_gen[p->teardown_len] = p->host.active_doc_generation(p->host.host_ctx);
        p->teardown_len++;
    }
    p->in_reader           = false;
    p->waiting_missing_uid = 0u;
}

static const ibr_doc_hooks_t k_s6_hooks = {
    s6_on_doc_opened,
    s6_on_position_changed,
    s6_on_missing_chapter,
    NULL,
    NULL,
    s6_on_close_doc
};

static ikb_err_t s6_prov_init(void **out_ctx, const ibr_host_t *host) {
    s6_prov_ctx_t *p = g_s6_prov;
    p->host = *host;
    pthread_mutex_init(&p->q_lock, NULL);
    if (p->meta_path[0] != '\0') {
        ikb_err_t err = host->pal->fs.open_read(host->pal->fs.ctx, p->meta_path, &p->meta_io);
        if (err != IKB_OK) {
            pthread_mutex_destroy(&p->q_lock);
            return err;
        }
        p->meta_io_open = true;
    }
    *out_ctx = p;
    return IKB_OK;
}

static void s6_prov_suspend(void *raw) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)raw;
    p->suspend_calls++;
    pthread_mutex_lock(&p->q_lock);
    p->suspend_epoch++;
    p->pending_count = 0u; /* Drop queued pre-sleep notifications on suspend */
    pthread_mutex_unlock(&p->q_lock);
}

static void s6_prov_resume(void *raw) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)raw;
    p->resume_calls++;
    if (p->resume_checks_placeholder && p->waiting_missing_uid == 102u) {
        uint64_t live_gen = p->host.active_doc_generation(p->host.host_ctx);
        if (live_gen != 0ull && live_gen == p->opened_gen && file_exists(p->paths[1])) {
            p->ch_ready[1] = true;
            if (p->resume_use_ready_at && p->host.notify_chapter_ready_at != NULL) {
                (void)p->host.notify_chapter_ready_at(p->host.host_ctx, live_gen, 102u,
                                                      p->resume_ready_at_offset);
            } else {
                (void)p->host.notify_chapter_ready(p->host.host_ctx, live_gen, 102u);
            }
        }
    }
}

static void s6_prov_shutdown(void *raw) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)raw;
    pthread_mutex_lock(&p->q_lock);
    p->shutdown_saw_bg_io_done = p->bg_io_done;
    pthread_mutex_unlock(&p->q_lock);
    if (p->track_teardown && p->teardown_len < 16u) {
        p->teardown_ev[p->teardown_len]  = S6_EV_SHUTDOWN;
        p->teardown_gen[p->teardown_len] = p->host.active_doc_generation(p->host.host_ctx);
        p->teardown_len++;
    }
    if (p->meta_io_open) {
        p->host.pal->fs.close_io(p->host.pal->fs.ctx, &p->meta_io);
        p->meta_io_open = false;
    }
    pthread_mutex_destroy(&p->q_lock);
}

static ikb_err_t s6_prov_describe(void *raw, ibr_view_desc_t *out) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)raw;
    memset(out, 0, sizeof(*out));
    if (!p->in_reader) {
        out->kind         = IBR_VIEW_LIST;
        out->list.heading = "S6Regression";
        return IKB_OK;
    }
    out->kind                           = IBR_VIEW_READER;
    out->reader.source.chapter_count    = s6_src_count;
    out->reader.source.chapter_meta     = s6_src_meta;
    out->reader.source.open_chapter     = s6_src_open;
    out->reader.source.close_chapter    = s6_src_close;
    out->reader.source.ctx              = p;
    out->reader.initial_pos.chapter_uid = p->init_uid;
    out->reader.initial_pos.text_offset = p->init_offset;
    out->reader.book_title              = "S6Book";
    out->reader.hooks                   = &k_s6_hooks;
    out->reader.doc_ctx                 = p;
    out->reader.doc_generation          = p->prov_token;
    return IKB_OK;
}

static bool s6_prov_back(void *raw) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)raw;
    if (p->in_reader) {
        p->in_reader = false;
        return true;
    }
    return false;
}

static void s6_prov_poll(void *raw) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)raw;
    s6_pending_notif_t local[8];
    uint32_t cnt = 0u;
    uint32_t cur_epoch = 0u;

    pthread_mutex_lock(&p->q_lock);
    cur_epoch = p->suspend_epoch;
    cnt = p->pending_count;
    for (uint32_t i = 0u; i < cnt; i++) {
        local[i] = p->pending[i];
    }
    p->pending_count = 0u;
    pthread_mutex_unlock(&p->q_lock);

    for (uint32_t i = 0u; i < cnt; i++) {
        if (local[i].suspend_epoch != cur_epoch) {
            p->pre_sleep_dropped++;
            continue;
        }
        if (local[i].use_offset && p->host.notify_chapter_ready_at != NULL) {
            (void)p->host.notify_chapter_ready_at(p->host.host_ctx, local[i].doc_gen,
                                                  local[i].chapter_uid, local[i].text_offset);
        } else {
            (void)p->host.notify_chapter_ready(p->host.host_ctx, local[i].doc_gen,
                                               local[i].chapter_uid);
        }
    }
}

static const ibr_provider_t k_s6_provider = {
    "s6_mock", "S6MockProvider", IBR_PROVIDER_API_V2,
    s6_prov_init, s6_prov_suspend, s6_prov_resume, s6_prov_shutdown,
    s6_prov_describe, NULL, NULL, s6_prov_back, s6_prov_poll,
    (uint32_t)sizeof(ibr_provider_t), NULL
};

static bool s6_prepare_chapters(const char *tdir, s6_prov_ctx_t *p,
                                const char *txt101, const char *txt102,
                                const char *txt103, bool create_102_file) {
    p->uids[0] = 101u;
    p->uids[1] = 102u;
    p->uids[2] = 103u;
    snprintf(p->paths[0], sizeof(p->paths[0]), "%s/ch101.ikc", tdir);
    snprintf(p->paths[1], sizeof(p->paths[1]), "%s/ch102.ikc", tdir);
    snprintf(p->paths[2], sizeof(p->paths[2]), "%s/ch103.ikc", tdir);
    if (!write_test_ikc_file(p->paths[0], 101u, txt101, 40u)) {
        return false;
    }
    if (create_102_file && !write_test_ikc_file(p->paths[1], 102u, txt102, 160u)) {
        return false;
    }
    if (!write_test_ikc_file(p->paths[2], 103u, txt103, 160u)) {
        return false;
    }
    return true;
}

/* §6 Case 1 (P1): Same-instance navigation away from missing 102 -> 103, then late 102 ready */
static void run_s6_case1_profile(ibr_hw_profile_t prof) {
    char tdir[512];
    make_temp_dir((prof == IBR_PROFILE_S31) ? "s6c1_s31" : "s6c1_s3", tdir, sizeof(tdir));

    s6_prov_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    CHECK(s6_prepare_chapters(tdir, &pctx,
                              "Chapter 101 intro cached content line.",
                              "Chapter 102 freshly downloaded payload for Case 1 verification.",
                              "Chapter 103 already cached multi-page text content line here.",
                              true));
    pctx.ch_ready[0]              = true;
    pctx.ch_ready[1]              = false; /* 102 starts missing */
    pctx.ch_ready[2]              = true;  /* 103 cached */
    pctx.auto_queue_io_on_missing = true;
    g_s6_prov                     = &pctx;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, prof);
    pcfg.manual_io_mode = true;

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    pctx.shell_ref = shell;
    CHECK(ibr_shell_add_provider(shell, &k_s6_provider, NULL) == IKB_OK);

    /* Open book at missing chapter 102 with non-zero anchor */
    pctx.in_reader   = true;
    pctx.init_uid    = 102u;
    pctx.init_offset = 1800u;
    pctx.prov_token  = 1ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);

    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.chapter_uid == 102u && sess->cur.missing);
    CHECK(sess->anchor_offset == 1800u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);
    uint64_t orig_gen = st.active_doc_generation;
    uint64_t orig_docs_opened = st.total_docs_opened;
    CHECK(orig_gen == 1ull);
    s6_log_state("Case1", prof, "open_missing_102", shell);

    /* Turn away from placeholder 102 to cached 103, then advance 1 page inside 103 */
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    CHECK(sess->cur_page == 1u && sess->anchor_offset > 0u);
    CHECK(sess->prev_cache.valid && sess->prev_cache.chapter_uid == 102u
          && sess->prev_cache.missing);
    uint32_t anchor_103 = sess->anchor_offset;
    uint32_t page_103   = sess->cur_page;

    ibr_shell_get_stats(shell, &st);
    uint32_t reloads_before = st.chapter_reloads_ok;
    rd_fb_t fb_103;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_103, NULL, NULL));
    size_t fb_bytes = (size_t)fb_103.stride * (size_t)fb_103.height;
    uint64_t hash_103 = fnv1a_bytes(fb_103.pixels, fb_bytes);
    s6_log_state("Case1", prof, "on_cached_103", shell);

    /* Deliver BOTH notify_chapter_ready(gen, 102) AND notify_chapter_ready_at(gen, 102, 500) */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(pctx.host.notify_chapter_ready_at != NULL);
    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, orig_gen, 102u, 500u)
          == IKB_ERR_ABORTED);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.active_doc_generation == orig_gen);
    CHECK(st.total_docs_opened == orig_docs_opened);
    CHECK(st.chapter_reloads_ok == reloads_before);
    CHECK(st.stale_notifications_dropped == 0u);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    CHECK(sess->cur_page == page_103 && sess->anchor_offset == anchor_103);
    CHECK(!sess->prev_cache.valid); /* Stale placeholder cache slot dropped */

    rd_fb_t fb_after;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_after, NULL, NULL));
    CHECK(fnv1a_bytes(fb_after.pixels, fb_bytes) == hash_103);
    s6_log_state("Case1", prof, "after_late_102_notifs", shell);

    /* Turn back (PREV -> 103 page 0, PREV -> fresh 102 content!) */
    ev.key = IBR_KEY_PREV;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.active_doc_generation == orig_gen);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(memcmp(sess->cur.view.text, "Chapter 102 freshly", 19u) == 0);
    s6_log_state("Case1", prof, "returned_to_102", shell);

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_blocks == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_registered_io_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    g_s6_prov = NULL;
    rm_rf(tdir);
}

/* §6 Case 2 (P1): Waiting on 102: stale old-gen vs live-gen & failed reload preservation */
static void run_s6_case2_profile(ibr_hw_profile_t prof) {
    char tdir[512];
    make_temp_dir((prof == IBR_PROFILE_S31) ? "s6c2_s31" : "s6c2_s3", tdir, sizeof(tdir));

    s6_prov_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    CHECK(s6_prepare_chapters(tdir, &pctx,
                              "Chapter 101 cached intro text.",
                              "Chapter 102 V1 body line for exact anchor verification test.",
                              "Chapter 103 cached next chapter text.",
                              true));
    pctx.ch_ready[0]              = true;
    pctx.ch_ready[1]              = false;
    pctx.ch_ready[2]              = true;
    pctx.auto_queue_io_on_missing = false;
    g_s6_prov                     = &pctx;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, prof);
    pcfg.manual_io_mode = true;

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    pctx.shell_ref = shell;
    CHECK(ibr_shell_add_provider(shell, &k_s6_provider, NULL) == IKB_OK);

    /* Open once (gen=1) and close so next open gets gen=2 (making gen-1 == 1 non-zero!) */
    pctx.in_reader   = true;
    pctx.init_uid    = 101u;
    pctx.init_offset = 0u;
    pctx.prov_token  = 1ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);

    /* Reopen parked on missing 102 with non-zero initial_pos anchor = 2400 */
    pctx.in_reader   = true;
    pctx.init_uid    = 102u;
    pctx.init_offset = 2400u;
    pctx.prov_token  = 2ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);

    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    uint64_t live_gen = st.active_doc_generation;
    CHECK(live_gen == 2ull);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(sess->anchor_offset == 2400u);

    rd_fb_t fb_ph;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_ph, NULL, NULL));
    size_t fb_bytes = (size_t)fb_ph.stride * (size_t)fb_ph.height;
    uint64_t hash_ph = fnv1a_bytes(fb_ph.pixels, fb_bytes);
    s6_log_state("Case2", prof, "parked_missing_102", shell);

    /* Mark 102 ready on disk, deliver stale (gen - 1) notifications -> MUST be dropped! */
    pctx.ch_ready[1] = true;
    CHECK(pctx.host.notify_chapter_ready(pctx.host.host_ctx, live_gen - 1ull, 102u)
          == IKB_ERR_ABORTED);
    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, live_gen - 1ull, 102u, 600u)
          == IKB_ERR_ABORTED);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.stale_notifications_dropped == 2u);
    CHECK(st.chapter_reloads_ok == 0u);
    CHECK(sess != NULL && sess->cur.missing && sess->anchor_offset == 2400u);
    rd_fb_t fb_chk;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_chk, NULL, NULL));
    CHECK(fnv1a_bytes(fb_chk.pixels, fb_bytes) == hash_ph);
    s6_log_state("Case2", prof, "after_stale_gen_minus_1", shell);

    /* Deliver live gen notification -> reloads 102 onto exact page containing anchor 2400 */
    CHECK(pctx.host.notify_chapter_ready(pctx.host.host_ctx, live_gen, 102u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_ok == 1u);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(pinfo.page_index > 0u);
    CHECK(2400u >= pinfo.text_offset && 2400u < pinfo.text_end_offset);
    CHECK(memcmp(sess->cur.view.text, "Chapter 102 V1", 14u) == 0);
    uint32_t anchor_v1 = sess->anchor_offset;
    uint32_t page_v1   = sess->cur_page;
    CHECK(anchor_v1 > 0u);
    s6_log_state("Case2", prof, "reloaded_v1_at_2400", shell);

    /* Inject failing reload: test BOTH notify_chapter_ready_at (restores prev_anchor!)
     * AND notify_chapter_updated -> preserves readable V1 page & anchor intact! */
    CHECK(write_test_ikc_file(pctx.paths[1], 102u,
                              "Chapter 102 V2 updated body line for reload fault recovery.", 160u));
    pctx.ch_fail_open[1] = true;

    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, live_gen, 102u, 5200u)
          == IKB_ERR_IO);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_failed == 1u && st.last_reload_err == IKB_ERR_IO);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(sess->anchor_offset == anchor_v1 && sess->cur_page == page_v1);
    CHECK(memcmp(sess->cur.view.text, "Chapter 102 V1", 14u) == 0);

    CHECK(pctx.host.notify_chapter_updated(pctx.host.host_ctx, live_gen, 102u)
          == IKB_ERR_IO);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_failed == 2u && st.last_reload_err == IKB_ERR_IO);
    CHECK(sess != NULL && !sess->cur.missing);
    CHECK(sess->anchor_offset == anchor_v1 && sess->cur_page == page_v1);
    CHECK(memcmp(sess->cur.view.text, "Chapter 102 V1", 14u) == 0);
    s6_log_state("Case2", prof, "after_injected_reload_fail", shell);

    /* Clear fault & retry -> succeeds cleanly, preserves anchor_v1, loads V2 text */
    pctx.ch_fail_open[1] = false;
    CHECK(pctx.host.notify_chapter_updated(pctx.host.host_ctx, live_gen, 102u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_ok == 2u && st.last_reload_err == IKB_OK);
    CHECK(sess != NULL && !sess->cur.missing && sess->anchor_offset == anchor_v1);
    CHECK(memcmp(sess->cur.view.text, "Chapter 102 V2", 14u) == 0);
    s6_log_state("Case2", prof, "after_retry_v2_ok", shell);

    /* Reopen parked on missing 102 with initial offset 0, then reload via notify_chapter_ready_at(gen, 102, 3600) */
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);
    pctx.ch_ready[1] = false;
    pctx.in_reader   = true;
    pctx.init_uid    = 102u;
    pctx.init_offset = 0u;
    pctx.prov_token  = 3ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    uint64_t gen3 = st.active_doc_generation;
    CHECK(gen3 == 3ull);
    CHECK(ibr_shell_reader_session(shell)->cur.missing);

    pctx.ch_ready[1] = true;
    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, gen3, 102u, 3600u) == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_ok == 3u && sess != NULL && !sess->cur.missing);
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(pinfo.page_index > 0u);
    CHECK(3600u >= pinfo.text_offset && 3600u < pinfo.text_end_offset);
    s6_log_state("Case2", prof, "reloaded_via_ready_at_3600", shell);

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_blocks == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    g_s6_prov = NULL;
    rm_rf(tdir);
}

/* §6 Case 3 (P1): Paused/blocked background I/O MUST NOT block cached page turns */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  started_cv;
    pthread_cond_t  release_cv;
    bool            started;
    bool            release;
    bool            finished;
} s6_io_gate_t;

static void s6_blocked_io_worker(void *raw) {
    s6_io_gate_t *g = (s6_io_gate_t *)raw;
    pthread_mutex_lock(&g->mu);
    g->started = true;
    pthread_cond_broadcast(&g->started_cv);
    while (!g->release) {
        pthread_cond_wait(&g->release_cv, &g->mu);
    }
    g->finished = true;
    pthread_mutex_unlock(&g->mu);
}

static void run_s6_case3_profile(ibr_hw_profile_t prof) {
    char tdir[512];
    make_temp_dir((prof == IBR_PROFILE_S31) ? "s6c3_s31" : "s6c3_s3", tdir, sizeof(tdir));

    s6_prov_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    CHECK(s6_prepare_chapters(tdir, &pctx,
                              "Chapter 101 cached intro text.",
                              "Chapter 102 cached middle text.",
                              "Chapter 103 multi-page cached text for non-blocking turn test.",
                              true));
    pctx.ch_ready[0] = true;
    pctx.ch_ready[1] = true;
    pctx.ch_ready[2] = true;
    g_s6_prov        = &pctx;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, prof);
    pcfg.manual_io_mode = false; /* Real IO worker thread active */

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    pctx.shell_ref = shell;
    CHECK(ibr_shell_add_provider(shell, &k_s6_provider, NULL) == IKB_OK);

    pctx.in_reader   = true;
    pctx.init_uid    = 103u;
    pctx.init_offset = 0u;
    pctx.prov_token  = 1ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);

    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    CHECK(sess->cur.layout.page_count >= 3u);

    uint32_t present_before = 0u;
    rd_fb_t fb0;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb0, NULL, &present_before));
    size_t fb_bytes = (size_t)fb0.stride * (size_t)fb0.height;
    uint64_t hash_p0 = fnv1a_bytes(fb0.pixels, fb_bytes);
    uint32_t pos_cb_before = pctx.pos_changed_calls;

    /* Submit blocking IO job and wait until IO worker thread is actively blocked */
    s6_io_gate_t gate;
    memset(&gate, 0, sizeof(gate));
    pthread_mutex_init(&gate.mu, NULL);
    pthread_cond_init(&gate.started_cv, NULL);
    pthread_cond_init(&gate.release_cv, NULL);

    CHECK(pal.task.submit_io(pal.task.ctx, s6_blocked_io_worker, &gate) == IKB_OK);
    pthread_mutex_lock(&gate.mu);
    while (!gate.started) {
        pthread_cond_wait(&gate.started_cv, &gate.mu);
    }
    bool io_still_blocked = !gate.finished;
    pthread_mutex_unlock(&gate.mu);
    CHECK(io_still_blocked);

    /* Confirm wait_prerender NEVER waits on the blocked IO worker queue! */
    pal.task.wait_prerender(pal.task.ctx);

    /* Turn 2 cached pages while IO job remains actively blocked! */
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    pal.task.wait_prerender(pal.task.ctx);
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    /* Assert page turns, present(), and on_position_changed finished BEFORE releasing IO! */
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.chapter_uid == 103u && sess->cur_page == 2u);
    CHECK(sess->anchor_offset > 0u);

    uint32_t present_after = 0u;
    rd_fb_t fb2;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb2, NULL, &present_after));
    CHECK(present_after >= present_before + 2u);
    CHECK(fnv1a_bytes(fb2.pixels, fb_bytes) != hash_p0);
    CHECK(pctx.pos_changed_calls >= pos_cb_before + 2u);
    CHECK(pctx.last_pos.chapter_uid == 103u && pctx.last_pos.text_offset == sess->anchor_offset);
    CHECK(pctx.last_page_idx == 2u);

    pthread_mutex_lock(&gate.mu);
    bool still_blocked_after_turns = (gate.started && !gate.finished);
    pthread_mutex_unlock(&gate.mu);
    CHECK(still_blocked_after_turns);
    s6_log_state("Case3", prof, "turned_while_io_blocked", shell);

    /* Release blocked IO job and verify clean drain */
    pthread_mutex_lock(&gate.mu);
    gate.release = true;
    pthread_cond_broadcast(&gate.release_cv);
    pthread_mutex_unlock(&gate.mu);

    pal.task.wait_idle(pal.task.ctx);
    pthread_mutex_lock(&gate.mu);
    bool io_finished = gate.finished;
    pthread_mutex_unlock(&gate.mu);
    CHECK(io_finished);

    pthread_cond_destroy(&gate.started_cv);
    pthread_cond_destroy(&gate.release_cv);
    pthread_mutex_destroy(&gate.mu);

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_blocks == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    g_s6_prov = NULL;
    rm_rf(tdir);
}

/* §6 Case 4 (P2): Chapter published on disk, suspend BEFORE UI polls + failed remount guard */
static void run_s6_case4_profile(ibr_hw_profile_t prof) {
    char tdir[512];
    make_temp_dir((prof == IBR_PROFILE_S31) ? "s6c4_s31" : "s6c4_s3", tdir, sizeof(tdir));

    s6_prov_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    CHECK(s6_prepare_chapters(tdir, &pctx,
                              "Chapter 101 cached intro text.",
                              "",
                              "Chapter 103 cached next text.",
                              false)); /* ch102.ikc does NOT exist yet on disk */
    snprintf(pctx.meta_path, sizeof(pctx.meta_path), "%s/ch101.ikc", tdir);
    snprintf(pctx.publish_text_102, sizeof(pctx.publish_text_102),
             "Chapter 102 published on disk before suspend for resume check.");
    pctx.ch_ready[0]               = true;
    pctx.ch_ready[1]               = false;
    pctx.ch_ready[2]               = true;
    pctx.auto_queue_io_on_missing  = true;
    pctx.io_job_publishes_only     = true;
    pctx.resume_checks_placeholder = true;
    pctx.resume_use_ready_at       = true;
    pctx.resume_ready_at_offset    = 1600u;
    g_s6_prov                      = &pctx;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, prof);
    pcfg.manual_io_mode = true;

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    s6_fs_wrap_t fs_wrap;
    s6_install_fs_wrap(&pal, &fs_wrap);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    pctx.shell_ref = shell;
    CHECK(ibr_shell_add_provider(shell, &k_s6_provider, NULL) == IKB_OK);

    /* Open once (gen=1) and close so Case 4 session has gen=2 (gen-1 == 1 is valid non-zero stale gen) */
    pctx.in_reader   = true;
    pctx.init_uid    = 101u;
    pctx.init_offset = 0u;
    pctx.prov_token  = 1ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    ibr_event_t ev_back = { IBR_EVT_KEY, IBR_KEY_BACK, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev_back, NULL) == IKB_OK);

    /* Open parked on placeholder 102 (anchor=1600), with open meta_io handle */
    pctx.in_reader   = true;
    pctx.init_uid    = 102u;
    pctx.init_offset = 1600u;
    pctx.prov_token  = 2ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) >= 1u);

    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    uint64_t live_gen = st.active_doc_generation;
    CHECK(live_gen == 2ull);
    CHECK(pctx.download_count == 1u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 1u);

    rd_fb_t fb_ph;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_ph, NULL, NULL));
    size_t fb_bytes = (size_t)fb_ph.stride * (size_t)fb_ph.height;
    uint64_t hash_ph = fnv1a_bytes(fb_ph.pixels, fb_bytes);

    /* Step background IO job: publishes ch102.ikc on disk & queues notification,
     * THEN suspend BEFORE UI polls! */
    CHECK(ibr_pal_posix_step_io(pal_p));
    CHECK(file_exists(pctx.paths[1]));
    CHECK(pctx.pending_count == 1u);
    CHECK(ibr_shell_reader_session(shell)->cur.missing);
    s6_log_state("Case4", prof, "published_before_suspend", shell);

    ibr_shell_suspend(shell);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.suspended);
    CHECK(pctx.suspend_calls == 1u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    /* Inject failing reattach_all -> MUST return IKB_ERR_IO, stay suspended,
     * NOT call provider->resume(), and perform ZERO storage reads! */
    fs_wrap.fail_reattach = true;
    uint32_t open_read_before = fs_wrap.open_read_calls;
    uint32_t src_open_before  = pctx.open_chapter_calls;
    uint32_t present_before   = 0u;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, NULL, NULL, &present_before));

    CHECK(ibr_shell_resume(shell) == IKB_ERR_IO);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.suspended);
    CHECK(pctx.resume_calls == 0u);
    CHECK(fs_wrap.open_read_calls == open_read_before);
    CHECK(pctx.open_chapter_calls == src_open_before);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    uint32_t present_after_fail = 0u;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, NULL, NULL, &present_after_fail));
    CHECK(present_after_fail == present_before);

    /* Even a stray notification while still suspended MUST drop with zero storage reads */
    CHECK(pctx.host.notify_chapter_ready(pctx.host.host_ctx, live_gen, 102u)
          == IKB_ERR_ABORTED);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.stale_notifications_dropped == 1u);
    CHECK(fs_wrap.open_read_calls == open_read_before);
    CHECK(pctx.open_chapter_calls == src_open_before);
    s6_log_state("Case4", prof, "after_failed_remount", shell);

    /* Allow reattach_all to succeed -> provider->resume() re-checks placeholder 102,
     * emits live notification, and 102 renders real content with NO manual turn or re-download! */
    fs_wrap.fail_reattach = false;
    uint32_t downloads_before_wake = pctx.download_count;
    CHECK(ibr_shell_resume(shell) == IKB_OK);

    ibr_shell_get_stats(shell, &st);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(!st.suspended);
    CHECK(pctx.resume_calls == 1u);
    CHECK(pctx.download_count == downloads_before_wake); /* NO re-download! */
    CHECK(ibr_pal_posix_open_file_count(pal_p) >= 1u);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    CHECK(st.chapter_reloads_ok == 1u);
    CHECK(memcmp(sess->cur.view.text, "Chapter 102 published", 21u) == 0);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(1600u >= pinfo.text_offset && 1600u < pinfo.text_end_offset);

    rd_fb_t fb_wake;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_wake, NULL, NULL));
    uint64_t hash_wake = fnv1a_bytes(fb_wake.pixels, fb_bytes);
    CHECK(hash_wake != hash_ph);
    s6_log_state("Case4", prof, "resumed_102_rendered", shell);

    /* Inject late pre-sleep stale notifications after wake -> MUST be ignored! */
    uint32_t reloads_after_wake = st.chapter_reloads_ok;
    uint32_t stale_before_late  = st.stale_notifications_dropped;

    /* (a) Pre-sleep provider queue item with old suspend_epoch == 0 */
    pthread_mutex_lock(&pctx.q_lock);
    pctx.pending[0].doc_gen       = live_gen;
    pctx.pending[0].suspend_epoch = 0u; /* pre-sleep epoch! */
    pctx.pending[0].chapter_uid   = 102u;
    pctx.pending[0].use_offset    = true;
    pctx.pending[0].text_offset   = 0u;
    pctx.pending_count            = 1u;
    pthread_mutex_unlock(&pctx.q_lock);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(pctx.pre_sleep_dropped == 1u);

    /* (b) Pre-sleep stale doc_generation host notification */
    CHECK(pctx.host.notify_chapter_ready(pctx.host.host_ctx, live_gen - 1ull, 102u)
          == IKB_ERR_ABORTED);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);

    ibr_shell_get_stats(shell, &st);
    CHECK(st.chapter_reloads_ok == reloads_after_wake);
    CHECK(st.stale_notifications_dropped == stale_before_late + 1u);
    rd_fb_t fb_post;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_post, NULL, NULL));
    CHECK(fnv1a_bytes(fb_post.pixels, fb_bytes) == hash_wake);
    s6_log_state("Case4", prof, "after_late_presleep_notif", shell);

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_blocks == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_registered_io_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    g_s6_prov = NULL;
    rm_rf(tdir);
}

/* §6 Case 5 (P2): Close doc & dynamic plugin unload ordering */
static void s6_short_bg_io_job(void *raw) {
    s6_prov_ctx_t *p = (s6_prov_ctx_t *)raw;
    struct timespec ts = { 0, 5 * 1000 * 1000 }; /* 5 ms */
    (void)nanosleep(&ts, NULL);
    pthread_mutex_lock(&p->q_lock);
    p->bg_io_done = true;
    pthread_mutex_unlock(&p->q_lock);
}

static void run_s6_case5_profile(ibr_hw_profile_t prof) {
    char tdir[512];
    make_temp_dir((prof == IBR_PROFILE_S31) ? "s6c5_s31" : "s6c5_s3", tdir, sizeof(tdir));

    /* Part 5A: Instrumented close-doc & active-reader remove_provider teardown ordering */
    s6_prov_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    CHECK(s6_prepare_chapters(tdir, &pctx,
                              "Chapter 101 short text.",
                              "Chapter 102 teardown verification chapter text.",
                              "Chapter 103 trailing text.",
                              true));
    pctx.ch_ready[0]    = true;
    pctx.ch_ready[1]    = true;
    pctx.ch_ready[2]    = true;
    pctx.track_teardown = true;
    g_s6_prov           = &pctx;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, prof);
    pcfg.manual_io_mode = false;

    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    pctx.shell_ref = shell;
    CHECK(ibr_shell_add_provider(shell, &k_s6_provider, NULL) == IKB_OK);

    /* Open at 101 and advance into 102 so BOTH cur(102) & prev_cache(101) hold open handles */
    pctx.in_reader   = true;
    pctx.init_uid    = 101u;
    pctx.init_offset = 0u;
    pctx.prov_token  = 1ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    for (int step = 0; step < 8; step++) {
        const rd_session_t *s = ibr_shell_reader_session(shell);
        if (s != NULL && s->cur.chapter_uid == 102u) {
            break;
        }
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    }
    CHECK(ibr_shell_reader_session(shell) != NULL
          && ibr_shell_reader_session(shell)->cur.chapter_uid == 102u);
    CHECK(pctx.live_chapter_handles == 2u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 2u);

    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    uint64_t gen1 = st.active_doc_generation;
    CHECK(gen1 == 1ull);
    s6_log_state("Case5", prof, "before_close_doc", shell);

    /* Close doc via BACK -> verify active_doc_gen=0 FIRST, then close_chapter x2, then on_close_doc */
    pctx.teardown_len                = 0u;
    pctx.emit_stale_in_close_chapter = true;
    pctx.stale_gen_to_emit           = gen1;
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    ibr_shell_get_stats(shell, &st);
    CHECK(!st.in_reader && st.active_doc_generation == 0ull);
    CHECK(st.stale_notifications_dropped == 1u);
    CHECK(pctx.on_close_saw_zero_handles);
    CHECK(pctx.on_close_saw_null_session);
    CHECK(pctx.teardown_len == 3u);
    CHECK(pctx.teardown_ev[0] == S6_EV_CLOSE_CHAPTER && pctx.teardown_gen[0] == 0ull);
    CHECK(pctx.teardown_ev[1] == S6_EV_CLOSE_CHAPTER && pctx.teardown_gen[1] == 0ull);
    CHECK(pctx.teardown_ev[2] == S6_EV_ON_CLOSE_DOC  && pctx.teardown_gen[2] == 0ull);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    s6_log_state("Case5", prof, "after_close_doc", shell);

    /* Reopen & remove provider DIRECTLY from active reader with in-flight IO job */
    pctx.in_reader    = true;
    pctx.init_uid     = 102u;
    pctx.init_offset  = 0u;
    pctx.prov_token   = 2ull;
    pctx.teardown_len = 0u;
    pctx.bg_io_done   = false;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 1u);
    CHECK(pal.task.submit_io(pal.task.ctx, s6_short_bg_io_job, &pctx) == IKB_OK);

    CHECK(ibr_shell_remove_provider(shell, &k_s6_provider) == IKB_OK);
    CHECK(pctx.teardown_len == 3u);
    CHECK(pctx.teardown_ev[0] == S6_EV_CLOSE_CHAPTER && pctx.teardown_gen[0] == 0ull);
    CHECK(pctx.teardown_ev[1] == S6_EV_ON_CLOSE_DOC  && pctx.teardown_gen[1] == 0ull);
    CHECK(pctx.teardown_ev[2] == S6_EV_SHUTDOWN      && pctx.teardown_gen[2] == 0ull);
    CHECK(pctx.on_close_saw_zero_handles && pctx.on_close_saw_null_session);
    CHECK(pctx.shutdown_saw_bg_io_done);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_registered_io_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    /* Part 5B: Dynamic .so plugin unload directly from active reader + post-dlclose poll
     * + P0-1 blocking IO cancel + sibling unaffected + reload same plugin starts new tasks */
    char books_dir[560], sample_src[512], sample_dst[620];
    snprintf(books_dir,  sizeof(books_dir),  "%s/books", tdir);
    snprintf(sample_src, sizeof(sample_src), "%s/sample_book.ikb", IKB_TESTDATA_DIR);
    snprintf(sample_dst, sizeof(sample_dst), "%s/books/sample_book.ikb", tdir);
    CHECK(mkdir(books_dir, 0755) == 0);
    CHECK(copy_file(sample_src, sample_dst));

    /* Recreate shell with books_dir so local_provider serves as a live sibling */
    ibr_shell_destroy(shell);
    scfg.books_dir = books_dir;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    void *sib_local_ctx = NULL;
    CHECK(ibr_shell_add_provider(shell, ibr_local_provider_get(), &sib_local_ctx) == IKB_OK);
    CHECK(ibr_local_provider_book_count(sib_local_ctx) == 1u);

    ibr_plugin_t plug;
    void *plug_ctx = NULL;
    CHECK(ibr_plugin_load(IBR_MOCK_PLUGIN_PATH, &plug) == IKB_OK);
    CHECK(ibr_shell_add_provider(shell, plug.provider, &plug_ctx) == IKB_OK);
    CHECK(ibr_shell_switch_provider(shell, 1u) == IKB_OK);
    CHECK(ibr_shell_force_present(shell) == IKB_OK);

    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    for (int tries = 0; tries < 20; tries++) {
        const rd_session_t *ps = ibr_shell_reader_session(shell);
        if (ps != NULL && !ps->cur.missing) {
            break;
        }
        (void)ibr_shell_step(shell, 50, NULL);
    }
    CHECK(ibr_shell_reader_session(shell) != NULL
          && !ibr_shell_reader_session(shell)->cur.missing);
    s6_log_state("Case5", prof, "plugin_in_reader", shell);

    /* Start real blocking IO (400 ms safety timeout) on mock_plugin WITHOUT suspend,
     * then directly remove provider -> prepare_shutdown cancels BEFORE 400 ms! */
    CHECK(plug.provider->on_action(plug_ctx, 103u) == IKB_OK);
    CHECK(ibr_shell_remove_provider(shell, plug.provider) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    CHECK(!st.in_reader && st.active_doc_generation == 0ull);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    typedef void (*mock_stats_fn)(uint32_t *, uint32_t *, uint32_t *, uint32_t *);
    void *stats_sym = dlsym(plug.dl_handle, "mock_plugin_get_blocking_stats");
    CHECK(stats_sym != NULL);
    mock_stats_fn get_mock_stats = NULL;
    memcpy(&get_mock_stats, &stats_sym, sizeof(get_mock_stats));
    uint32_t m_cancelled = 0u, m_timed_out = 0u, m_followups = 0u, m_tasks_first = 0u;
    get_mock_stats(&m_cancelled, &m_timed_out, &m_followups, &m_tasks_first);
    CHECK(m_cancelled == 1u && m_timed_out == 0u && m_followups == 0u);
    CHECK(m_tasks_first >= 2u);

    ibr_plugin_unload(&plug);
    CHECK(plug.dl_handle == NULL && plug.provider == NULL);

    /* Poll after dlclose MUST be a clean no-op with zero calls into unloaded .so */
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    CHECK(ibr_shell_poll_providers(shell) == IKB_OK);
    s6_log_state("Case5", prof, "after_plugin_unload", shell);

    /* Sibling local_provider MUST still work cleanly! */
    CHECK(ibr_shell_provider_count(shell) == 1u);
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    CHECK(ibr_shell_reader_session(shell) != NULL && !ibr_shell_reader_session(shell)->cur.missing);
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    /* Re-loading the exact same .so plugin MUST start fresh tasks cleanly! */
    CHECK(ibr_plugin_load(IBR_MOCK_PLUGIN_PATH, &plug) == IKB_OK);
    CHECK(ibr_shell_add_provider(shell, plug.provider, &plug_ctx) == IKB_OK);
    CHECK(ibr_shell_switch_provider(shell, 1u) == IKB_OK);
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    for (int tries = 0; tries < 20; tries++) {
        const rd_session_t *ps = ibr_shell_reader_session(shell);
        if (ps != NULL && !ps->cur.missing) {
            break;
        }
        (void)ibr_shell_step(shell, 50, NULL);
    }
    CHECK(ibr_shell_reader_session(shell) != NULL
          && !ibr_shell_reader_session(shell)->cur.missing);
    stats_sym = dlsym(plug.dl_handle, "mock_plugin_get_blocking_stats");
    CHECK(stats_sym != NULL);
    memcpy(&get_mock_stats, &stats_sym, sizeof(get_mock_stats));
    uint32_t m_tasks_after = 0u;
    get_mock_stats(NULL, NULL, NULL, &m_tasks_after);
    CHECK(m_tasks_after >= 1u);
    CHECK(ibr_shell_remove_provider(shell, plug.provider) == IKB_OK);
    ibr_plugin_unload(&plug);

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.fast_live_blocks == 0u);
    CHECK(mst.large_live_bytes == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_registered_io_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    g_s6_prov = NULL;
    rm_rf(tdir);
}

/* -------------------------------------------------------------------------
 * 9. Second-Round Host Review Tests (`docs/architecture.md` §7)
 *    - P0-1: Cancel-before-quiesce (modal direct destroy, active reading
 *            direct remove + sibling isolation, suspended-then-destroyed
 *            control, stubborn backend ignoring cancel) on S31 & S3
 *    - P1-3: Observable reload confirmation & retry on S31 & S3
 *    - ABI V2: Static & dynamic fail-closed validation
 * ------------------------------------------------------------------------- */
enum {
    P01_EV_TASK_ENTER       = 1,
    P01_EV_PREPARE_SHUTDOWN = 2,
    P01_EV_SUSPEND          = 3,
    P01_EV_CANCEL_RECEIVED  = 4,
    P01_EV_HELPER_RELEASED  = 5,
    P01_EV_FOLLOWUP_TASK    = 6,
    P01_EV_VALID_UI_UPDATE  = 7,
    P01_EV_TASK_EXIT        = 8,
    P01_EV_CLOSE_CHAPTER    = 9,
    P01_EV_ON_CLOSE_DOC     = 10,
    P01_EV_SHUTDOWN         = 11
};

typedef struct {
    ibr_host_t       host;
    ibr_shell_t     *shell_ref;
    bool             modal_initial;
    bool             in_reader;
    bool             ignore_cancel;
    uint32_t         release_ms;

    char             ch_paths[2][640];
    uint32_t         ch_uids[2];
    uint32_t         live_ch_handles;
    uint64_t         opened_gen;

    pthread_mutex_t  mu;
    pthread_cond_t   cv;
    bool             shutting_down;
    bool             suspended;
    bool             cancel_requested;
    bool             worker_entered;
    bool             worker_exited;
    bool             helper_released;
    bool             stop_helper;

    int              events[32];
    uint64_t         event_gen[32];
    uint32_t         event_len;
    uint32_t         followup_tasks;
    uint32_t         valid_ui_updates;
    uint32_t         shutdown_calls;
    bool             shutdown_saw_worker_exited;
    bool             on_close_saw_zero_handles;
    bool             on_close_saw_null_session;
} p01_ctx_t;

static p01_ctx_t *g_p01_ctx = NULL;

static void p01_record_locked(p01_ctx_t *c, int ev, uint64_t gen) {
    if (c->event_len < 32u) {
        c->events[c->event_len]    = ev;
        c->event_gen[c->event_len] = gen;
        c->event_len++;
    }
}

static int p01_find_ev(const p01_ctx_t *c, int ev) {
    for (uint32_t i = 0u; i < c->event_len; i++) {
        if (c->events[i] == ev) {
            return (int)i;
        }
    }
    return -1;
}

static void *p01_safety_releaser_thread(void *raw) {
    p01_ctx_t *c = (p01_ctx_t *)raw;
    struct timespec deadline;
    (void)clock_gettime(CLOCK_REALTIME, &deadline);
    uint64_t ns = (uint64_t)deadline.tv_nsec + (uint64_t)c->release_ms * 1000000ull;
    deadline.tv_sec  += (time_t)(ns / 1000000000ull);
    deadline.tv_nsec  = (long)(ns % 1000000000ull);

    pthread_mutex_lock(&c->mu);
    while (!c->stop_helper && !c->worker_exited) {
        int rc = pthread_cond_timedwait(&c->cv, &c->mu, &deadline);
        if (rc == ETIMEDOUT) {
            c->helper_released = true;
            p01_record_locked(c, P01_EV_HELPER_RELEASED, 0ull);
            pthread_cond_broadcast(&c->cv);
            break;
        }
    }
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

static void p01_followup_job(void *raw) {
    p01_ctx_t *c = (p01_ctx_t *)raw;
    pthread_mutex_lock(&c->mu);
    c->followup_tasks++;
    p01_record_locked(c, P01_EV_FOLLOWUP_TASK, 0ull);
    pthread_mutex_unlock(&c->mu);
}

static void p01_blocking_io_job(void *raw) {
    p01_ctx_t *c = (p01_ctx_t *)raw;
    pthread_mutex_lock(&c->mu);
    c->worker_entered = true;
    p01_record_locked(c, P01_EV_TASK_ENTER, 0ull);
    pthread_cond_broadcast(&c->cv);

    if (c->ignore_cancel) {
        /* Stubborn backend: ignores cancel_requested until helper releases late response */
        while (!c->helper_released) {
            pthread_cond_wait(&c->cv, &c->mu);
        }
    } else {
        /* Cancellable backend: wakes immediately on cancel OR on 400 ms safety release */
        while (!c->cancel_requested && !c->helper_released) {
            pthread_cond_wait(&c->cv, &c->mu);
        }
        if (c->cancel_requested && !c->helper_released) {
            p01_record_locked(c, P01_EV_CANCEL_RECEIVED, 0ull);
        }
    }

    bool can_proceed = (!c->shutting_down && !c->suspended && !c->cancel_requested);
    if (can_proceed && c->helper_released) {
        /* Simulates login/shelf follow-up work & UI update if cancel did NOT arrive in time */
        c->followup_tasks++;
        p01_record_locked(c, P01_EV_FOLLOWUP_TASK, 0ull);
        c->valid_ui_updates++;
        p01_record_locked(c, P01_EV_VALID_UI_UPDATE, 0ull);
        pthread_mutex_unlock(&c->mu);
        (void)c->host.pal->task.submit_io(c->host.pal->task.ctx, p01_followup_job, c);
        pthread_mutex_lock(&c->mu);
    }

    c->worker_exited = true;
    p01_record_locked(c, P01_EV_TASK_EXIT, 0ull);
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

static uint32_t p01_src_count(void *ctx) {
    (void)ctx;
    return 2u;
}

static ikb_err_t p01_src_meta(void *ctx, uint32_t idx, rd_chapter_meta_t *out) {
    p01_ctx_t *c = (p01_ctx_t *)ctx;
    if (idx >= 2u || out == NULL) return IKB_ERR_NOT_FOUND;
    memset(out, 0, sizeof(*out));
    out->chapter_uid   = c->ch_uids[idx];
    out->text_raw_size = 2048u;
    out->missing       = false;
    return IKB_OK;
}

static ikb_err_t p01_src_open(void *ctx, uint32_t idx, ikc_reader_t *out_ch) {
    p01_ctx_t *c = (p01_ctx_t *)ctx;
    if (idx >= 2u) return IKB_ERR_NOT_FOUND;
    ikb_io_t io;
    ikb_err_t err = c->host.pal->fs.open_read(c->host.pal->fs.ctx, c->ch_paths[idx], &io);
    if (err != IKB_OK) return err;
    err = ikc_open(out_ch, &io, NULL);
    if (err != IKB_OK) {
        c->host.pal->fs.close_io(c->host.pal->fs.ctx, &io);
        return err;
    }
    c->live_ch_handles++;
    return IKB_OK;
}

static void p01_src_close(void *ctx, uint32_t idx, ikc_reader_t *ch) {
    (void)idx;
    p01_ctx_t *c = (p01_ctx_t *)ctx;
    uint64_t g = c->host.active_doc_generation(c->host.host_ctx);
    pthread_mutex_lock(&c->mu);
    p01_record_locked(c, P01_EV_CLOSE_CHAPTER, g);
    pthread_mutex_unlock(&c->mu);
    if (ch != NULL && ch->io.ctx != NULL) {
        c->host.pal->fs.close_io(c->host.pal->fs.ctx, &ch->io);
        if (c->live_ch_handles > 0u) c->live_ch_handles--;
    }
}

static void p01_on_doc_opened(void *doc_ctx, uint64_t doc_gen) {
    ((p01_ctx_t *)doc_ctx)->opened_gen = doc_gen;
}

static void p01_on_close_doc(void *doc_ctx) {
    p01_ctx_t *c = (p01_ctx_t *)doc_ctx;
    c->on_close_saw_zero_handles = (c->live_ch_handles == 0u);
    c->on_close_saw_null_session = (c->shell_ref != NULL
                                    && ibr_shell_reader_session(c->shell_ref) == NULL);
    uint64_t g = c->host.active_doc_generation(c->host.host_ctx);
    pthread_mutex_lock(&c->mu);
    p01_record_locked(c, P01_EV_ON_CLOSE_DOC, g);
    pthread_mutex_unlock(&c->mu);
    c->in_reader = false;
}

static const ibr_doc_hooks_t k_p01_hooks = {
    p01_on_doc_opened, NULL, NULL, NULL, NULL, p01_on_close_doc
};

static ikb_err_t p01_init(void **out_ctx, const ibr_host_t *host) {
    if (out_ctx == NULL || host == NULL
        || host->api_version < IBR_PROVIDER_API_V2
        || host->struct_size < (uint32_t)sizeof(ibr_host_t)) {
        return IKB_ERR_UNSUPPORTED;
    }
    p01_ctx_t *c = g_p01_ctx;
    c->host = *host;
    *out_ctx = c;
    return IKB_OK;
}

static void p01_prepare_shutdown(void *raw) {
    p01_ctx_t *c = (p01_ctx_t *)raw;
    if (c == NULL) return;
    pthread_mutex_lock(&c->mu);
    c->shutting_down    = true;
    c->cancel_requested = true;
    p01_record_locked(c, P01_EV_PREPARE_SHUTDOWN, 0ull);
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

static void p01_suspend(void *raw) {
    p01_ctx_t *c = (p01_ctx_t *)raw;
    if (c == NULL) return;
    pthread_mutex_lock(&c->mu);
    c->suspended        = true;
    c->cancel_requested = true;
    p01_record_locked(c, P01_EV_SUSPEND, 0ull);
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

static void p01_resume(void *raw) {
    p01_ctx_t *c = (p01_ctx_t *)raw;
    if (c == NULL) return;
    pthread_mutex_lock(&c->mu);
    c->suspended        = false;
    c->cancel_requested = false;
    pthread_mutex_unlock(&c->mu);
}

static void p01_shutdown(void *raw) {
    p01_ctx_t *c = (p01_ctx_t *)raw;
    if (c == NULL) return;
    pthread_mutex_lock(&c->mu);
    c->shutdown_calls++;
    c->shutdown_saw_worker_exited = c->worker_exited;
    p01_record_locked(c, P01_EV_SHUTDOWN, c->host.active_doc_generation(c->host.host_ctx));
    pthread_mutex_unlock(&c->mu);
}

static ikb_err_t p01_describe(void *raw, ibr_view_desc_t *out) {
    p01_ctx_t *c = (p01_ctx_t *)raw;
    memset(out, 0, sizeof(*out));
    if (c->in_reader) {
        out->kind                           = IBR_VIEW_READER;
        out->reader.source.chapter_count    = p01_src_count;
        out->reader.source.chapter_meta     = p01_src_meta;
        out->reader.source.open_chapter     = p01_src_open;
        out->reader.source.close_chapter    = p01_src_close;
        out->reader.source.ctx              = c;
        out->reader.initial_pos.chapter_uid = c->ch_uids[0];
        out->reader.book_title              = "P01Book";
        out->reader.hooks                   = &k_p01_hooks;
        out->reader.doc_ctx                 = c;
        return IKB_OK;
    }
    if (c->modal_initial) {
        out->kind                    = IBR_VIEW_MODAL;
        out->modal.title             = "扫码登录中";
        out->modal.body              = "正在长轮询扫码状态...";
        out->modal.progress_permille = 500;
        return IKB_OK;
    }
    out->kind         = IBR_VIEW_LIST;
    out->list.heading = "P01List";
    return IKB_OK;
}

static const ibr_provider_t k_p01_provider = {
    "p01_mock", "P01MockProvider", IBR_PROVIDER_API_V2,
    p01_init, p01_suspend, p01_resume, p01_shutdown,
    p01_describe, NULL, NULL, NULL, NULL,
    (uint32_t)sizeof(ibr_provider_t), p01_prepare_shutdown
};

/* Sibling tracker to prove ibr_shell_remove_provider ONLY cancels target! */
typedef struct {
    uint32_t prepare_shutdown_calls;
    uint32_t shutdown_calls;
} p01_sibling_ctx_t;

static p01_sibling_ctx_t *g_p01_sib = NULL;

static ikb_err_t p01_sib_init(void **out, const ibr_host_t *host) {
    if (out == NULL || host == NULL
        || host->api_version < IBR_PROVIDER_API_V2
        || host->struct_size < (uint32_t)sizeof(ibr_host_t)) {
        return IKB_ERR_UNSUPPORTED;
    }
    *out = g_p01_sib;
    return IKB_OK;
}

static void p01_sib_prepare_shutdown(void *raw) {
    ((p01_sibling_ctx_t *)raw)->prepare_shutdown_calls++;
}

static void p01_sib_shutdown(void *raw) {
    ((p01_sibling_ctx_t *)raw)->shutdown_calls++;
}

static ikb_err_t p01_sib_describe(void *raw, ibr_view_desc_t *out) {
    (void)raw;
    memset(out, 0, sizeof(*out));
    out->kind         = IBR_VIEW_LIST;
    out->list.heading = "SiblingProvider";
    return IKB_OK;
}

static const ibr_provider_t k_p01_sibling_provider = {
    "p01_sib", "P01Sibling", IBR_PROVIDER_API_V2,
    p01_sib_init, NULL, NULL, p01_sib_shutdown,
    p01_sib_describe, NULL, NULL, NULL, NULL,
    (uint32_t)sizeof(ibr_provider_t), p01_sib_prepare_shutdown
};

static void run_p01_scenario(ibr_hw_profile_t prof,
                             bool modal_initial,
                             bool direct_remove,
                             bool suspend_first,
                             bool ignore_cancel) {
    char tdir[512];
    make_temp_dir((prof == IBR_PROFILE_S31) ? "p01_s31" : "p01_s3", tdir, sizeof(tdir));

    p01_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    pthread_mutex_init(&pctx.mu, NULL);
    pthread_cond_init(&pctx.cv, NULL);
    pctx.modal_initial = modal_initial;
    pctx.in_reader     = !modal_initial;
    pctx.ignore_cancel = ignore_cancel;
    pctx.release_ms    = ignore_cancel ? 80u : 400u;
    pctx.ch_uids[0]    = 101u;
    pctx.ch_uids[1]    = 102u;
    snprintf(pctx.ch_paths[0], sizeof(pctx.ch_paths[0]), "%s/c101.ikc", tdir);
    snprintf(pctx.ch_paths[1], sizeof(pctx.ch_paths[1]), "%s/c102.ikc", tdir);
    CHECK(write_test_ikc_file(pctx.ch_paths[0], 101u, "P01 chapter 101 line.", 40u));
    CHECK(write_test_ikc_file(pctx.ch_paths[1], 102u, "P01 chapter 102 line.", 40u));
    g_p01_ctx = &pctx;

    p01_sibling_ctx_t sib;
    memset(&sib, 0, sizeof(sib));
    g_p01_sib = &sib;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, prof);
    pcfg.manual_io_mode = false;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    pctx.shell_ref = shell;

    if (direct_remove) {
        CHECK(ibr_shell_add_provider(shell, &k_p01_sibling_provider, NULL) == IKB_OK);
    }
    CHECK(ibr_shell_add_provider(shell, &k_p01_provider, NULL) == IKB_OK);
    if (direct_remove) {
        CHECK(ibr_shell_switch_provider(shell, 1u) == IKB_OK);
    }
    CHECK(ibr_shell_force_present(shell) == IKB_OK);

    if (modal_initial) {
        CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);
    } else {
        CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
        CHECK(ibr_pal_posix_open_file_count(pal_p) >= 1u);
    }

    /* Submit blocking IO job and wait until worker thread is actually blocked */
    CHECK(pal.task.submit_io(pal.task.ctx, p01_blocking_io_job, &pctx) == IKB_OK);
    pthread_mutex_lock(&pctx.mu);
    while (!pctx.worker_entered) {
        pthread_cond_wait(&pctx.cv, &pctx.mu);
    }
    pthread_mutex_unlock(&pctx.mu);

    /* Spawn 400 ms (or 80 ms stubborn) safety releaser thread */
    pthread_t helper_tid;
    CHECK(pthread_create(&helper_tid, NULL, p01_safety_releaser_thread, &pctx) == 0);

    if (suspend_first) {
        ibr_event_t sev = { IBR_EVT_SUSPEND, IBR_KEY_NONE, 0, 0 };
        CHECK(ibr_shell_handle_event(shell, &sev, NULL) == IKB_OK);
        CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    }

    if (direct_remove) {
        CHECK(ibr_shell_remove_provider(shell, &k_p01_provider) == IKB_OK);
        /* Sibling provider MUST NOT have been cancelled or shut down! */
        CHECK(sib.prepare_shutdown_calls == 0u);
        CHECK(sib.shutdown_calls == 0u);
        CHECK(ibr_shell_provider_count(shell) == 1u);
        CHECK(ibr_shell_force_present(shell) == IKB_OK);
        ibr_shell_destroy(shell);
        CHECK(sib.prepare_shutdown_calls == 1u);
        CHECK(sib.shutdown_calls == 1u);
    } else {
        ibr_shell_destroy(shell);
    }

    /* Stop & join safety releaser thread before destroying mutex/condvar */
    pthread_mutex_lock(&pctx.mu);
    pctx.stop_helper = true;
    pthread_cond_broadcast(&pctx.cv);
    pthread_mutex_unlock(&pctx.mu);
    (void)pthread_join(helper_tid, NULL);

    /* Assert exact event ordering & zero follow-up work / UI updates */
    int i_enter    = p01_find_ev(&pctx, P01_EV_TASK_ENTER);
    int i_prep     = p01_find_ev(&pctx, P01_EV_PREPARE_SHUTDOWN);
    int i_sus      = p01_find_ev(&pctx, P01_EV_SUSPEND);
    int i_cancel   = p01_find_ev(&pctx, P01_EV_CANCEL_RECEIVED);
    int i_release  = p01_find_ev(&pctx, P01_EV_HELPER_RELEASED);
    int i_exit     = p01_find_ev(&pctx, P01_EV_TASK_EXIT);
    int i_close_ch = p01_find_ev(&pctx, P01_EV_CLOSE_CHAPTER);
    int i_on_close = p01_find_ev(&pctx, P01_EV_ON_CLOSE_DOC);
    int i_shut     = p01_find_ev(&pctx, P01_EV_SHUTDOWN);

    CHECK(i_enter >= 0 && i_prep >= 0 && i_exit >= 0 && i_shut >= 0);
    CHECK(pctx.shutdown_calls == 1u);
    CHECK(pctx.shutdown_saw_worker_exited);
    CHECK(pctx.followup_tasks == 0u);
    CHECK(pctx.valid_ui_updates == 0u);
    CHECK(i_exit < i_shut);

    if (!ignore_cancel) {
        CHECK(!pctx.helper_released);
        CHECK(i_release < 0);
        CHECK(i_cancel >= 0);
        int i_first_cancel_hook = suspend_first ? i_sus : i_prep;
        CHECK(i_first_cancel_hook >= 0);
        CHECK(i_enter < i_first_cancel_hook);
        CHECK(i_first_cancel_hook < i_cancel);
        CHECK(i_cancel < i_exit);
    } else {
        CHECK(pctx.helper_released);
        CHECK(i_enter < i_prep && i_prep < i_release && i_release < i_exit && i_exit < i_shut);
    }

    if (!modal_initial) {
        CHECK(i_close_ch >= 0 && i_on_close >= 0);
        CHECK(i_prep < i_close_ch && i_close_ch < i_on_close && i_on_close < i_shut);
        CHECK(pctx.event_gen[(uint32_t)i_close_ch] == 0ull);
        CHECK(pctx.event_gen[(uint32_t)i_on_close] == 0ull);
        CHECK(pctx.on_close_saw_zero_handles && pctx.on_close_saw_null_session);
    }

    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_bytes == 0u && mst.fast_live_blocks == 0u);
    CHECK(mst.large_live_bytes == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_registered_io_count(pal_p) == 0u);
    CHECK(ibr_pal_posix_pending_io_count(pal_p) == 0u);

    ibr_pal_posix_destroy(pal_p);
    pthread_cond_destroy(&pctx.cv);
    pthread_mutex_destroy(&pctx.mu);
    g_p01_ctx = NULL;
    g_p01_sib = NULL;
    rm_rf(tdir);
}

static void run_s7_p1_3_profile(ibr_hw_profile_t prof) {
    char tdir[512];
    make_temp_dir((prof == IBR_PROFILE_S31) ? "p13_s31" : "p13_s3", tdir, sizeof(tdir));

    s6_prov_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    CHECK(s6_prepare_chapters(tdir, &pctx,
                              "Chapter 101 intro cached content.",
                              "Chapter 102 P1-3 retryable reload target body line.",
                              "Chapter 103 cached next chapter text.",
                              true));
    pctx.ch_ready[0]              = true;
    pctx.ch_ready[1]              = false; /* 102 starts as missing placeholder */
    pctx.ch_ready[2]              = true;
    pctx.auto_queue_io_on_missing = false;
    g_s6_prov                     = &pctx;

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, prof);
    pcfg.manual_io_mode = true;
    ibr_pal_posix_t *pal_p = NULL;
    ibr_pal_t pal;
    CHECK(ibr_pal_posix_init(&pal_p, &pcfg, &pal) == IKB_OK);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal = &pal;
    ibr_shell_t *shell = NULL;
    CHECK(ibr_shell_create(&shell, &scfg) == IKB_OK);
    pctx.shell_ref = shell;
    CHECK(ibr_shell_add_provider(shell, &k_s6_provider, NULL) == IKB_OK);

    /* Open parked on missing placeholder 102 with initial offset = 120 */
    pctx.in_reader   = true;
    pctx.init_uid    = 102u;
    pctx.init_offset = 120u;
    pctx.prov_token  = 1ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);

    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    uint64_t gen1 = st.active_doc_generation;
    CHECK(gen1 == 1ull);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.missing && sess->anchor_offset == 120u);

    rd_fb_t fb_ph;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_ph, NULL, NULL));
    size_t fb_bytes = (size_t)fb_ph.stride * (size_t)fb_ph.height;
    uint64_t hash_ph = fnv1a_bytes(fb_ph.pixels, fb_bytes);

    /* (1) Still missing on source -> MUST return IKB_ERR_NOT_FOUND, restore anchor 120, ok=0 */
    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, gen1, 102u, 3600u)
          == IKB_ERR_NOT_FOUND);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_ok == 0u && st.chapter_reloads_failed == 1u);
    CHECK(st.last_reload_err == IKB_ERR_NOT_FOUND);
    CHECK(sess != NULL && sess->cur.missing && sess->anchor_offset == 120u);

    /* (2) Ready on disk, first reload fails with IKB_ERR_IO -> non-OK return, state unchanged */
    pctx.ch_ready[1]     = true;
    pctx.ch_fail_open[1] = true;
    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, gen1, 102u, 3600u)
          == IKB_ERR_IO);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_ok == 0u && st.chapter_reloads_failed == 2u);
    CHECK(st.last_reload_err == IKB_ERR_IO);
    CHECK(sess != NULL && sess->cur.missing && sess->anchor_offset == 120u);
    rd_fb_t fb_fail;
    CHECK(ibr_pal_posix_get_last_frame(pal_p, &fb_fail, NULL, NULL));
    CHECK(fnv1a_bytes(fb_fail.pixels, fb_bytes) == hash_ph);

    /* (3) Second retry with exact same target succeeds -> IKB_OK, page covers 3600 */
    pctx.ch_fail_open[1] = false;
    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, gen1, 102u, 3600u)
          == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_ok == 1u && st.last_reload_err == IKB_OK);
    CHECK(sess != NULL && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(pinfo.page_index > 0u);
    CHECK(3600u >= pinfo.text_offset && 3600u < pinfo.text_end_offset);
    uint32_t anchor_at_3600 = sess->anchor_offset;
    uint32_t page_at_3600   = sess->cur_page;

    /* (4) Already-readable chapter: fail first at 5200 -> old page/anchor unchanged; retry OK */
    pctx.ch_fail_open[1] = true;
    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, gen1, 102u, 5200u)
          == IKB_ERR_IO);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_ok == 1u && st.chapter_reloads_failed == 3u);
    CHECK(sess->anchor_offset == anchor_at_3600 && sess->cur_page == page_at_3600);

    pctx.ch_fail_open[1] = false;
    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, gen1, 102u, 5200u)
          == IKB_OK);
    CHECK(ibr_shell_present_if_needed(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    sess = ibr_shell_reader_session(shell);
    CHECK(st.chapter_reloads_ok == 2u && st.last_reload_err == IKB_OK);
    CHECK(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    CHECK(5200u >= pinfo.text_offset && 5200u < pinfo.text_end_offset);

    /* (5) Switch chapter 102 -> 103: ready_at(gen1, 102, 1200) MUST return IKB_ERR_ABORTED! */
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_NEXT, 0, 0 };
    for (int step = 0; step < 32; step++) {
        sess = ibr_shell_reader_session(shell);
        if (sess != NULL && sess->cur.chapter_uid == 103u) {
            break;
        }
        CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    }
    sess = ibr_shell_reader_session(shell);
    CHECK(sess != NULL && sess->cur.chapter_uid == 103u);
    uint32_t anchor_103 = sess->anchor_offset;
    uint32_t ok_before_switch = st.chapter_reloads_ok;

    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, gen1, 102u, 1200u)
          == IKB_ERR_ABORTED);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.chapter_reloads_ok == ok_before_switch);
    CHECK(ibr_shell_reader_session(shell)->cur.chapter_uid == 103u);
    CHECK(ibr_shell_reader_session(shell)->anchor_offset == anchor_103);

    /* Non-anchor notify_chapter_ready on non-current 102 still returns IKB_OK without reload */
    CHECK(pctx.host.notify_chapter_ready(pctx.host.host_ctx, gen1, 102u) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.chapter_reloads_ok == ok_before_switch);

    /* (6) Reopen document -> old gen1 notification MUST return IKB_ERR_ABORTED without reload */
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    pctx.in_reader   = true;
    pctx.init_uid    = 102u;
    pctx.init_offset = 0u;
    pctx.prov_token  = 2ull;
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.active_doc_generation == 2ull);
    uint32_t stale_before = st.stale_notifications_dropped;
    uint32_t ok_before_reopen = st.chapter_reloads_ok;

    CHECK(pctx.host.notify_chapter_ready_at(pctx.host.host_ctx, gen1, 102u, 3600u)
          == IKB_ERR_ABORTED);
    ibr_shell_get_stats(shell, &st);
    CHECK(st.stale_notifications_dropped == stale_before + 1u);
    CHECK(st.chapter_reloads_ok == ok_before_reopen);
    CHECK(ibr_shell_reader_session(shell)->cur_page == 0u);

    ibr_shell_destroy(shell);
    ibr_pal_mem_stats_t mst;
    ibr_pal_posix_mem_stats(pal_p, &mst);
    CHECK(mst.fast_live_blocks == 0u && mst.large_live_blocks == 0u);
    CHECK(ibr_pal_posix_open_file_count(pal_p) == 0u);
    ibr_pal_posix_destroy(pal_p);
    g_s6_prov = NULL;
    rm_rf(tdir);
}

static uint32_t g_abi_bad_init_calls = 0u;

static ikb_err_t abi_bad_init(void **out_ctx, const ibr_host_t *host) {
    (void)out_ctx;
    (void)host;
    g_abi_bad_init_calls++;
    return IKB_OK;
}

static ikb_err_t abi_bad_describe(void *ctx, ibr_view_desc_t *out) {
    (void)ctx;
    memset(out, 0, sizeof(*out));
    out->kind = IBR_VIEW_LIST;
    return IKB_OK;
}

static void test_s7_abi_v2_static_and_dynamic_validation(void) {
    char tdir[512];
    make_temp_dir("abi_v2", tdir, sizeof(tdir));
    char books_dir[560], cache_dir[560], sample_src[512], sample_dst[620];
    snprintf(books_dir,  sizeof(books_dir),  "%s/books", tdir);
    snprintf(cache_dir,  sizeof(cache_dir),  "%s/cache", tdir);
    snprintf(sample_src, sizeof(sample_src), "%s/sample_book.ikb", IKB_TESTDATA_DIR);
    snprintf(sample_dst, sizeof(sample_dst), "%s/books/sample_book.ikb", tdir);
    CHECK(mkdir(books_dir, 0755) == 0);
    CHECK(mkdir(cache_dir, 0755) == 0);
    CHECK(copy_file(sample_src, sample_dst));

    ibr_pal_posix_cfg_t pcfg;
    ibr_pal_posix_cfg_default(&pcfg, IBR_PROFILE_S31);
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

    /* Verify host V2 ABI header fields */
    const ibr_host_t *h = ibr_shell_host(shell);
    CHECK(h != NULL);
    CHECK(h->api_version == IBR_PROVIDER_API_V2);
    CHECK(h->struct_size == (uint32_t)sizeof(ibr_host_t));

    /* Mount local_provider baseline */
    void *local_ctx = NULL;
    CHECK(ibr_shell_add_provider(shell, ibr_local_provider_get(), &local_ctx) == IKB_OK);
    CHECK(ibr_local_provider_book_count(local_ctx) == 1u);

    /* Verify local_provider::init rejects undersized/old host BEFORE copying *host */
    ibr_host_t bad_host;
    memset(&bad_host, 0, sizeof(bad_host));
    bad_host.api_version = IBR_PROVIDER_API_V1;
    bad_host.struct_size = (uint32_t)sizeof(ibr_host_t);
    void *dummy_ctx = NULL;
    CHECK(ibr_local_provider_get()->init(&dummy_ctx, &bad_host) == IKB_ERR_UNSUPPORTED);
    CHECK(dummy_ctx == NULL);

    bad_host.api_version = IBR_PROVIDER_API_V2;
    bad_host.struct_size = (uint32_t)sizeof(ibr_host_t) - 8u;
    CHECK(ibr_local_provider_get()->init(&dummy_ctx, &bad_host) == IKB_ERR_UNSUPPORTED);
    CHECK(dummy_ctx == NULL);

    /* Static ABI validator checks (fail-closed pre-init) */
    g_abi_bad_init_calls = 0u;
    CHECK(ibr_shell_add_provider(shell, NULL, &dummy_ctx) == IKB_ERR_FORMAT);

    ibr_provider_t missing_id;
    memset(&missing_id, 0, sizeof(missing_id));
    missing_id.display_name  = "NoId";
    missing_id.api_version   = IBR_PROVIDER_API_V2;
    missing_id.init          = abi_bad_init;
    missing_id.describe_view = abi_bad_describe;
    missing_id.struct_size   = (uint32_t)sizeof(ibr_provider_t);
    CHECK(ibr_shell_add_provider(shell, &missing_id, &dummy_ctx) == IKB_ERR_FORMAT);

    ibr_provider_t v1_prov;
    memset(&v1_prov, 0, sizeof(v1_prov));
    v1_prov.id            = "legacy_v1";
    v1_prov.display_name  = "LegacyV1";
    v1_prov.api_version   = IBR_PROVIDER_API_V1;
    v1_prov.init          = abi_bad_init;
    v1_prov.describe_view = abi_bad_describe;
    CHECK(ibr_shell_add_provider(shell, &v1_prov, &dummy_ctx) == IKB_ERR_UNSUPPORTED);

    ibr_provider_t short_v2 = v1_prov;
    short_v2.id          = "short_v2";
    short_v2.api_version = IBR_PROVIDER_API_V2;
    short_v2.struct_size = (uint32_t)sizeof(ibr_provider_t) - 8u;
    CHECK(ibr_shell_add_provider(shell, &short_v2, &dummy_ctx) == IKB_ERR_UNSUPPORTED);

    ibr_provider_t future_v99 = short_v2;
    future_v99.api_version = 99u;
    future_v99.struct_size = (uint32_t)sizeof(ibr_provider_t);
    CHECK(ibr_shell_add_provider(shell, &future_v99, &dummy_ctx) == IKB_ERR_UNSUPPORTED);

    CHECK(g_abi_bad_init_calls == 0u);
    CHECK(ibr_shell_provider_count(shell) == 1u);

    /* local_provider unaffected -> still opens & renders book cleanly */
    CHECK(ibr_shell_force_present(shell) == IKB_OK);
    ibr_event_t ev = { IBR_EVT_KEY, IBR_KEY_SELECT, 0, 0 };
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    CHECK(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    ev.key = IBR_KEY_BACK;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);

    /* Compatible V2 dynamic plugin loads cleanly afterward & supports ready_at + stale drop */
    ibr_plugin_t plug;
    void *plug_ctx = NULL;
    CHECK(ibr_plugin_load(IBR_MOCK_PLUGIN_PATH, &plug) == IKB_OK);
    CHECK(ibr_shell_add_provider(shell, plug.provider, &plug_ctx) == IKB_OK);
    CHECK(ibr_shell_provider_count(shell) == 2u);
    CHECK(ibr_shell_switch_provider(shell, 1u) == IKB_OK);
    CHECK(plug.provider->on_action(plug_ctx, 101u) == IKB_OK); /* ready_at offset 2400 */
    CHECK(ibr_shell_force_present(shell) == IKB_OK);

    ev.key = IBR_KEY_SELECT;
    CHECK(ibr_shell_handle_event(shell, &ev, NULL) == IKB_OK);
    for (int tries = 0; tries < 20; tries++) {
        const rd_session_t *ps = ibr_shell_reader_session(shell);
        if (ps != NULL && !ps->cur.missing) {
            break;
        }
        (void)ibr_shell_step(shell, 50, NULL);
    }
    const rd_session_t *ps = ibr_shell_reader_session(shell);
    CHECK(ps != NULL && !ps->cur.missing);
    rd_page_info_t pinfo;
    CHECK(rd_session_get_page_info(ps, &pinfo) == IKB_OK);
    CHECK(pinfo.page_index > 0u);
    CHECK(2400u >= pinfo.text_offset && 2400u < pinfo.text_end_offset);

    /* Stale gen notification inside V2 plugin MUST return IKB_ERR_ABORTED */
    CHECK(plug.provider->on_action(plug_ctx, 102u) == IKB_ERR_ABORTED);
    ibr_shell_stats_t st;
    ibr_shell_get_stats(shell, &st);
    CHECK(st.stale_notifications_dropped == 1u);

    CHECK(ibr_shell_remove_provider(shell, plug.provider) == IKB_OK);
    ibr_plugin_unload(&plug);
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

static void test_s6_case1_same_instance_nav_away_and_late_ready(void) {
    run_s6_case1_profile(IBR_PROFILE_S31);
    run_s6_case1_profile(IBR_PROFILE_S3);
}

static void test_s6_case2_waiting_stale_vs_live_and_failed_reload(void) {
    run_s6_case2_profile(IBR_PROFILE_S31);
    run_s6_case2_profile(IBR_PROFILE_S3);
}

static void test_s6_case3_blocked_io_does_not_block_cached_turns(void) {
    run_s6_case3_profile(IBR_PROFILE_S31);
    run_s6_case3_profile(IBR_PROFILE_S3);
}

static void test_s6_case4_publish_suspend_failed_remount_and_resume(void) {
    run_s6_case4_profile(IBR_PROFILE_S31);
    run_s6_case4_profile(IBR_PROFILE_S3);
}

static void test_s6_case5_close_doc_and_plugin_unload_ordering(void) {
    run_s6_case5_profile(IBR_PROFILE_S31);
    run_s6_case5_profile(IBR_PROFILE_S3);

    /* §7 P0-1 matrix across BOTH S31 and S3 profiles:
     * 1) Modal initial view + direct ibr_shell_destroy (no suspend)
     * 2) Active reading + sibling + direct ibr_shell_remove_provider (no suspend)
     * 3) Active reading + suspended-then-destroyed control path
     * 4) Stubborn backend ignoring cancel (modal direct destroy + reader direct remove) */
    const ibr_hw_profile_t profs[2] = { IBR_PROFILE_S31, IBR_PROFILE_S3 };
    for (size_t i = 0u; i < 2u; i++) {
        run_p01_scenario(profs[i], true,  false, false, false);
        run_p01_scenario(profs[i], false, true,  false, false);
        run_p01_scenario(profs[i], false, false, true,  false);
        run_p01_scenario(profs[i], true,  false, false, true);
        run_p01_scenario(profs[i], false, true,  false, true);
    }
}

static void test_s7_p1_3_observable_reload_confirmation(void) {
    run_s7_p1_3_profile(IBR_PROFILE_S31);
    run_s7_p1_3_profile(IBR_PROFILE_S3);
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
    RUN_TEST(test_s6_case1_same_instance_nav_away_and_late_ready);
    RUN_TEST(test_s6_case2_waiting_stale_vs_live_and_failed_reload);
    RUN_TEST(test_s6_case3_blocked_io_does_not_block_cached_turns);
    RUN_TEST(test_s6_case4_publish_suspend_failed_remount_and_resume);
    RUN_TEST(test_s6_case5_close_doc_and_plugin_unload_ordering);
    RUN_TEST(test_s7_p1_3_observable_reload_confirmation);
    RUN_TEST(test_s7_abi_v2_static_and_dynamic_validation);

    if (g_tests_failed > 0) {
        fprintf(stderr, "FAILED: %d / %d test groups failed\n", g_tests_failed, g_tests_run);
        return 1;
    }
    printf("ALL %d TEST GROUPS PASSED!\n", g_tests_run);
    return 0;
}
