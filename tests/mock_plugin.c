#define _POSIX_C_SOURCE 200809L

#include "ibr_ui/ibr_provider.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

#include "ikb/ikb_chapter.h"

#if defined(_WIN32)
#define IBR_PLUGIN_EXPORT __declspec(dllexport)
#else
#define IBR_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

/* Optional test actions exposed via on_action() */
#define MOCK_ACT_SET_READY_AT       101u
#define MOCK_ACT_SEND_STALE         102u
#define MOCK_ACT_START_BLOCKING_IO  103u

static uint32_t g_mock_init_calls    = 0u;
static uint32_t g_mock_tasks_started = 0u;
static uint32_t g_mock_cancelled_ok  = 0u;
static uint32_t g_mock_timed_out     = 0u;
static uint32_t g_mock_followups     = 0u;

typedef struct {
    const uint8_t *data;
    size_t         size;
} mock_mem_ro_t;

typedef struct {
    ibr_host_t      host;
    bool            in_reader;
    bool            suspended;
    bool            shutting_down;
    bool            saw_cache_dir;
    uint64_t        opened_gen;
    uint32_t        poll_count;
    bool            async_done;
    bool            notified;
    bool            use_ready_at;
    uint32_t        ready_at_offset;
    uint32_t        text_size;
    uint8_t        *ikc_buf;
    size_t          ikc_size;
    mock_mem_ro_t   mem_ro;
    ikb_io_t        mem_io;
    rd_source_t     source;

    pthread_mutex_t sync_mu;
    pthread_cond_t  sync_cv;
    bool            cancel_requested;
    bool            blocking_entered;
    bool            blocking_exited;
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
    out->text_raw_size = c->text_size;
    pthread_mutex_lock(&c->sync_mu);
    out->missing = !c->async_done;
    pthread_mutex_unlock(&c->sync_mu);
    return IKB_OK;
}

static ikb_err_t mock_src_open(void *ctx, uint32_t index, ikc_reader_t *out_ch) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)ctx;
    pthread_mutex_lock(&c->sync_mu);
    bool ready = c->async_done;
    pthread_mutex_unlock(&c->sync_mu);
    if (index != 0u || !ready) {
        return IKB_ERR_NOT_FOUND;
    }
    return ikc_open(out_ch, &c->mem_io, NULL);
}

static void mock_async_io_job(void *arg) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)arg;
    pthread_mutex_lock(&c->sync_mu);
    g_mock_tasks_started++;
    if (c->shutting_down) {
        pthread_mutex_unlock(&c->sync_mu);
        return;
    }
    c->async_done = true;
    pthread_mutex_unlock(&c->sync_mu);

    if (c->host.pal != NULL && c->host.pal->input.wake_ui != NULL) {
        c->host.pal->input.wake_ui(c->host.pal->input.ctx);
    }
}

static void mock_blocking_io_job(void *arg) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)arg;
    struct timespec deadline;
    (void)clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 400l * 1000l * 1000l;
    if (deadline.tv_nsec >= 1000000000l) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000l;
    }

    pthread_mutex_lock(&c->sync_mu);
    g_mock_tasks_started++;
    c->blocking_entered = true;
    pthread_cond_broadcast(&c->sync_cv);

    bool timed_out = false;
    while (!c->cancel_requested) {
        int rc = pthread_cond_timedwait(&c->sync_cv, &c->sync_mu, &deadline);
        if (rc == ETIMEDOUT) {
            timed_out = true;
            break;
        }
    }

    if (c->cancel_requested) {
        g_mock_cancelled_ok++;
    } else if (timed_out) {
        g_mock_timed_out++;
        if (!c->shutting_down) {
            g_mock_followups++;
        }
    }
    c->blocking_exited = true;
    pthread_cond_broadcast(&c->sync_cv);
    pthread_mutex_unlock(&c->sync_mu);
}

static void mock_on_doc_opened(void *doc_ctx, uint64_t doc_gen) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)doc_ctx;
    c->opened_gen = doc_gen;
    c->notified   = false;
}

