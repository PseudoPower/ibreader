#include "ibr_ui_internal.h"

#define IBR_COVER_THUMB_MAX_W 96u
#define IBR_COVER_THUMB_MAX_H 136u
#define IBR_POS_MAGIC         "IKBPOS1 "
#define IBR_POS_MAGIC_LEN     8u

typedef enum {
    LOCAL_SCREEN_SHELF  = 0,
    LOCAL_SCREEN_READER = 1,
    LOCAL_SCREEN_TOC    = 2
} local_screen_t;

typedef struct {
    char       *path;
    char       *pos_path;
    char       *title;
    char       *author;
    uint32_t    chapter_count;
    rd_bitmap_t cover;
    char        meta_label[32];
} local_book_t;

typedef struct {
    uint32_t chapter_index;
    uint32_t chapter_uid;
    uint32_t text_offset;
    uint8_t  level;
    char    *title;
    char     ch_label[24];
} local_toc_entry_t;

typedef struct {
    ibr_host_t         host;
    local_screen_t     screen;
    local_book_t      *books;
    uint32_t           book_count;
    uint32_t           book_cap;
    char               status_buf[48];

    /* Active open book state */
    bool               doc_open;
    bool               suspended;
    uint32_t           open_book_idx;
    ikb_io_t           book_io;
    ikb_reader_t       book_reader;
    rd_ikb_source_t    ikb_src;
    rd_source_t        source;
    rd_position_t      cur_pos;
    bool               pos_dirty;

    /* Loaded TOC for active book */
    local_toc_entry_t *toc;
    uint32_t           toc_count;
    uint32_t           toc_cap;

    /* Scratch structs kept off stack for < 512 B stack frame at -O0 */
    ikb_reader_t       scan_reader;
    ikb_cover_hdr_t    scan_cov_hdr;
    char               io_buf[96];
} local_ctx_t;

static const ibr_action_item_t k_local_shelf_toolbar[] = {
    { (uint32_t)IBR_LOCAL_ACT_RESCAN, "刷新书架", false }
};

static const ibr_action_item_t k_local_reader_menu[] = {
    { (uint32_t)IBR_LOCAL_ACT_TOC,   "书籍目录 / TOC", false },
    { (uint32_t)IBR_LOCAL_ACT_SHELF, "返回本地书架",   false }
};

static void *loc_fast_alloc(const local_ctx_t *c, size_t sz) {
    const ibr_pal_t *pal = c->host.pal;
    if (pal != NULL && pal->fast_alloc.alloc != NULL) {
        return pal->fast_alloc.alloc(pal->fast_alloc.ctx, sz);
    }
    return NULL;
}

static void loc_fast_free(const local_ctx_t *c, void *ptr) {
    const ibr_pal_t *pal = c->host.pal;
    if (ptr != NULL && pal != NULL && pal->fast_alloc.free != NULL) {
        pal->fast_alloc.free(pal->fast_alloc.ctx, ptr);
    }
}

static void *loc_large_alloc(const local_ctx_t *c, size_t sz) {
    const ibr_pal_t *pal = c->host.pal;
    if (pal != NULL && pal->large_alloc.alloc != NULL) {
        return pal->large_alloc.alloc(pal->large_alloc.ctx, sz);
    }
    return NULL;
}

static void loc_large_free(const local_ctx_t *c, void *ptr) {
    const ibr_pal_t *pal = c->host.pal;
    if (ptr != NULL && pal != NULL && pal->large_alloc.free != NULL) {
        pal->large_alloc.free(pal->large_alloc.ctx, ptr);
    }
}

static char *loc_dup_slice(const local_ctx_t *c, const char *s, size_t len) {
    char *out = (char *)loc_fast_alloc(c, len + 1u);
    if (out != NULL) {
        if (len > 0u && s != NULL) {
            memcpy(out, s, len);
        }
        out[len] = '\0';
    }
    return out;
}

static char *loc_join_path(const local_ctx_t *c, const char *dir, const char *name) {
    size_t dlen = strlen(dir);
    size_t nlen = strlen(name);
    bool sep = (dlen > 0u && dir[dlen - 1u] != '/');
    size_t tot = dlen + (sep ? 1u : 0u) + nlen;
    char *out = (char *)loc_fast_alloc(c, tot + 1u);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, dir, dlen);
    size_t p = dlen;
    if (sep) {
        out[p++] = '/';
    }
    memcpy(out + p, name, nlen);
    out[p + nlen] = '\0';
    return out;
}

