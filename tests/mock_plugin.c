#include "ibr_ui/ibr_provider.h"

#include <string.h>

#include "ikb/ikb_chapter.h"

#if defined(_WIN32)
#define IBR_PLUGIN_EXPORT __declspec(dllexport)
#else
#define IBR_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

typedef struct {
    const uint8_t *data;
    size_t         size;
} mock_mem_ro_t;

typedef struct {
    ibr_host_t     host;
    bool           in_reader;
    bool           suspended;
    bool           saw_cache_dir;
    uint64_t       opened_gen;
    uint32_t       poll_count;
    bool           async_done;
    uint8_t       *ikc_buf;
    size_t         ikc_size;
    mock_mem_ro_t  mem_ro;
    ikb_io_t       mem_io;
    rd_source_t    source;
} mock_plug_ctx_t;

static ikb_err_t mock_ro_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    const mock_mem_ro_t *m = (const mock_mem_ro_t *)ctx;
    if (offset > (uint64_t)m->size || (uint64_t)n > (uint64_t)m->size - offset) {
        return IKB_ERR_FORMAT;
    }
    if (n > 0u) {
        memcpy(buf, m->data + (size_t)offset, n);
    }
    return IKB_OK;
}

static ikb_err_t mock_ro_get_size(void *ctx, uint64_t *out_size) {
    const mock_mem_ro_t *m = (const mock_mem_ro_t *)ctx;
    *out_size = (uint64_t)m->size;
    return IKB_OK;
}

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   size;
} mock_mem_rw_t;

static ikb_err_t mock_rw_write_at(void *ctx, uint64_t offset, const void *buf, size_t n) {
    mock_mem_rw_t *m = (mock_mem_rw_t *)ctx;
    if (offset > (uint64_t)m->cap || (uint64_t)n > (uint64_t)m->cap - offset) {
        return IKB_ERR_NOMEM;
    }
    if (n > 0u) {
        memcpy(m->buf + (size_t)offset, buf, n);
    }
    size_t end = (size_t)offset + n;
    if (end > m->size) {
        m->size = end;
    }
    return IKB_OK;
}

static ikb_err_t mock_rw_get_size(void *ctx, uint64_t *out_size) {
    const mock_mem_rw_t *m = (const mock_mem_rw_t *)ctx;
    *out_size = (uint64_t)m->size;
    return IKB_OK;
}

static uint32_t mock_src_count(void *ctx) {
    (void)ctx;
    return 1u;
}

static ikb_err_t mock_src_meta(void *ctx, uint32_t index, rd_chapter_meta_t *out) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)ctx;
    if (index != 0u || out == NULL) {
        return IKB_ERR_NOT_FOUND;
    }
    memset(out, 0, sizeof(*out));
    out->chapter_uid   = 777u;
    out->text_raw_size = 64u;
    out->missing       = !c->async_done;
    return IKB_OK;
}

static ikb_err_t mock_src_open(void *ctx, uint32_t index, ikc_reader_t *out_ch) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)ctx;
    if (index != 0u || !c->async_done) {
        return IKB_ERR_NOT_FOUND;
    }
    return ikc_open(out_ch, &c->mem_io, NULL);
}

static void mock_async_io_job(void *arg) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)arg;
    c->async_done = true;
    if (c->host.pal != NULL && c->host.pal->input.wake_ui != NULL) {
        c->host.pal->input.wake_ui(c->host.pal->input.ctx);
    }
}

static void mock_on_doc_opened(void *doc_ctx, uint64_t doc_gen) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)doc_ctx;
    c->opened_gen = doc_gen;
}

static void mock_on_missing_chapter(void *doc_ctx, uint32_t ch_idx, uint32_t ch_uid) {
    (void)ch_idx;
    (void)ch_uid;
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)doc_ctx;
    if (c->host.pal != NULL && c->host.pal->task.submit_io != NULL) {
        (void)c->host.pal->task.submit_io(c->host.pal->task.ctx, mock_async_io_job, c);
    }
}

static void mock_on_close_doc(void *doc_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)doc_ctx;
    c->in_reader = false;
}

static const ibr_doc_hooks_t k_mock_hooks = {
    mock_on_doc_opened,
    NULL,
    mock_on_missing_chapter,
    NULL,
    NULL,
    mock_on_close_doc
};

static bool mock_get_item(void *raw_ctx, uint32_t index, ibr_list_item_t *out_item) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (index != 0u || out_item == NULL) {
        return false;
    }
    memset(out_item, 0, sizeof(*out_item));
    out_item->title      = "动态插件测试书";
    out_item->subtitle   = c->saw_cache_dir ? "cache_dir=ok" : "cache_dir=null";
    out_item->meta_right = "1 章";
    out_item->badge      = "SO";
    return true;
}