static void mock_on_missing_chapter(void *doc_ctx, uint32_t ch_idx, uint32_t ch_uid) {
    (void)ch_idx;
    (void)ch_uid;
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)doc_ctx;
    pthread_mutex_lock(&c->sync_mu);
    bool stop = c->shutting_down;
    pthread_mutex_unlock(&c->sync_mu);
    if (!stop && c->host.pal != NULL && c->host.pal->task.submit_io != NULL) {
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
    g_mock_init_calls++;
    if (out_ctx == NULL || host == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    /* Validate ABI V2 contract BEFORE copying *host or touching host->pal */
    if (host->api_version < IBR_PROVIDER_API_V2
        || host->struct_size < (uint32_t)sizeof(ibr_host_t)) {
        return IKB_ERR_UNSUPPORTED;
    }
    if (host->pal == NULL || host->pal->fast_alloc.alloc == NULL
        || host->pal->fast_alloc.free == NULL) {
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
    pthread_mutex_init(&c->sync_mu, NULL);
    pthread_cond_init(&c->sync_cv, NULL);

    /* Multi-page payload starting with "Dynamic dlopen plugin" so both default
     * load checks and non-zero offset notify_chapter_ready_at land cleanly. */
    static const char k_line[] =
        "Dynamic dlopen plugin chapter payload line for multi-page offset test.";
    const size_t line_len = sizeof(k_line) - 1u;
    const uint32_t reps   = 96u;
    const size_t text_len = line_len * (size_t)reps + (size_t)(reps - 1u);

    char *text_buf = (char *)fa->alloc(fa->ctx, text_len);
    uint8_t *buf   = (uint8_t *)fa->alloc(fa->ctx, text_len + 1024u);
    if (text_buf == NULL || buf == NULL) {
        fa->free(fa->ctx, text_buf);
        fa->free(fa->ctx, buf);
        pthread_cond_destroy(&c->sync_cv);
        pthread_mutex_destroy(&c->sync_mu);
        fa->free(fa->ctx, c);
        return IKB_ERR_NOMEM;
    }
    size_t pos = 0u;
    for (uint32_t i = 0u; i < reps; i++) {
        if (i > 0u) {
            text_buf[pos++] = '\n';
        }
        memcpy(text_buf + pos, k_line, line_len);
        pos += line_len;
    }

    mock_mem_rw_t rw;
    rw.buf  = buf;
    rw.cap  = text_len + 1024u;
    rw.size = 0u;

    ikb_io_t wio;
    memset(&wio, 0, sizeof(wio));
    wio.write_at = mock_rw_write_at;
    wio.get_size = mock_rw_get_size;
    wio.ctx      = &rw;

    ikc_build_meta_t bm;
    memset(&bm, 0, sizeof(bm));
    bm.chapter_uid   = 777u;
    bm.text_codec    = (uint8_t)IKB_CODEC_RAW;
    bm.compute_utf16 = true;
    bm.text          = text_buf;
    bm.text_size     = (uint32_t)text_len;

    ikc_header_t hdr;
    ikb_err_t werr = ikc_write(&wio, &bm, NULL, NULL, fa, &hdr);
    fa->free(fa->ctx, text_buf);
    if (werr != IKB_OK) {
        fa->free(fa->ctx, buf);
        pthread_cond_destroy(&c->sync_cv);
        pthread_mutex_destroy(&c->sync_mu);
        fa->free(fa->ctx, c);
        return IKB_ERR_FORMAT;
    }

    c->text_size   = (uint32_t)text_len;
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

static void mock_prepare_shutdown(void *raw_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c == NULL) {
        return;
    }
    pthread_mutex_lock(&c->sync_mu);
    c->shutting_down    = true;
    c->cancel_requested = true;
    pthread_cond_broadcast(&c->sync_cv);
    pthread_mutex_unlock(&c->sync_mu);
}

static void mock_suspend(void *raw_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c == NULL) {
        return;
    }
    pthread_mutex_lock(&c->sync_mu);
    c->suspended        = true;
    c->cancel_requested = true;
    pthread_cond_broadcast(&c->sync_cv);
    pthread_mutex_unlock(&c->sync_mu);
}

static void mock_resume(void *raw_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c == NULL) {
        return;
    }
    pthread_mutex_lock(&c->sync_mu);
    c->suspended        = false;
    c->cancel_requested = false;
    pthread_mutex_unlock(&c->sync_mu);
}