static char loc_lower(char ch) {
    return (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : ch;
}

static bool loc_has_ikb_ext(const char *name) {
    size_t n = strlen(name);
    if (n <= 4u) {
        return false;
    }
    return name[n - 4u] == '.'
        && loc_lower(name[n - 3u]) == 'i'
        && loc_lower(name[n - 2u]) == 'k'
        && loc_lower(name[n - 1u]) == 'b';
}

/* Lexical path-segment prefix fallback (used alongside pal->fs.is_subpath) */
static bool loc_is_cached_subpath(const local_ctx_t *c, const char *candidate) {
    const char *cache_dir = c->host.cache_dir;
    if (candidate == NULL || cache_dir == NULL || cache_dir[0] == '\0') {
        return false;
    }
    if (c->host.pal != NULL && c->host.pal->fs.is_subpath != NULL) {
        if (c->host.pal->fs.is_subpath(c->host.pal->fs.ctx, candidate, cache_dir)) {
            return true;
        }
    }
    size_t rlen = strlen(cache_dir);
    while (rlen > 1u && cache_dir[rlen - 1u] == '/') {
        rlen--;
    }
    size_t clen = strlen(candidate);
    while (clen > 1u && candidate[clen - 1u] == '/') {
        clen--;
    }
    if (clen < rlen || memcmp(candidate, cache_dir, rlen) != 0) {
        return false;
    }
    return clen == rlen || (rlen == 1u && cache_dir[0] == '/') || candidate[rlen] == '/';
}

/* -------------------------------------------------------------------------
 * .pos Reading Anchor Load & Atomic Save (`IKBPOS1 <uid> <offset>\n`)
 * ------------------------------------------------------------------------- */
static bool parse_u32_token(const char *s, size_t len, size_t *inout_pos, uint32_t *out_v) {
    size_t p = *inout_pos;
    while (p < len && s[p] == ' ') {
        p++;
    }
    if (p >= len || s[p] < '0' || s[p] > '9') {
        return false;
    }
    uint64_t acc = 0ull;
    while (p < len && s[p] >= '0' && s[p] <= '9') {
        acc = acc * 10ull + (uint64_t)(s[p] - '0');
        if (acc > (uint64_t)UINT32_MAX) {
            return false;
        }
        p++;
    }
    *inout_pos = p;
    *out_v     = (uint32_t)acc;
    return true;
}

static void load_saved_pos(local_ctx_t *c, const char *pos_path, rd_position_t *out_pos) {
    out_pos->chapter_uid = 0u;
    out_pos->text_offset = 0u;
    if (pos_path == NULL || c->host.pal == NULL || c->host.pal->fs.open_read == NULL) {
        return;
    }

    ikb_io_t pio;
    memset(&pio, 0, sizeof(pio));
    if (c->host.pal->fs.open_read(c->host.pal->fs.ctx, pos_path, &pio) != IKB_OK) {
        return;
    }
    uint64_t fsz = 0ull;
    if (pio.get_size != NULL && pio.get_size(pio.ctx, &fsz) == IKB_OK
        && fsz >= IBR_POS_MAGIC_LEN + 3u && fsz < sizeof(c->io_buf)) {
        size_t rlen = (size_t)fsz;
        if (pio.read_at(pio.ctx, 0ull, c->io_buf, rlen) == IKB_OK
            && memcmp(c->io_buf, IBR_POS_MAGIC, IBR_POS_MAGIC_LEN) == 0) {
            size_t p = IBR_POS_MAGIC_LEN;
            uint32_t uid = 0u;
            uint32_t off = 0u;
            if (parse_u32_token(c->io_buf, rlen, &p, &uid)
                && parse_u32_token(c->io_buf, rlen, &p, &off)) {
                out_pos->chapter_uid = uid;
                out_pos->text_offset = off;
            }
        }
    }
    if (c->host.pal->fs.close_io != NULL) {
        c->host.pal->fs.close_io(c->host.pal->fs.ctx, &pio);
    }
}

static void save_active_pos(local_ctx_t *c) {
    if (!c->doc_open || !c->pos_dirty || c->open_book_idx >= c->book_count) {
        return;
    }
    const char *pos_path = c->books[c->open_book_idx].pos_path;
    if (pos_path == NULL || c->host.pal == NULL || c->host.pal->fs.atomic_write == NULL) {
        return;
    }
    ibr_strbuf_t sb;
    ibr_sb_init(&sb, c->io_buf, sizeof(c->io_buf));
    ibr_sb_str(&sb, IBR_POS_MAGIC);
    ibr_sb_u32(&sb, c->cur_pos.chapter_uid);
    ibr_sb_ch(&sb, ' ');
    ibr_sb_u32(&sb, c->cur_pos.text_offset);
    ibr_sb_ch(&sb, '\n');

    if (c->host.pal->fs.atomic_write(c->host.pal->fs.ctx, pos_path,
                                     c->io_buf, sb.len) == IKB_OK) {
        c->pos_dirty = false;
    }
}

/* -------------------------------------------------------------------------
 * Metadata & Cover Thumbnail Extraction (~3 read_at calls, zero TOC/text read)
 * ------------------------------------------------------------------------- */
typedef struct {
    local_ctx_t *owner;
    char        *title;
    char        *author;
} local_meta_scan_t;

static bool on_scan_meta_cb(uint16_t tag, const uint8_t *val, uint16_t slice_len,
                            uint16_t total_len, bool truncated, void *raw) {
    (void)total_len;
    (void)truncated;
    local_meta_scan_t *ms = (local_meta_scan_t *)raw;
    if (tag == (uint16_t)IKB_META_TITLE && ms->title == NULL && slice_len > 0u) {
        ms->title = loc_dup_slice(ms->owner, (const char *)val, slice_len);
    } else if (tag == (uint16_t)IKB_META_AUTHOR && ms->author == NULL && slice_len > 0u) {
        ms->author = loc_dup_slice(ms->owner, (const char *)val, slice_len);
    }
    return true;
}

static void store_scaled_cover_thumb(local_ctx_t *c, const uint8_t *src_l8,
                                     uint16_t src_w, uint16_t src_h, uint16_t src_stride,
                                     rd_bitmap_t *out_bmp) {
    if (src_l8 == NULL || src_w == 0u || src_h == 0u) {
        return;
    }
    uint32_t dw = src_w;
    uint32_t dh = src_h;
    if (dw > IBR_COVER_THUMB_MAX_W) {
        dh = (dh * IBR_COVER_THUMB_MAX_W + dw / 2u) / dw;
        dw = IBR_COVER_THUMB_MAX_W;
    }
    if (dh > IBR_COVER_THUMB_MAX_H) {
        dw = (dw * IBR_COVER_THUMB_MAX_H + dh / 2u) / dh;
        dh = IBR_COVER_THUMB_MAX_H;
    }
    if (dw == 0u) dw = 1u;
    if (dh == 0u) dh = 1u;

    size_t tbytes = (size_t)dw * (size_t)dh;
    uint8_t *thumb = (uint8_t *)loc_large_alloc(c, tbytes);
    if (thumb == NULL) {
        return;
    }
    if (dw == src_w && dh == src_h && src_stride == src_w) {
        memcpy(thumb, src_l8, tbytes);
    } else if (ikb_pixel_scale_box_l8(src_l8, src_w, src_h, src_stride,
                                      thumb, (uint16_t)dw, (uint16_t)dh,
                                      (uint16_t)dw) != IKB_OK) {
        loc_large_free(c, thumb);
        return;
    }
    out_bmp->pixels = thumb;
    out_bmp->width  = (uint16_t)dw;
    out_bmp->height = (uint16_t)dh;
    out_bmp->stride = (uint16_t)dw;
}

static void decode_book_cover_thumb(local_ctx_t *c, rd_bitmap_t *out_bmp) {
    memset(out_bmp, 0, sizeof(*out_bmp));
    const ikb_reader_t *br = &c->scan_reader;
    if ((br->hdr.flags & IKB_FLAG_HAS_COVER) == 0u
        || br->hdr.cover_size <= IKB_COVER_HEADER_SIZE) {
        return;
    }
    if (ikb_read_cover(br, &c->scan_cov_hdr, NULL, 0u) != IKB_OK) {
        return;
    }
    ikb_pixel_fmt_t pfmt = (ikb_pixel_fmt_t)c->scan_cov_hdr.pixel_fmt;
    uint16_t ew = c->scan_cov_hdr.enc_w;
    uint16_t eh = c->scan_cov_hdr.enc_h;

    if (ikb_pixel_fmt_is_native(pfmt)) {
        size_t npx = (size_t)ew * (size_t)eh;
        if (npx == 0u || npx > (4u * 1024u * 1024u)) {
            return;
        }
        uint8_t *raw_l8 = (uint8_t *)loc_large_alloc(c, npx);
        if (raw_l8 == NULL) {
            return;
        }
        if (ikb_decode_cover(br, &c->host.pal->large_alloc, IKB_PIX_L8,
                             IKB_DITHER_NONE, &c->scan_cov_hdr,
                             raw_l8, npx) == IKB_OK) {
            store_scaled_cover_thumb(c, raw_l8, ew, eh, ew, out_bmp);
        }
        loc_large_free(c, raw_l8);
        return;
    }

    if ((pfmt == IKB_PIX_JPEG || pfmt == IKB_PIX_PNG)
        && c->host.pal->image_decoder.decode != NULL
        && c->scan_cov_hdr.data_size > 0u) {
        size_t bsz = (size_t)c->scan_cov_hdr.data_size;
        uint8_t *blob = (uint8_t *)loc_large_alloc(c, bsz);
        if (blob == NULL) {
            return;
        }
        if (ikb_read_cover(br, &c->scan_cov_hdr, blob, bsz) == IKB_OK) {
            ikb_image_info_t info;
            memset(&info, 0, sizeof(info));
            info.orig_w    = c->scan_cov_hdr.orig_w;
            info.orig_h    = c->scan_cov_hdr.orig_h;
            info.enc_w     = ew;
            info.enc_h     = eh;
            info.pixel_fmt = c->scan_cov_hdr.pixel_fmt;
            info.codec     = c->scan_cov_hdr.codec;
            info.flags     = c->scan_cov_hdr.flags;
            info.data_size = c->scan_cov_hdr.data_size;
            rd_bitmap_t dec;
            memset(&dec, 0, sizeof(dec));
            if (c->host.pal->image_decoder.decode(c->host.pal->image_decoder.ctx,
                                                  &info, blob, bsz,
                                                  IBR_COVER_THUMB_MAX_W,
                                                  IBR_COVER_THUMB_MAX_H,
                                                  &dec) == IKB_OK) {
                uint16_t st = (dec.stride >= dec.width) ? dec.stride : dec.width;
                store_scaled_cover_thumb(c, dec.pixels, dec.width, dec.height, st, out_bmp);
                if (c->host.pal->image_decoder.release != NULL) {
                    c->host.pal->image_decoder.release(c->host.pal->image_decoder.ctx, &dec);
                }
            }
        }
        loc_large_free(c, blob);
    }
}

static char *fallback_stem_title(const local_ctx_t *c, const char *path) {
    const char *base = strrchr(path, '/');
    base = (base != NULL && base[1] != '\0') ? (base + 1) : path;
    size_t blen = strlen(base);
    if (blen > 4u && loc_has_ikb_ext(base)) {
        blen -= 4u;
    }
    return loc_dup_slice(c, base, blen);
}

static void free_single_book(local_ctx_t *c, local_book_t *b) {
    loc_fast_free(c, b->path);
    loc_fast_free(c, b->pos_path);
    loc_fast_free(c, b->title);
    loc_fast_free(c, b->author);
    loc_large_free(c, b->cover.pixels);
    memset(b, 0, sizeof(*b));
}

static void free_all_books(local_ctx_t *c) {
    for (uint32_t i = 0u; i < c->book_count; i++) {
        free_single_book(c, &c->books[i]);
    }
    loc_fast_free(c, c->books);
    c->books      = NULL;
    c->book_count = 0u;
    c->book_cap   = 0u;
}

static void try_register_ikb_file(local_ctx_t *c, const char *full_path) {
    if (loc_is_cached_subpath(c, full_path)) {
        return;
    }
    ikb_io_t io;
    memset(&io, 0, sizeof(io));
    if (c->host.pal->fs.open_read(c->host.pal->fs.ctx, full_path, &io) != IKB_OK) {
        return;
    }
    if (ikb_open(&c->scan_reader, &io, NULL) != IKB_OK) {
        c->host.pal->fs.close_io(c->host.pal->fs.ctx, &io);
        return;
    }

    /* Streaming zero-heap metadata scan (integration-weread.md §6.1) */
    local_meta_scan_t ms;
    memset(&ms, 0, sizeof(ms));
    ms.owner = c;
    if (c->scan_reader.hdr.meta_size > 0u) {
        (void)ikb_read_meta(&c->scan_reader, NULL, on_scan_meta_cb, &ms);
    }
    if (ms.title == NULL || ms.title[0] == '\0') {
        loc_fast_free(c, ms.title);
        ms.title = fallback_stem_title(c, full_path);
    }

    rd_bitmap_t cov;
    decode_book_cover_thumb(c, &cov);
    uint32_t ch_cnt = c->scan_reader.hdr.chapter_count;
    c->host.pal->fs.close_io(c->host.pal->fs.ctx, &io);

    if (c->book_count >= c->book_cap) {
        uint32_t ncap = (c->book_cap == 0u) ? 8u : (c->book_cap * 2u);
        local_book_t *nb = (local_book_t *)loc_fast_alloc(c, (size_t)ncap * sizeof(*nb));
        if (nb == NULL) {
            loc_fast_free(c, ms.title);
            loc_fast_free(c, ms.author);
            loc_large_free(c, cov.pixels);
            return;
        }
        if (c->book_count > 0u) {
            memcpy(nb, c->books, (size_t)c->book_count * sizeof(*nb));
        }
        loc_fast_free(c, c->books);
        c->books    = nb;
        c->book_cap = ncap;
    }

    size_t plen = strlen(full_path);
    char *pcopy = loc_dup_slice(c, full_path, plen);
    char *pos_p = (char *)loc_fast_alloc(c, plen + 5u);
    if (pcopy == NULL || pos_p == NULL || ms.title == NULL) {
        loc_fast_free(c, pcopy);
        loc_fast_free(c, pos_p);
        loc_fast_free(c, ms.title);
        loc_fast_free(c, ms.author);
        loc_large_free(c, cov.pixels);
        return;
    }
    memcpy(pos_p, full_path, plen);
    memcpy(pos_p + plen, ".pos", 5u);

    local_book_t *dst = &c->books[c->book_count++];
    memset(dst, 0, sizeof(*dst));
    dst->path          = pcopy;
    dst->pos_path      = pos_p;
    dst->title         = ms.title;
    dst->author        = ms.author;
    dst->chapter_count = ch_cnt;
    dst->cover         = cov;

    ibr_strbuf_t mb;
    ibr_sb_init(&mb, dst->meta_label, sizeof(dst->meta_label));
    ibr_sb_u32(&mb, ch_cnt);
    ibr_sb_str(&mb, " 章");
}

/* Explicit heap BFS directory queue for recursive scan (zero call recursion) */
typedef struct {
    local_ctx_t *owner;
    const char  *cur_dir;
    char       **dirs;
    uint32_t     dir_count;
    uint32_t     dir_cap;
} local_dir_walk_t;

static bool push_scan_dir(local_dir_walk_t *w, char *owned_dir) {
    if (owned_dir == NULL) {
        return false;
    }
    if (w->dir_count >= w->dir_cap) {
        uint32_t ncap = (w->dir_cap == 0u) ? 16u : (w->dir_cap * 2u);
        char **nd = (char **)loc_fast_alloc(w->owner, (size_t)ncap * sizeof(char *));
        if (nd == NULL) {
            loc_fast_free(w->owner, owned_dir);
            return false;
        }
        if (w->dir_count > 0u) {
            memcpy(nd, w->dirs, (size_t)w->dir_count * sizeof(char *));
        }
        loc_fast_free(w->owner, w->dirs);
        w->dirs    = nd;
        w->dir_cap = ncap;
    }
    w->dirs[w->dir_count++] = owned_dir;
    return true;
}

static bool on_list_dir_entry(const char *name, bool is_dir, void *cb_ctx) {
    local_dir_walk_t *w = (local_dir_walk_t *)cb_ctx;
    local_ctx_t *c = w->owner;
    if (name == NULL || name[0] == '.') {
        return true;
    }
    char *full = loc_join_path(c, w->cur_dir, name);
    if (full == NULL) {
        return false;
    }
    if (is_dir) {
        if (loc_is_cached_subpath(c, full)) {
            loc_fast_free(c, full);
            return true;
        }
        return push_scan_dir(w, full);
    }
    if (loc_has_ikb_ext(name)) {
        try_register_ikb_file(c, full);
    }
    loc_fast_free(c, full);
    return true;
}

static void sort_books_by_path(local_ctx_t *c) {
    for (uint32_t i = 1u; i < c->book_count; i++) {
        local_book_t key = c->books[i];
        uint32_t j = i;
        while (j > 0u && strcmp(c->books[j - 1u].path, key.path) > 0) {
            c->books[j] = c->books[j - 1u];
            j--;
        }
        c->books[j] = key;
    }
}

static ikb_err_t scan_books_dir(local_ctx_t *c) {
    free_all_books(c);
    const char *root = c->host.books_dir;
    if (root == NULL || root[0] == '\0'
        || c->host.pal == NULL || c->host.pal->fs.list_dir == NULL) {
        ibr_strbuf_t sb;
        ibr_sb_init(&sb, c->status_buf, sizeof(c->status_buf));
        ibr_sb_str(&sb, "0 本书");
        return IKB_OK;
    }
    if (loc_is_cached_subpath(c, root)) {
        ibr_strbuf_t sb;
        ibr_sb_init(&sb, c->status_buf, sizeof(c->status_buf));
        ibr_sb_str(&sb, "0 本书");
        return IKB_OK;
    }

    local_dir_walk_t walk;
    memset(&walk, 0, sizeof(walk));
    walk.owner = c;
    if (!push_scan_dir(&walk, loc_dup_slice(c, root, strlen(root)))) {
        return IKB_ERR_NOMEM;
    }

    uint32_t head = 0u;
    while (head < walk.dir_count) {
        char *cur = walk.dirs[head++];
        walk.cur_dir = cur;
        (void)c->host.pal->fs.list_dir(c->host.pal->fs.ctx, cur,
                                       on_list_dir_entry, &walk);
        loc_fast_free(c, cur);
        walk.dirs[head - 1u] = NULL;
    }
    loc_fast_free(c, walk.dirs);

    sort_books_by_path(c);

    ibr_strbuf_t sb;
    ibr_sb_init(&sb, c->status_buf, sizeof(c->status_buf));
    ibr_sb_str(&sb, "共 ");
    ibr_sb_u32(&sb, c->book_count);
    ibr_sb_str(&sb, " 本");
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * Active Book & Multi-Level TOC Lifecycle
 * ------------------------------------------------------------------------- */
static void free_active_toc(local_ctx_t *c) {
    for (uint32_t i = 0u; i < c->toc_count; i++) {
        loc_fast_free(c, c->toc[i].title);
    }
    loc_fast_free(c, c->toc);
    c->toc       = NULL;
    c->toc_count = 0u;
    c->toc_cap   = 0u;
}

static void close_open_book(local_ctx_t *c) {
    if (!c->doc_open) {
        return;
    }
    if (!c->suspended) {
        save_active_pos(c);
    }
    free_active_toc(c);
    rd_source_ikb_free(&c->ikb_src);
    if (c->host.pal != NULL && c->host.pal->fs.close_io != NULL) {
        c->host.pal->fs.close_io(c->host.pal->fs.ctx, &c->book_io);
    }
    memset(&c->book_reader, 0, sizeof(c->book_reader));
    memset(&c->source, 0, sizeof(c->source));
    c->doc_open  = false;
    c->pos_dirty = false;
}

static bool on_load_toc_cb(uint32_t toc_index, const ikb_toc_entry_t *entry,
                           const char *title, uint16_t slice_len,
                           bool truncated, void *raw) {
    (void)toc_index;
    (void)truncated;
    local_ctx_t *c = (local_ctx_t *)raw;
    if (c->toc_count >= c->toc_cap) {
        uint32_t ncap = (c->toc_cap == 0u) ? 16u : (c->toc_cap * 2u);
        local_toc_entry_t *nt = (local_toc_entry_t *)loc_fast_alloc(c, (size_t)ncap * sizeof(*nt));
        if (nt == NULL) {
            return false;
        }
        if (c->toc_count > 0u) {
            memcpy(nt, c->toc, (size_t)c->toc_count * sizeof(*nt));
        }
        loc_fast_free(c, c->toc);
        c->toc     = nt;
        c->toc_cap = ncap;
    }
    char *tcopy = loc_dup_slice(c, title, slice_len);
    if (tcopy == NULL) {
        return false;
    }
    local_toc_entry_t *dst = &c->toc[c->toc_count++];
    memset(dst, 0, sizeof(*dst));
    dst->chapter_index = entry->chapter_index;
    dst->chapter_uid   = (c->ikb_src.chapter_uids != NULL
                          && entry->chapter_index < c->ikb_src.chapter_count)
                       ? c->ikb_src.chapter_uids[entry->chapter_index]
                       : 0u;
    dst->text_offset   = entry->text_offset;
    dst->level         = entry->level;
    dst->title         = tcopy;

    ibr_strbuf_t sb;
    ibr_sb_init(&sb, dst->ch_label, sizeof(dst->ch_label));
    ibr_sb_ch(&sb, '#');
    ibr_sb_u32(&sb, entry->chapter_index + 1u);
    return true;
}

static void ensure_toc_loaded(local_ctx_t *c) {
    if (!c->doc_open || c->toc != NULL) {
        return;
    }
    if (c->book_reader.hdr.toc_count > 0u) {
        (void)ikb_read_toc(&c->book_reader, &c->host.pal->fast_alloc,
                           on_load_toc_cb, c);
        return;
    }
    /* Synthesize chapter list fallback when book has 0 explicit TOC entries */
    for (uint32_t i = 0u; i < c->ikb_src.chapter_count; i++) {
        ibr_strbuf_t tb;
        ibr_sb_init(&tb, c->io_buf, sizeof(c->io_buf));
        ibr_sb_str(&tb, "第 ");
        ibr_sb_u32(&tb, i + 1u);
        ibr_sb_str(&tb, " 章");
        ikb_toc_entry_t syn;
        memset(&syn, 0, sizeof(syn));
        syn.chapter_index = i;
        syn.text_offset   = 0u;
        syn.level         = 0u;
        if (!on_load_toc_cb(i, &syn, c->io_buf, (uint16_t)tb.len, false, c)) {
            break;
        }
    }
}

static void local_on_position_changed(void *doc_ctx, uint32_t chapter_index,
                                      rd_position_t pos, uint32_t page_index,
                                      uint32_t page_count, uint32_t reading_delta_sec) {
    (void)chapter_index;
    (void)page_index;
    (void)page_count;
    (void)reading_delta_sec;
    local_ctx_t *c = (local_ctx_t *)doc_ctx;
    if (c == NULL || !c->doc_open) {
        return;
    }
    if (c->cur_pos.chapter_uid != pos.chapter_uid
        || c->cur_pos.text_offset != pos.text_offset) {
        c->cur_pos   = pos;
        c->pos_dirty = true;
        save_active_pos(c);
    }
}

static void local_on_close_doc(void *doc_ctx) {
    local_ctx_t *c = (local_ctx_t *)doc_ctx;
    if (c == NULL) {
        return;
    }
    if (!c->suspended) {
        save_active_pos(c);
    }
    if (c->screen != LOCAL_SCREEN_TOC) {
        close_open_book(c);
        c->screen = LOCAL_SCREEN_SHELF;
    }
}

static const ibr_doc_hooks_t k_local_doc_hooks = {
    NULL,
    local_on_position_changed,
    NULL,
    NULL,
    NULL,
    local_on_close_doc
};

static ikb_err_t open_book_at_index(local_ctx_t *c, uint32_t idx) {
    if (idx >= c->book_count) {
        return IKB_ERR_NOT_FOUND;
    }
    close_open_book(c);

    const local_book_t *b = &c->books[idx];
    ikb_err_t err = c->host.pal->fs.open_read(c->host.pal->fs.ctx, b->path, &c->book_io);
    if (err != IKB_OK) {
        return err;
    }
    err = ikb_open(&c->book_reader, &c->book_io, NULL);
    if (err != IKB_OK) {
        c->host.pal->fs.close_io(c->host.pal->fs.ctx, &c->book_io);
        return err;
    }
    err = rd_source_from_ikb(&c->ikb_src, &c->book_reader,
                             &c->host.pal->fast_alloc, &c->source);
    if (err != IKB_OK) {
        c->host.pal->fs.close_io(c->host.pal->fs.ctx, &c->book_io);
        return err;
    }

    c->doc_open      = true;
    c->open_book_idx = idx;
    c->pos_dirty     = false;
    load_saved_pos(c, b->pos_path, &c->cur_pos);
    if (c->cur_pos.chapter_uid == 0u && c->ikb_src.chapter_count > 0u
        && c->ikb_src.chapter_uids != NULL) {
        c->cur_pos.chapter_uid = c->ikb_src.chapter_uids[0];
    }
    c->screen = LOCAL_SCREEN_READER;
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * Provider VTable Callbacks
 * ------------------------------------------------------------------------- */
static bool local_get_shelf_item(void *raw_ctx, uint32_t index, ibr_list_item_t *out_item) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c == NULL || out_item == NULL || index >= c->book_count) {
        return false;
    }
    memset(out_item, 0, sizeof(*out_item));
    const local_book_t *b = &c->books[index];
    out_item->title      = b->title;
    out_item->subtitle   = (b->author != NULL && b->author[0] != '\0') ? b->author : "本地书籍";
    out_item->meta_right = b->meta_label;
    out_item->badge      = "IKB";
    out_item->cover      = (b->cover.pixels != NULL) ? &b->cover : NULL;
    return true;
}

static bool local_get_toc_item(void *raw_ctx, uint32_t index, ibr_list_item_t *out_item) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c == NULL || out_item == NULL || index >= c->toc_count) {
        return false;
    }
    memset(out_item, 0, sizeof(*out_item));
    const local_toc_entry_t *te = &c->toc[index];
    out_item->title        = te->title;
    out_item->meta_right   = te->ch_label;
    out_item->indent_level = te->level;
    return true;
}