static ikb_err_t mock_init(void **out_ctx, const ibr_host_t *host) {
    if (out_ctx == NULL || host == NULL || host->pal == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    const ikb_alloc_t *fa = &host->pal->fast_alloc;
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)fa->alloc(fa->ctx, sizeof(*c));
    if (c == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(c, 0, sizeof(*c));
    c->host          = *host;
    c->saw_cache_dir = (host->cache_dir != NULL && host->cache_dir[0] != '\0');

    uint8_t *buf = (uint8_t *)fa->alloc(fa->ctx, 512u);
    if (buf == NULL) {
        fa->free(fa->ctx, c);
        return IKB_ERR_NOMEM;
    }
    mock_mem_rw_t rw;
    rw.buf  = buf;
    rw.cap  = 512u;
    rw.size = 0u;

    ikb_io_t wio;
    memset(&wio, 0, sizeof(wio));
    wio.write_at = mock_rw_write_at;
    wio.get_size = mock_rw_get_size;
    wio.ctx      = &rw;

    static const char k_txt[] = "Dynamic dlopen plugin chapter payload.";
    ikc_build_meta_t bm;
    memset(&bm, 0, sizeof(bm));
    bm.chapter_uid   = 777u;
    bm.text_codec    = (uint8_t)IKB_CODEC_RAW;
    bm.compute_utf16 = true;
    bm.text          = k_txt;
    bm.text_size     = (uint32_t)(sizeof(k_txt) - 1u);

    ikc_header_t hdr;
    if (ikc_write(&wio, &bm, NULL, NULL, fa, &hdr) != IKB_OK) {
        fa->free(fa->ctx, buf);
        fa->free(fa->ctx, c);
        return IKB_ERR_FORMAT;
    }

    c->ikc_buf     = buf;
    c->ikc_size    = rw.size;
    c->mem_ro.data = c->ikc_buf;
    c->mem_ro.size = c->ikc_size;

    c->mem_io.read_at  = mock_ro_read_at;
    c->mem_io.get_size = mock_ro_get_size;
    c->mem_io.ctx      = &c->mem_ro;

    c->source.chapter_count = mock_src_count;
    c->source.chapter_meta  = mock_src_meta;
    c->source.open_chapter  = mock_src_open;
    c->source.close_chapter = NULL;
    c->source.ctx           = c;

    *out_ctx = c;
    return IKB_OK;
}

static void mock_suspend(void *raw_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c != NULL) {
        c->suspended = true;
    }
}

static void mock_resume(void *raw_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c != NULL) {
        c->suspended = false;
    }
}

static void mock_shutdown(void *raw_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c == NULL) {
        return;
    }
    if (c->host.pal != NULL && c->host.pal->task.wait_idle != NULL) {
        c->host.pal->task.wait_idle(c->host.pal->task.ctx);
    }
    const ikb_alloc_t *fa = &c->host.pal->fast_alloc;
    fa->free(fa->ctx, c->ikc_buf);
    fa->free(fa->ctx, c);
}

static ikb_err_t mock_describe_view(void *raw_ctx, ibr_view_desc_t *out_view) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c == NULL || out_view == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    memset(out_view, 0, sizeof(*out_view));
    if (c->in_reader) {
        out_view->kind                       = IBR_VIEW_READER;
        out_view->reader.source              = c->source;
        out_view->reader.initial_pos.chapter_uid = 777u;
        out_view->reader.book_title          = "动态插件测试书";
        out_view->reader.hooks               = &k_mock_hooks;
        out_view->reader.doc_ctx             = c;
        return IKB_OK;
    }
    out_view->kind             = IBR_VIEW_LIST;
    out_view->list.heading     = "Mock Plugin";
    out_view->list.status_text = c->saw_cache_dir ? "缓存已绑定" : "无缓存目录";
    out_view->list.item_count  = 1u;
    out_view->list.with_covers = true;
    out_view->list.get_item    = mock_get_item;
    return IKB_OK;
}

static ikb_err_t mock_on_select(void *raw_ctx, uint32_t index) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c == NULL || index != 0u) {
        return IKB_ERR_NOT_FOUND;
    }
    c->in_reader = true;
    return IKB_OK;
}

static ikb_err_t mock_on_action(void *raw_ctx, uint32_t action_id) {
    (void)raw_ctx;
    (void)action_id;
    return IKB_OK;
}

static bool mock_on_back(void *raw_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c != NULL && c->in_reader) {
        c->in_reader = false;
        return true;
    }
    return false;
}

static void mock_on_poll(void *raw_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c == NULL) {
        return;
    }
    c->poll_count++;
    if (c->async_done && c->in_reader && c->host.notify_chapter_ready != NULL) {
        c->host.notify_chapter_ready(c->host.host_ctx, c->opened_gen, 777u);
    }
}

static const ibr_provider_t k_mock_plugin_provider = {
    "mock_plugin",
    "模拟动态插件",
    IBR_PROVIDER_API_V1,
    mock_init,
    mock_suspend,
    mock_resume,
    mock_shutdown,
    mock_describe_view,
    mock_on_select,
    mock_on_action,
    mock_on_back,
    mock_on_poll
};

IBR_PLUGIN_EXPORT const ibr_provider_t *ibr_plugin_entry(void);

const ibr_provider_t *ibr_plugin_entry(void) {
    return &k_mock_plugin_provider;
}