static void mock_shutdown(void *raw_ctx) {
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c == NULL) {
        return;
    }
    mock_prepare_shutdown(c);
    if (c->host.pal != NULL && c->host.pal->task.wait_idle != NULL) {
        c->host.pal->task.wait_idle(c->host.pal->task.ctx);
    }
    pthread_cond_destroy(&c->sync_cv);
    pthread_mutex_destroy(&c->sync_mu);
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
        out_view->kind                           = IBR_VIEW_READER;
        out_view->reader.source                  = c->source;
        out_view->reader.initial_pos.chapter_uid = 777u;
        out_view->reader.book_title              = "动态插件测试书";
        out_view->reader.hooks                   = &k_mock_hooks;
        out_view->reader.doc_ctx                 = c;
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
    mock_plug_ctx_t *c = (mock_plug_ctx_t *)raw_ctx;
    if (c == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (action_id == MOCK_ACT_SET_READY_AT) {
        c->use_ready_at    = true;
        c->ready_at_offset = 2400u;
        return IKB_OK;
    }
    if (action_id == MOCK_ACT_SEND_STALE) {
        if (c->host.notify_chapter_ready_at == NULL) {
            return IKB_ERR_UNSUPPORTED;
        }
        uint64_t stale_gen = (c->opened_gen > 1ull)
                           ? (c->opened_gen - 1ull)
                           : (c->opened_gen + 99ull);
        return c->host.notify_chapter_ready_at(c->host.host_ctx, stale_gen, 777u, 0u);
    }
    if (action_id == MOCK_ACT_START_BLOCKING_IO) {
        if (c->host.pal == NULL || c->host.pal->task.submit_io == NULL) {
            return IKB_ERR_UNSUPPORTED;
        }
        pthread_mutex_lock(&c->sync_mu);
        c->cancel_requested = false;
        c->blocking_entered = false;
        c->blocking_exited  = false;
        g_mock_cancelled_ok = 0u;
        g_mock_timed_out    = 0u;
        g_mock_followups    = 0u;
        pthread_mutex_unlock(&c->sync_mu);

        ikb_err_t err = c->host.pal->task.submit_io(c->host.pal->task.ctx,
                                                    mock_blocking_io_job, c);
        if (err != IKB_OK) {
            return err;
        }
        pthread_mutex_lock(&c->sync_mu);
        while (!c->blocking_entered) {
            pthread_cond_wait(&c->sync_cv, &c->sync_mu);
        }
        pthread_mutex_unlock(&c->sync_mu);
        return IKB_OK;
    }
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
    pthread_mutex_lock(&c->sync_mu);
    bool ready = c->async_done && !c->shutting_down && !c->suspended;
    pthread_mutex_unlock(&c->sync_mu);

    if (ready && c->in_reader && !c->notified) {
        ikb_err_t rc = IKB_ERR_UNSUPPORTED;
        if (c->use_ready_at && c->host.notify_chapter_ready_at != NULL) {
            rc = c->host.notify_chapter_ready_at(c->host.host_ctx,
                                                 c->opened_gen,
                                                 777u,
                                                 c->ready_at_offset);
        } else if (c->host.notify_chapter_ready != NULL) {
            rc = c->host.notify_chapter_ready(c->host.host_ctx, c->opened_gen, 777u);
        }
        if (rc == IKB_OK) {
            c->notified = true;
        }
    }
}

static const ibr_provider_t k_mock_plugin_provider = {
    "mock_plugin",
    "模拟动态插件",
    IBR_PROVIDER_API_V2,
    mock_init,
    mock_suspend,
    mock_resume,
    mock_shutdown,
    mock_describe_view,
    mock_on_select,
    mock_on_action,
    mock_on_back,
    mock_on_poll,
    (uint32_t)sizeof(ibr_provider_t),
    mock_prepare_shutdown
};

IBR_PLUGIN_EXPORT const ibr_provider_t *ibr_plugin_entry(void);
IBR_PLUGIN_EXPORT uint32_t mock_plugin_init_calls(void);
IBR_PLUGIN_EXPORT void mock_plugin_get_blocking_stats(uint32_t *out_cancelled,
                                                      uint32_t *out_timed_out,
                                                      uint32_t *out_followups,
                                                      uint32_t *out_tasks_started);

const ibr_provider_t *ibr_plugin_entry(void) {
    return &k_mock_plugin_provider;
}

uint32_t mock_plugin_init_calls(void) {
    return g_mock_init_calls;
}

void mock_plugin_get_blocking_stats(uint32_t *out_cancelled,
                                    uint32_t *out_timed_out,
                                    uint32_t *out_followups,
                                    uint32_t *out_tasks_started) {
    if (out_cancelled != NULL)     *out_cancelled     = g_mock_cancelled_ok;
    if (out_timed_out != NULL)     *out_timed_out     = g_mock_timed_out;
    if (out_followups != NULL)     *out_followups     = g_mock_followups;
    if (out_tasks_started != NULL) *out_tasks_started = g_mock_tasks_started;
}