static ikb_err_t local_init(void **out_ctx, const ibr_host_t *host) {
    if (out_ctx == NULL || host == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (host->api_version < IBR_PROVIDER_API_V2
        || host->struct_size < (uint32_t)sizeof(ibr_host_t)) {
        return IKB_ERR_UNSUPPORTED;
    }
    if (host->pal == NULL
        || host->pal->fast_alloc.alloc == NULL || host->pal->fast_alloc.free == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    local_ctx_t *c = (local_ctx_t *)host->pal->fast_alloc.alloc(host->pal->fast_alloc.ctx,
                                                                sizeof(*c));
    if (c == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(c, 0, sizeof(*c));
    c->host   = *host;
    c->screen = LOCAL_SCREEN_SHELF;
    (void)scan_books_dir(c);
    *out_ctx = c;
    return IKB_OK;
}

static void local_suspend(void *raw_ctx) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c != NULL) {
        save_active_pos(c);
        c->suspended = true;
    }
}

static void local_resume(void *raw_ctx) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c != NULL) {
        c->suspended = false;
    }
}

static void local_prepare_shutdown(void *raw_ctx) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c != NULL && !c->suspended) {
        save_active_pos(c);
    }
}

static void local_shutdown(void *raw_ctx) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c == NULL) {
        return;
    }
    close_open_book(c);
    free_all_books(c);
    const ibr_pal_t *pal = c->host.pal;
    if (pal != NULL && pal->fast_alloc.free != NULL) {
        pal->fast_alloc.free(pal->fast_alloc.ctx, c);
    }
}

static ikb_err_t local_describe_view(void *raw_ctx, ibr_view_desc_t *out_view) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c == NULL || out_view == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    memset(out_view, 0, sizeof(*out_view));

    if (c->screen == LOCAL_SCREEN_READER && c->doc_open && c->open_book_idx < c->book_count) {
        out_view->kind                     = IBR_VIEW_READER;
        out_view->reader.source            = c->source;
        out_view->reader.initial_pos       = c->cur_pos;
        out_view->reader.book_title        = c->books[c->open_book_idx].title;
        out_view->reader.hooks             = &k_local_doc_hooks;
        out_view->reader.doc_ctx           = c;
        out_view->reader.menu_actions      = k_local_reader_menu;
        out_view->reader.menu_action_count = (uint8_t)(sizeof(k_local_reader_menu)
                                                     / sizeof(k_local_reader_menu[0]));
        return IKB_OK;
    }

    if (c->screen == LOCAL_SCREEN_TOC && c->doc_open && c->open_book_idx < c->book_count) {
        ensure_toc_loaded(c);
        out_view->kind             = IBR_VIEW_LIST;
        out_view->list.heading     = c->books[c->open_book_idx].title;
        out_view->list.status_text = "目录";
        out_view->list.item_count  = c->toc_count;
        out_view->list.with_covers = false;
        out_view->list.get_item    = local_get_toc_item;
        return IKB_OK;
    }

    out_view->kind                 = IBR_VIEW_LIST;
    out_view->list.heading         = "本地书库";
    out_view->list.status_text     = c->status_buf;
    out_view->list.item_count      = c->book_count;
    out_view->list.with_covers     = true;
    out_view->list.get_item        = local_get_shelf_item;
    out_view->list.toolbar_actions = k_local_shelf_toolbar;
    out_view->list.toolbar_count   = (uint8_t)(sizeof(k_local_shelf_toolbar)
                                             / sizeof(k_local_shelf_toolbar[0]));
    return IKB_OK;
}

static ikb_err_t local_on_select_item(void *raw_ctx, uint32_t index) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (c->screen == LOCAL_SCREEN_TOC && c->doc_open) {
        if (index >= c->toc_count) {
            return IKB_ERR_NOT_FOUND;
        }
        c->cur_pos.chapter_uid = c->toc[index].chapter_uid;
        c->cur_pos.text_offset = c->toc[index].text_offset;
        c->pos_dirty           = true;
        save_active_pos(c);
        c->screen = LOCAL_SCREEN_READER;
        return IKB_OK;
    }
    return open_book_at_index(c, index);
}

static ikb_err_t local_on_action(void *raw_ctx, uint32_t action_id) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (action_id == (uint32_t)IBR_LOCAL_ACT_RESCAN) {
        close_open_book(c);
        c->screen = LOCAL_SCREEN_SHELF;
        return scan_books_dir(c);
    }
    if (action_id == (uint32_t)IBR_LOCAL_ACT_TOC && c->doc_open) {
        c->screen = LOCAL_SCREEN_TOC;
        ensure_toc_loaded(c);
        return IKB_OK;
    }
    if (action_id == (uint32_t)IBR_LOCAL_ACT_SHELF) {
        close_open_book(c);
        c->screen = LOCAL_SCREEN_SHELF;
        return IKB_OK;
    }
    return IKB_OK;
}

static bool local_on_back(void *raw_ctx) {
    local_ctx_t *c = (local_ctx_t *)raw_ctx;
    if (c == NULL) {
        return false;
    }
    if (c->screen == LOCAL_SCREEN_TOC && c->doc_open) {
        c->screen = LOCAL_SCREEN_READER;
        return true;
    }
    if (c->screen == LOCAL_SCREEN_READER) {
        close_open_book(c);
        c->screen = LOCAL_SCREEN_SHELF;
        return true;
    }
    return false;
}

static void local_on_poll(void *raw_ctx) {
    (void)raw_ctx;
}

static const ibr_provider_t k_local_provider = {
    "local",
    "本地书库",
    IBR_PROVIDER_API_V2,
    local_init,
    local_suspend,
    local_resume,
    local_shutdown,
    local_describe_view,
    local_on_select_item,
    local_on_action,
    local_on_back,
    local_on_poll,
    (uint32_t)sizeof(ibr_provider_t),
    local_prepare_shutdown
};

const ibr_provider_t *ibr_local_provider_get(void) {
    return &k_local_provider;
}

ikb_err_t ibr_local_provider_rescan(void *provider_ctx) {
    local_ctx_t *c = (local_ctx_t *)provider_ctx;
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    close_open_book(c);
    c->screen = LOCAL_SCREEN_SHELF;
    return scan_books_dir(c);
}

uint32_t ibr_local_provider_book_count(const void *provider_ctx) {
    const local_ctx_t *c = (const local_ctx_t *)provider_ctx;
    return (c != NULL) ? c->book_count : 0u;
}

const char *ibr_local_provider_book_path(const void *provider_ctx, uint32_t index) {
    const local_ctx_t *c = (const local_ctx_t *)provider_ctx;
    if (c == NULL || index >= c->book_count) {
        return NULL;
    }
    return c->books[index].path;
}

const char *ibr_local_provider_book_title(const void *provider_ctx, uint32_t index) {
    const local_ctx_t *c = (const local_ctx_t *)provider_ctx;
    if (c == NULL || index >= c->book_count) {
        return NULL;
    }
    return c->books[index].title;
}
