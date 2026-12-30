#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1

#include "ibr_pal/ibr_pal_posix.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "font_builtin.h"
#include "font_ttf.h"
#include "ikb/ikb_book.h"
#include "ikb/ikb_chapter.h"
#include "ikb/ikb_codec.h"
#include "image_stb.h"

#define IBR_MEM_MAGIC       0x4942524Du
#define IBR_POOL_FAST       0u
#define IBR_POOL_LARGE      1u
#define IBR_EVT_RING_CAP    256u
#define IBR_DEFAULT_FREE_B  (64u * 1024u * 1024u)

typedef union {
    struct {
        size_t   size;
        uint32_t magic;
        uint32_t pool;
    } info;
    max_align_t align_pad;
} ibr_mem_hdr_t;

typedef struct ibr_task_node_s {
    ibr_job_fn              fn;
    void                   *arg;
    struct ibr_task_node_s *next;
} ibr_task_node_t;

typedef struct ibr_posix_file_s {
    pthread_mutex_t          lock;
    ibr_pal_posix_t         *owner;
    char                    *path;
    FILE                    *fp;
    bool                     detached;
    struct ibr_posix_file_s *prev;
    struct ibr_posix_file_s *next;
} ibr_posix_file_t;

struct ibr_pal_posix_s {
    /* Display profile & latest headless frame snapshot */
    ibr_display_caps_t        caps;
    pthread_mutex_t           disp_lock;
    uint8_t                  *last_fb_buf;
    size_t                    last_fb_cap;
    uint16_t                  last_fb_stride;
    ikb_pixel_fmt_t           last_fb_fmt;
    ibr_waveform_t            last_wave;
    uint32_t                  present_count;
    uint32_t                  wave_counts[3];
    bool                      has_frame;
    ibr_pal_present_hook_fn   on_present;
    void                     *on_present_ctx;

    /* Memory quota & leak tracker */
    pthread_mutex_t           mem_lock;
    size_t                    fast_quota;
    size_t                    fast_live_bytes;
    size_t                    fast_live_blocks;
    size_t                    fast_peak_bytes;
    size_t                    large_quota;
    size_t                    large_live_bytes;
    size_t                    large_live_blocks;
    size_t                    large_peak_bytes;
    size_t                    large_oom_count;

    /* Filesystem registry & fault injection */
    pthread_mutex_t           fs_lock;
    ibr_posix_file_t         *files_head;
    size_t                    registered_count;
    pthread_mutex_t           inject_lock;
    size_t                    io_err_remaining;

    /* Background worker pthreads & task queues */
    pthread_mutex_t           task_lock;
    pthread_cond_t            io_cond;
    pthread_cond_t            pre_cond;
    pthread_cond_t            idle_cond;
    pthread_t                 io_thread;
    pthread_t                 pre_thread;
    bool                      threads_started;
    bool                      shutting_down;
    bool                      manual_io_mode;
    ibr_task_node_t          *io_head;
    ibr_task_node_t          *io_tail;
    size_t                    io_queued;
    size_t                    io_running;
    ibr_task_node_t          *pre_head;
    ibr_task_node_t          *pre_tail;
    size_t                    pre_queued;
    size_t                    pre_running;

    /* Input event ring buffer */
    pthread_mutex_t           evt_lock;
    pthread_cond_t            evt_cond;
    ibr_event_t               evt_ring[IBR_EVT_RING_CAP];
    uint32_t                  evt_head;
    uint32_t                  evt_count;
    bool                      wake_pending;

    /* System state */
    pthread_mutex_t           sys_lock;
    int8_t                    battery_pct;
    bool                      net_online;
    ibr_pal_net_setup_hook_fn on_net_setup;
    void                     *on_net_ctx;

    /* Fonts & image decoder */
    rd_builtin_font_t         ui_builtin;
    rd_builtin_font_t         book_builtin;
    rd_ttf_font_t             ui_ttf;
    rd_ttf_font_t             book_ttf;
    bool                      ui_using_ttf;
    bool                      book_using_ttf;
};

static char *posix_strdup(const char *s) {
    if (s == NULL) {
        return NULL;
    }
    size_t n = strlen(s) + 1u;
    char *copy = (char *)malloc(n);
    if (copy != NULL) {
        memcpy(copy, s, n);
    }
    return copy;
}

static char *posix_join_path(const char *dir, const char *name, size_t name_len) {
    size_t dlen = strlen(dir);
    bool need_sep = (dlen > 0u && dir[dlen - 1u] != '/');
    size_t total = dlen + (need_sep ? 1u : 0u) + name_len + 1u;
    char *out = (char *)malloc(total);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, dir, dlen);
    size_t pos = dlen;
    if (need_sep) {
        out[pos++] = '/';
    }
    if (name_len > 0u) {
        memcpy(out + pos, name, name_len);
    }
    out[pos + name_len] = '\0';
    return out;
}

/* -------------------------------------------------------------------------
 * Memory allocators with quota simulation & leak tracking
 * ------------------------------------------------------------------------- */
static void *tracked_alloc(ibr_pal_posix_t *p, uint32_t pool, size_t size) {
    size_t eff_size = (size == 0u) ? 1u : size;
    if (eff_size > SIZE_MAX - sizeof(ibr_mem_hdr_t)) {
        return NULL;
    }

    pthread_mutex_lock(&p->mem_lock);
    if (pool == IBR_POOL_LARGE) {
        if (p->large_quota > 0u && eff_size > p->large_quota - p->large_live_bytes) {
            p->large_oom_count++;
            pthread_mutex_unlock(&p->mem_lock);
            return NULL;
        }
    } else {
        if (p->fast_quota > 0u && eff_size > p->fast_quota - p->fast_live_bytes) {
            pthread_mutex_unlock(&p->mem_lock);
            return NULL;
        }
    }
    pthread_mutex_unlock(&p->mem_lock);

    ibr_mem_hdr_t *raw = (ibr_mem_hdr_t *)malloc(sizeof(ibr_mem_hdr_t) + eff_size);
    if (raw == NULL) {
        return NULL;
    }
    raw->info.size  = eff_size;
    raw->info.magic = IBR_MEM_MAGIC;
    raw->info.pool  = pool;

    pthread_mutex_lock(&p->mem_lock);
    if (pool == IBR_POOL_LARGE) {
        if (p->large_quota > 0u && eff_size > p->large_quota - p->large_live_bytes) {
            p->large_oom_count++;
            pthread_mutex_unlock(&p->mem_lock);
            free(raw);
            return NULL;
        }
        p->large_live_bytes += eff_size;
        p->large_live_blocks++;
        if (p->large_live_bytes > p->large_peak_bytes) {
            p->large_peak_bytes = p->large_live_bytes;
        }
    } else {
        if (p->fast_quota > 0u && eff_size > p->fast_quota - p->fast_live_bytes) {
            pthread_mutex_unlock(&p->mem_lock);
            free(raw);
            return NULL;
        }
        p->fast_live_bytes += eff_size;
        p->fast_live_blocks++;
        if (p->fast_live_bytes > p->fast_peak_bytes) {
            p->fast_peak_bytes = p->fast_live_bytes;
        }
    }
    pthread_mutex_unlock(&p->mem_lock);

    return (void *)(raw + 1);
}

static void tracked_free(ibr_pal_posix_t *p, uint32_t expected_pool, void *ptr) {
    if (ptr == NULL) {
        return;
    }
    ibr_mem_hdr_t *raw = ((ibr_mem_hdr_t *)ptr) - 1;
    if (raw->info.magic != IBR_MEM_MAGIC) {
        return;
    }
    (void)expected_pool;
    uint32_t pool = raw->info.pool;
    size_t sz     = raw->info.size;
    raw->info.magic = 0u;

    pthread_mutex_lock(&p->mem_lock);
    if (pool == IBR_POOL_LARGE) {
        p->large_live_bytes = (p->large_live_bytes >= sz) ? (p->large_live_bytes - sz) : 0u;
        if (p->large_live_blocks > 0u) {
            p->large_live_blocks--;
        }
    } else {
        p->fast_live_bytes = (p->fast_live_bytes >= sz) ? (p->fast_live_bytes - sz) : 0u;
        if (p->fast_live_blocks > 0u) {
            p->fast_live_blocks--;
        }
    }
    pthread_mutex_unlock(&p->mem_lock);

    free(raw);
}

static void *pal_fast_alloc(void *ctx, size_t size) {
    return tracked_alloc((ibr_pal_posix_t *)ctx, IBR_POOL_FAST, size);
}

static void pal_fast_free(void *ctx, void *ptr) {
    tracked_free((ibr_pal_posix_t *)ctx, IBR_POOL_FAST, ptr);
}

static void *pal_large_alloc(void *ctx, size_t size) {
    return tracked_alloc((ibr_pal_posix_t *)ctx, IBR_POOL_LARGE, size);
}

static void pal_large_free(void *ctx, void *ptr) {
    tracked_free((ibr_pal_posix_t *)ctx, IBR_POOL_LARGE, ptr);
}

static size_t pal_large_free_bytes(void *ctx) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    pthread_mutex_lock(&p->mem_lock);
    size_t avail = IBR_DEFAULT_FREE_B;
    if (p->large_quota > 0u) {
        avail = (p->large_live_bytes < p->large_quota)
              ? (p->large_quota - p->large_live_bytes)
              : 0u;
    }
    pthread_mutex_unlock(&p->mem_lock);
    return avail;
}

/* -------------------------------------------------------------------------
 * Display caps & headless framebuffer snapshot
 * ------------------------------------------------------------------------- */
static void pal_display_get_caps(void *ctx, ibr_display_caps_t *out_caps) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p != NULL && out_caps != NULL) {
        *out_caps = p->caps;
    }
}

static ikb_err_t pal_display_present(void *ctx, const rd_fb_t *fb, ibr_waveform_t wave) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL || fb == NULL || fb->pixels == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (fb->width != p->caps.width || fb->height != p->caps.height) {
        return IKB_ERR_INVALID_ARG;
    }
    uint16_t min_stride = 0u;
    if (ikb_pixel_calc_stride(fb->fmt, fb->width, &min_stride) != IKB_OK || fb->stride < min_stride) {
        return IKB_ERR_INVALID_ARG;
    }

    size_t byte_len = (size_t)fb->stride * (size_t)fb->height;
    pthread_mutex_lock(&p->disp_lock);
    if (byte_len > p->last_fb_cap) {
        uint8_t *nb = (uint8_t *)realloc(p->last_fb_buf, byte_len);
        if (nb == NULL) {
            pthread_mutex_unlock(&p->disp_lock);
            return IKB_ERR_NOMEM;
        }
        p->last_fb_buf = nb;
        p->last_fb_cap = byte_len;
    }
    memcpy(p->last_fb_buf, fb->pixels, byte_len);
    p->last_fb_stride = fb->stride;
    p->last_fb_fmt    = fb->fmt;
    p->last_wave      = wave;
    p->present_count++;
    if ((uint32_t)wave < 3u) {
        p->wave_counts[(uint32_t)wave]++;
    }
    p->has_frame = true;
    ibr_pal_present_hook_fn hook = p->on_present;
    void *hook_ctx = p->on_present_ctx;
    pthread_mutex_unlock(&p->disp_lock);

    if (hook != NULL) {
        hook(hook_ctx, fb, wave);
    }
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * Input event queue & UI wakeup
 * ------------------------------------------------------------------------- */
static bool pop_event_locked(ibr_pal_posix_t *p, ibr_event_t *out_evt) {
    if (p->evt_count > 0u) {
        *out_evt = p->evt_ring[p->evt_head];
        p->evt_head = (p->evt_head + 1u) % IBR_EVT_RING_CAP;
        p->evt_count--;
        return true;
    }
    if (p->wake_pending) {
        p->wake_pending = false;
        memset(out_evt, 0, sizeof(*out_evt));
        out_evt->type = IBR_EVT_WAKE;
        return true;
    }
    return false;
}

static bool pal_input_poll_event(void *ctx, int32_t timeout_ms, ibr_event_t *out_evt) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL || out_evt == NULL) {
        return false;
    }

    pthread_mutex_lock(&p->evt_lock);
    if (pop_event_locked(p, out_evt)) {
        pthread_mutex_unlock(&p->evt_lock);
        return true;
    }
    if (timeout_ms == 0) {
        pthread_mutex_unlock(&p->evt_lock);
        return false;
    }

    if (timeout_ms < 0) {
        while (p->evt_count == 0u && !p->wake_pending) {
            pthread_cond_wait(&p->evt_cond, &p->evt_lock);
        }
        bool ok = pop_event_locked(p, out_evt);
        pthread_mutex_unlock(&p->evt_lock);
        return ok;
    }

    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t total_ns = (int64_t)tv.tv_usec * 1000LL + (int64_t)timeout_ms * 1000000LL;
    struct timespec ts;
    ts.tv_sec  = tv.tv_sec + (time_t)(total_ns / 1000000000LL);
    ts.tv_nsec = (long)(total_ns % 1000000000LL);

    while (p->evt_count == 0u && !p->wake_pending) {
        int rc = pthread_cond_timedwait(&p->evt_cond, &p->evt_lock, &ts);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    bool ok = pop_event_locked(p, out_evt);
    pthread_mutex_unlock(&p->evt_lock);
    return ok;
}

static void pal_input_wake_ui(void *ctx) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL) {
        return;
    }
    pthread_mutex_lock(&p->evt_lock);
    p->wake_pending = true;
    pthread_cond_broadcast(&p->evt_cond);
    pthread_mutex_unlock(&p->evt_lock);
}

/* -------------------------------------------------------------------------
 * Background IO & Pre-Render task queues
 * ------------------------------------------------------------------------- */
static uint64_t pal_clock_us(void *ctx) {
    (void)ctx;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ull;
    }
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void *io_worker_main(void *arg) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)arg;
    pthread_mutex_lock(&p->task_lock);
    while (!p->shutting_down) {
        if (p->manual_io_mode || p->io_head == NULL) {
            pthread_cond_wait(&p->io_cond, &p->task_lock);
            continue;
        }
        ibr_task_node_t *node = p->io_head;
        p->io_head = node->next;
        if (p->io_head == NULL) {
            p->io_tail = NULL;
        }
        p->io_queued--;
        p->io_running++;
        pthread_mutex_unlock(&p->task_lock);

        node->fn(node->arg);
        free(node);

        pthread_mutex_lock(&p->task_lock);
        p->io_running--;
        if (p->io_running == 0u && (p->manual_io_mode || p->io_queued == 0u)
            && p->pre_queued == 0u && p->pre_running == 0u) {
            pthread_cond_broadcast(&p->idle_cond);
        }
    }
    pthread_mutex_unlock(&p->task_lock);
    return NULL;
}

static void *prerender_worker_main(void *arg) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)arg;
    pthread_mutex_lock(&p->task_lock);
    while (!p->shutting_down) {
        if (p->pre_head == NULL) {
            pthread_cond_wait(&p->pre_cond, &p->task_lock);
            continue;
        }
        ibr_task_node_t *node = p->pre_head;
        p->pre_head = node->next;
        if (p->pre_head == NULL) {
            p->pre_tail = NULL;
        }
        p->pre_queued--;
        p->pre_running++;
        pthread_mutex_unlock(&p->task_lock);

        node->fn(node->arg);
        free(node);

        pthread_mutex_lock(&p->task_lock);
        p->pre_running--;
        if (p->pre_queued == 0u && p->pre_running == 0u) {
            pthread_cond_broadcast(&p->idle_cond);
        }
    }
    pthread_mutex_unlock(&p->task_lock);
    return NULL;
}

static ikb_err_t pal_submit_io(void *ctx, ibr_job_fn fn, void *arg) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL || fn == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ibr_task_node_t *node = (ibr_task_node_t *)malloc(sizeof(*node));
    if (node == NULL) {
        return IKB_ERR_NOMEM;
    }
    node->fn   = fn;
    node->arg  = arg;
    node->next = NULL;

    pthread_mutex_lock(&p->task_lock);
    if (p->shutting_down) {
        pthread_mutex_unlock(&p->task_lock);
        free(node);
        return IKB_ERR_ABORTED;
    }
    if (p->io_tail != NULL) {
        p->io_tail->next = node;
    } else {
        p->io_head = node;
    }
    p->io_tail = node;
    p->io_queued++;
    if (!p->manual_io_mode) {
        pthread_cond_signal(&p->io_cond);
    }
    pthread_mutex_unlock(&p->task_lock);
    return IKB_OK;
}

static ikb_err_t pal_submit_prerender(void *ctx, ibr_job_fn fn, void *arg) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL || fn == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ibr_task_node_t *node = (ibr_task_node_t *)malloc(sizeof(*node));
    if (node == NULL) {
        return IKB_ERR_NOMEM;
    }
    node->fn   = fn;
    node->arg  = arg;
    node->next = NULL;

    pthread_mutex_lock(&p->task_lock);
    if (p->shutting_down) {
        pthread_mutex_unlock(&p->task_lock);
        free(node);
        return IKB_ERR_ABORTED;
    }
    if (p->pre_tail != NULL) {
        p->pre_tail->next = node;
    } else {
        p->pre_head = node;
    }
    p->pre_tail = node;
    p->pre_queued++;
    pthread_cond_signal(&p->pre_cond);
    pthread_mutex_unlock(&p->task_lock);
    return IKB_OK;
}

static void pal_wait_prerender(void *ctx) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL) {
        return;
    }
    if (p->threads_started && pthread_equal(pthread_self(), p->pre_thread)) {
        return;
    }
    pthread_mutex_lock(&p->task_lock);
    while (p->pre_queued > 0u || p->pre_running > 0u) {
        pthread_cond_wait(&p->idle_cond, &p->task_lock);
    }
    pthread_mutex_unlock(&p->task_lock);
}

static void pal_wait_idle(void *ctx) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL) {
        return;
    }
    bool on_io  = p->threads_started && pthread_equal(pthread_self(), p->io_thread);
    bool on_pre = p->threads_started && pthread_equal(pthread_self(), p->pre_thread);
    pthread_mutex_lock(&p->task_lock);
    while ((!on_pre && (p->pre_queued > 0u || p->pre_running > 0u))
           || (!on_io && (p->io_running > 0u || (!p->manual_io_mode && p->io_queued > 0u)))) {
        pthread_cond_wait(&p->idle_cond, &p->task_lock);
    }
    pthread_mutex_unlock(&p->task_lock);
}

/* -------------------------------------------------------------------------
 * Filesystem registry, detach/reattach, fault injection, and recovery
 * ------------------------------------------------------------------------- */
static bool consume_injected_io_error(ibr_pal_posix_t *p) {
    bool inject = false;
    pthread_mutex_lock(&p->inject_lock);
    if (p->io_err_remaining > 0u) {
        p->io_err_remaining--;
        inject = true;
    }
    pthread_mutex_unlock(&p->inject_lock);
    return inject;
}

static ikb_err_t posix_file_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    ibr_posix_file_t *f = (ibr_posix_file_t *)ctx;
    if (f == NULL || (n > 0u && buf == NULL)) {
        return IKB_ERR_INVALID_ARG;
    }
    if (consume_injected_io_error(f->owner)) {
        return IKB_ERR_IO;
    }

    pthread_mutex_lock(&f->lock);
    if (f->detached || f->fp == NULL) {
        pthread_mutex_unlock(&f->lock);
        return IKB_ERR_IO;
    }
    if (n == 0u) {
        pthread_mutex_unlock(&f->lock);
        return IKB_OK;
    }

    int fd = fileno(f->fp);
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0u;
    while (done < n) {
        uint64_t pos = offset + (uint64_t)done;
        if (pos > (uint64_t)INT64_MAX) {
            pthread_mutex_unlock(&f->lock);
            return IKB_ERR_FORMAT;
        }
        ssize_t r = pread(fd, dst + done, n - done, (off_t)pos);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            pthread_mutex_unlock(&f->lock);
            return IKB_ERR_IO;
        }
        if (r == 0) {
            pthread_mutex_unlock(&f->lock);
            return IKB_ERR_FORMAT;
        }
        done += (size_t)r;
    }
    pthread_mutex_unlock(&f->lock);
    return IKB_OK;
}

static ikb_err_t posix_file_get_size(void *ctx, uint64_t *out_size) {
    ibr_posix_file_t *f = (ibr_posix_file_t *)ctx;
    if (f == NULL || out_size == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (consume_injected_io_error(f->owner)) {
        return IKB_ERR_IO;
    }

    pthread_mutex_lock(&f->lock);
    if (f->detached || f->fp == NULL) {
        pthread_mutex_unlock(&f->lock);
        return IKB_ERR_IO;
    }
    struct stat sb;
    if (fstat(fileno(f->fp), &sb) != 0 || sb.st_size < 0) {
        pthread_mutex_unlock(&f->lock);
        return IKB_ERR_IO;
    }
    *out_size = (uint64_t)sb.st_size;
    pthread_mutex_unlock(&f->lock);
    return IKB_OK;
}

static ikb_err_t pal_fs_open_read(void *ctx, const char *path, ikb_io_t *out_io) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL || path == NULL || out_io == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (consume_injected_io_error(p)) {
        return IKB_ERR_IO;
    }

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return (errno == ENOENT) ? IKB_ERR_NOT_FOUND : IKB_ERR_IO;
    }
    struct stat sb;
    if (fstat(fileno(fp), &sb) != 0 || S_ISDIR(sb.st_mode)) {
        (void)fclose(fp);
        return IKB_ERR_IO;
    }

    ibr_posix_file_t *f = (ibr_posix_file_t *)calloc(1u, sizeof(*f));
    char *pdup = posix_strdup(path);
    if (f == NULL || pdup == NULL) {
        free(f);
        free(pdup);
        (void)fclose(fp);
        return IKB_ERR_NOMEM;
    }
    pthread_mutex_init(&f->lock, NULL);
    f->owner    = p;
    f->path     = pdup;
    f->fp       = fp;
    f->detached = false;

    pthread_mutex_lock(&p->fs_lock);
    f->next = p->files_head;
    if (p->files_head != NULL) {
        p->files_head->prev = f;
    }
    p->files_head = f;
    p->registered_count++;
    pthread_mutex_unlock(&p->fs_lock);

    memset(out_io, 0, sizeof(*out_io));
    out_io->read_at  = posix_file_read_at;
    out_io->get_size = posix_file_get_size;
    out_io->ctx      = f;
    return IKB_OK;
}

static void pal_fs_close_io(void *ctx, ikb_io_t *io) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL || io == NULL || io->ctx == NULL) {
        return;
    }
    ibr_posix_file_t *f = (ibr_posix_file_t *)io->ctx;

    pthread_mutex_lock(&p->fs_lock);
    if (f->prev != NULL) {
        f->prev->next = f->next;
    } else if (p->files_head == f) {
        p->files_head = f->next;
    }
    if (f->next != NULL) {
        f->next->prev = f->prev;
    }
    if (p->registered_count > 0u) {
        p->registered_count--;
    }
    pthread_mutex_unlock(&p->fs_lock);

    pthread_mutex_lock(&f->lock);
    if (f->fp != NULL) {
        (void)fclose(f->fp);
        f->fp = NULL;
    }
    pthread_mutex_unlock(&f->lock);

    pthread_mutex_destroy(&f->lock);
    free(f->path);
    free(f);
    memset(io, 0, sizeof(*io));
}

static void pal_fs_detach_all(void *ctx) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL) {
        return;
    }
    pthread_mutex_lock(&p->fs_lock);
    for (ibr_posix_file_t *f = p->files_head; f != NULL; f = f->next) {
        pthread_mutex_lock(&f->lock);
        if (f->fp != NULL) {
            (void)fclose(f->fp);
            f->fp = NULL;
        }
        f->detached = true;
        pthread_mutex_unlock(&f->lock);
    }
    pthread_mutex_unlock(&p->fs_lock);
}

static ikb_err_t pal_fs_reattach_all(void *ctx) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ikb_err_t first_err = IKB_OK;
    pthread_mutex_lock(&p->fs_lock);
    for (ibr_posix_file_t *f = p->files_head; f != NULL; f = f->next) {
        pthread_mutex_lock(&f->lock);
        if (f->detached && f->fp == NULL) {
            FILE *fp = fopen(f->path, "rb");
            if (fp != NULL) {
                f->fp       = fp;
                f->detached = false;
            } else if (first_err == IKB_OK) {
                first_err = IKB_ERR_IO;
            }
        }
        pthread_mutex_unlock(&f->lock);
    }
    pthread_mutex_unlock(&p->fs_lock);
    return first_err;
}

static void fsync_parent_dir_best_effort(const char *path) {
    const char *slash = strrchr(path, '/');
    char *dir = NULL;
    if (slash == NULL) {
        dir = posix_strdup(".");
    } else if (slash == path) {
        dir = posix_strdup("/");
    } else {
        size_t len = (size_t)(slash - path);
        dir = (char *)malloc(len + 1u);
        if (dir != NULL) {
            memcpy(dir, path, len);
            dir[len] = '\0';
        }
    }
    if (dir == NULL) {
        return;
    }
    int dfd = open(dir, O_RDONLY);
    free(dir);
    if (dfd >= 0) {
        (void)fsync(dfd);
        (void)close(dfd);
    }
}

static ikb_err_t pal_fs_atomic_write(void *ctx, const char *path,
                                     const void *data, size_t len) {
    (void)ctx;
    if (path == NULL || path[0] == '\0' || (len > 0u && data == NULL)) {
        return IKB_ERR_INVALID_ARG;
    }
    size_t plen = strlen(path);
    char *tmp_path = (char *)malloc(plen + 5u);
    if (tmp_path == NULL) {
        return IKB_ERR_NOMEM;
    }
    memcpy(tmp_path, path, plen);
    memcpy(tmp_path + plen, ".tmp", 5u);

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        free(tmp_path);
        return IKB_ERR_IO;
    }

    const uint8_t *src = (const uint8_t *)data;
    size_t done = 0u;
    while (done < len) {
        ssize_t w = write(fd, src + done, len - done);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            (void)close(fd);
            (void)unlink(tmp_path);
            free(tmp_path);
            return IKB_ERR_IO;
        }
        done += (size_t)w;
    }

    if (fsync(fd) != 0) {
        (void)close(fd);
        (void)unlink(tmp_path);
        free(tmp_path);
        return IKB_ERR_IO;
    }
    if (close(fd) != 0) {
        (void)unlink(tmp_path);
        free(tmp_path);
        return IKB_ERR_IO;
    }

    if (rename(tmp_path, path) != 0) {
        (void)unlink(tmp_path);
        free(tmp_path);
        return IKB_ERR_IO;
    }
    free(tmp_path);
    fsync_parent_dir_best_effort(path);
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * InkBook-scoped recursive recover_dir (inspects ONLY *.ikc.{tmp,bak} and
 * *.ikb.{tmp,bak} using an explicit heap directory queue)
 * ------------------------------------------------------------------------- */
typedef struct {
    int fd;
} ibr_raw_ro_t;

static ikb_err_t raw_ro_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    ibr_raw_ro_t *r = (ibr_raw_ro_t *)ctx;
    if (n == 0u) {
        return IKB_OK;
    }
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0u;
    while (done < n) {
        uint64_t pos = offset + (uint64_t)done;
        if (pos > (uint64_t)INT64_MAX) {
            return IKB_ERR_FORMAT;
        }
        ssize_t got = pread(r->fd, dst + done, n - done, (off_t)pos);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return IKB_ERR_IO;
        }
        if (got == 0) {
            return IKB_ERR_FORMAT;
        }
        done += (size_t)got;
    }
    return IKB_OK;
}

static ikb_err_t raw_ro_get_size(void *ctx, uint64_t *out_size) {
    ibr_raw_ro_t *r = (ibr_raw_ro_t *)ctx;
    struct stat sb;
    if (fstat(r->fd, &sb) != 0 || sb.st_size < 0) {
        return IKB_ERR_IO;
    }
    *out_size = (uint64_t)sb.st_size;
    return IKB_OK;
}

static void *recover_std_alloc(void *ctx, size_t sz) {
    (void)ctx;
    return malloc(sz == 0u ? 1u : sz);
}

static void recover_std_free(void *ctx, void *ptr) {
    (void)ctx;
    free(ptr);
}

static bool validate_full_inkbook_file(const char *path, bool is_ikb) {
    struct stat sb;
    if (stat(path, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size <= 0) {
        return false;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }

    ibr_raw_ro_t ro;
    ro.fd = fd;
    ikb_io_t io;
    memset(&io, 0, sizeof(io));
    io.read_at  = raw_ro_read_at;
    io.get_size = raw_ro_get_size;
    io.ctx      = &ro;

    const ikb_alloc_t std_alloc = { recover_std_alloc, recover_std_free, NULL };
    ikb_limits_t unlim;
    memset(&unlim, 0, sizeof(unlim));
    bool ok = false;

    if (is_ikb) {
        ikb_reader_t br;
        if (ikb_open(&br, &io, &unlim) == IKB_OK
            && (uint64_t)sb.st_size == br.hdr.file_size
            && ikb_verify_index(&br) == IKB_OK) {
            ok = true;
            if (ok && br.hdr.meta_size > 0u && ikb_read_meta(&br, NULL, NULL, NULL) != IKB_OK) {
                ok = false;
            }
            if (ok && (br.hdr.flags & IKB_FLAG_HAS_COVER) != 0u) {
                ikb_cover_hdr_t chdr;
                if (ikb_read_cover(&br, &chdr, NULL, 0u) != IKB_OK) {
                    ok = false;
                }
            }
            if (ok && br.hdr.toc_count > 0u && ikb_read_toc(&br, NULL, NULL, NULL) != IKB_OK) {
                ok = false;
            }
        }
    } else {
        ikc_reader_t cr;
        if (ikc_open(&cr, &io, &unlim) == IKB_OK
            && (uint64_t)sb.st_size == (uint64_t)cr.hdr.total_size) {
            void *owner_buf = NULL;
            ikc_chapter_view_t view;
            memset(&view, 0, sizeof(view));
            if (ikc_load_meta_and_text(&cr, &std_alloc, &std_alloc, &owner_buf, &view) == IKB_OK) {
                ok = true;
                uint8_t chunk[4096];
                for (uint16_t i = 0u; i < view.image_count; i++) {
                    ikb_image_info_t img;
                    const char *alt = NULL;
                    if (ikc_view_image(&view, i, &img, &alt) != IKB_OK) {
                        ok = false;
                        break;
                    }
                    if (img.pixel_fmt == (uint8_t)IKB_PIX_NONE || img.data_size == 0u) {
                        continue;
                    }
                    if ((uint64_t)img.data_offset + (uint64_t)img.data_size > (uint64_t)cr.hdr.total_size) {
                        ok = false;
                        break;
                    }
                    uint32_t crc = 0u;
                    uint32_t rem = img.data_size;
                    uint64_t off = (uint64_t)img.data_offset;
                    while (rem > 0u) {
                        size_t take = (rem > sizeof(chunk)) ? sizeof(chunk) : (size_t)rem;
                        if (raw_ro_read_at(&ro, off, chunk, take) != IKB_OK) {
                            ok = false;
                            break;
                        }
                        crc = ikb_crc32_update(crc, chunk, take);
                        off += (uint64_t)take;
                        rem -= (uint32_t)take;
                    }
                    if (!ok || crc != img.data_crc32) {
                        ok = false;
                        break;
                    }
                }
                free(owner_buf);
            }
        }
    }

    (void)close(fd);
    return ok;
}

static char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool has_suffix_ci(const char *name, size_t nlen, const char *suf, size_t slen) {
    if (nlen <= slen) {
        return false;
    }
    const char *tail = name + (nlen - slen);
    for (size_t i = 0u; i < slen; i++) {
        if (ascii_lower(tail[i]) != ascii_lower(suf[i])) {
            return false;
        }
    }
    return true;
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} str_vec_t;

static bool vec_push_owned(str_vec_t *v, char *s) {
    if (s == NULL) {
        return false;
    }
    if (v->count >= v->cap) {
        size_t ncap = (v->cap == 0u) ? 16u : (v->cap * 2u);
        char **ni = (char **)realloc(v->items, ncap * sizeof(char *));
        if (ni == NULL) {
            free(s);
            return false;
        }
        v->items = ni;
        v->cap   = ncap;
    }
    v->items[v->count++] = s;
    return true;
}

static void vec_free_from(str_vec_t *v, size_t start_idx) {
    for (size_t i = start_idx; i < v->count; i++) {
        free(v->items[i]);
    }
    free(v->items);
    memset(v, 0, sizeof(*v));
}

static ikb_err_t recover_single_dir(const char *cur_dir, str_vec_t *dir_queue) {
    DIR *dir = opendir(cur_dir);
    if (dir == NULL) {
        return (errno == ENOENT) ? IKB_ERR_NOT_FOUND : IKB_ERR_IO;
    }

    str_vec_t tmp_names;
    str_vec_t bak_names;
    memset(&tmp_names, 0, sizeof(tmp_names));
    memset(&bak_names, 0, sizeof(bak_names));

    struct dirent *de = NULL;
    while ((de = readdir(dir)) != NULL) {
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        size_t nlen = strlen(name);
        char *full = posix_join_path(cur_dir, name, nlen);
        if (full == NULL) {
            (void)closedir(dir);
            vec_free_from(&tmp_names, 0u);
            vec_free_from(&bak_names, 0u);
            return IKB_ERR_NOMEM;
        }

        struct stat lsb;
        if (lstat(full, &lsb) == 0 && !S_ISLNK(lsb.st_mode) && S_ISDIR(lsb.st_mode)) {
            if (!vec_push_owned(dir_queue, full)) {
                (void)closedir(dir);
                vec_free_from(&tmp_names, 0u);
                vec_free_from(&bak_names, 0u);
                return IKB_ERR_NOMEM;
            }
            continue;
        }
        free(full);

        if (has_suffix_ci(name, nlen, ".ikc.tmp", 8u)
            || has_suffix_ci(name, nlen, ".ikb.tmp", 8u)) {
            if (!vec_push_owned(&tmp_names, posix_strdup(name))) {
                (void)closedir(dir);
                vec_free_from(&tmp_names, 0u);
                vec_free_from(&bak_names, 0u);
                return IKB_ERR_NOMEM;
            }
        } else if (has_suffix_ci(name, nlen, ".ikc.bak", 8u)
                   || has_suffix_ci(name, nlen, ".ikb.bak", 8u)) {
            if (!vec_push_owned(&bak_names, posix_strdup(name))) {
                (void)closedir(dir);
                vec_free_from(&tmp_names, 0u);
                vec_free_from(&bak_names, 0u);
                return IKB_ERR_NOMEM;
            }
        }
    }
    (void)closedir(dir);

    bool mutated = false;

    /* Pass 1 (.tmp): if base missing or invalid AND .tmp valid -> rename(.tmp, base), else remove(.tmp) */
    for (size_t i = 0u; i < tmp_names.count; i++) {
        const char *name = tmp_names.items[i];
        size_t nlen = strlen(name);
        bool is_ikb = has_suffix_ci(name, nlen, ".ikb.tmp", 8u);
        char *tmp_path  = posix_join_path(cur_dir, name, nlen);
        char *base_path = posix_join_path(cur_dir, name, nlen - 4u);
        if (tmp_path != NULL && base_path != NULL) {
            bool base_valid = validate_full_inkbook_file(base_path, is_ikb);
            if (!base_valid && validate_full_inkbook_file(tmp_path, is_ikb)) {
                if (rename(tmp_path, base_path) == 0) {
                    mutated = true;
                }
            } else {
                if (unlink(tmp_path) == 0) {
                    mutated = true;
                }
            }
        }
        free(tmp_path);
        free(base_path);
    }

    /* Pass 2 (.bak): if base valid -> remove(.bak), else if .bak valid -> rename(.bak, base), else remove(.bak) */
    for (size_t i = 0u; i < bak_names.count; i++) {
        const char *name = bak_names.items[i];
        size_t nlen = strlen(name);
        bool is_ikb = has_suffix_ci(name, nlen, ".ikb.bak", 8u);
        char *bak_path  = posix_join_path(cur_dir, name, nlen);
        char *base_path = posix_join_path(cur_dir, name, nlen - 4u);
        if (bak_path != NULL && base_path != NULL) {
            bool base_valid = validate_full_inkbook_file(base_path, is_ikb);
            if (base_valid) {
                if (unlink(bak_path) == 0) {
                    mutated = true;
                }
            } else if (validate_full_inkbook_file(bak_path, is_ikb)) {
                if (rename(bak_path, base_path) == 0) {
                    mutated = true;
                }
            } else {
                if (unlink(bak_path) == 0) {
                    mutated = true;
                }
            }
        }
        free(bak_path);
        free(base_path);
    }

    if (mutated) {
        int dfd = open(cur_dir, O_RDONLY);
        if (dfd >= 0) {
            (void)fsync(dfd);
            (void)close(dfd);
        }
    }

    vec_free_from(&tmp_names, 0u);
    vec_free_from(&bak_names, 0u);
    return IKB_OK;
}

static ikb_err_t pal_fs_recover_dir(void *ctx, const char *dir_path) {
    (void)ctx;
    if (dir_path == NULL || dir_path[0] == '\0') {
        return IKB_ERR_INVALID_ARG;
    }

    str_vec_t queue;
    memset(&queue, 0, sizeof(queue));
    if (!vec_push_owned(&queue, posix_strdup(dir_path))) {
        return IKB_ERR_NOMEM;
    }

    size_t head = 0u;
    ikb_err_t root_err = IKB_OK;
    while (head < queue.count) {
        char *cur = queue.items[head++];
        ikb_err_t err = recover_single_dir(cur, &queue);
        free(cur);
        queue.items[head - 1u] = NULL;
        if (head == 1u && err != IKB_OK) {
            root_err = err;
            break;
        }
    }
    vec_free_from(&queue, head);
    return root_err;
}

static ikb_err_t pal_fs_list_dir(void *ctx, const char *dir_path,
                                 ibr_fs_dir_cb cb, void *cb_ctx) {
    (void)ctx;
    if (dir_path == NULL || dir_path[0] == '\0' || cb == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        return (errno == ENOENT) ? IKB_ERR_NOT_FOUND : IKB_ERR_IO;
    }

    struct dirent *de = NULL;
    while ((de = readdir(dir)) != NULL) {
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        size_t nlen = strlen(name);
        char *full = posix_join_path(dir_path, name, nlen);
        if (full == NULL) {
            (void)closedir(dir);
            return IKB_ERR_NOMEM;
        }
        bool is_dir = false;
        struct stat lsb;
        if (lstat(full, &lsb) == 0) {
            if (!S_ISLNK(lsb.st_mode) && S_ISDIR(lsb.st_mode)) {
                is_dir = true;
            }
        }
        free(full);

        if (!cb(name, is_dir, cb_ctx)) {
            break;
        }
    }
    (void)closedir(dir);
    return IKB_OK;
}

/* Resolve longest existing ancestor with realpath() and append remaining tail */
static char *canonicalize_best_effort(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return NULL;
    }
    char *direct = realpath(path, NULL);
    if (direct != NULL) {
        return direct;
    }

    char *work = posix_strdup(path);
    if (work == NULL) {
        return NULL;
    }
    size_t len = strlen(work);
    while (len > 1u && work[len - 1u] == '/') {
        work[--len] = '\0';
    }

    char *slash = strrchr(work, '/');
    if (slash != NULL && slash != work) {
        *slash = '\0';
        char *parent_real = realpath(work, NULL);
        const char *tail  = slash + 1;
        if (parent_real != NULL) {
            char *joined = posix_join_path(parent_real, tail, strlen(tail));
            free(parent_real);
            free(work);
            return joined;
        }
    }
    return work;
}

static bool path_has_prefix(const char *cand, const char *root) {
    size_t rlen = strlen(root);
    while (rlen > 1u && root[rlen - 1u] == '/') {
        rlen--;
    }
    size_t clen = strlen(cand);
    while (clen > 1u && cand[clen - 1u] == '/') {
        clen--;
    }
    if (clen < rlen) {
        return false;
    }
    if (memcmp(cand, root, rlen) != 0) {
        return false;
    }
    if (clen == rlen) {
        return true;
    }
    return (rlen == 1u && root[0] == '/') || cand[rlen] == '/';
}

static bool pal_fs_is_subpath(void *ctx, const char *candidate_path, const char *root_dir) {
    (void)ctx;
    if (candidate_path == NULL || root_dir == NULL || root_dir[0] == '\0') {
        return false;
    }
    char *creal = canonicalize_best_effort(candidate_path);
    char *rreal = canonicalize_best_effort(root_dir);
    bool match = false;
    if (creal != NULL && rreal != NULL) {
        match = path_has_prefix(creal, rreal);
    } else {
        match = path_has_prefix(candidate_path, root_dir);
    }
    free(creal);
    free(rreal);
    return match;
}

/* -------------------------------------------------------------------------
 * System callbacks
 * ------------------------------------------------------------------------- */
static int8_t pal_sys_battery(void *ctx) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    pthread_mutex_lock(&p->sys_lock);
    int8_t b = p->battery_pct;
    pthread_mutex_unlock(&p->sys_lock);
    return b;
}

static bool pal_sys_online(void *ctx) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    pthread_mutex_lock(&p->sys_lock);
    bool on = p->net_online;
    pthread_mutex_unlock(&p->sys_lock);
    return on;
}

static void pal_sys_open_net(void *ctx) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)ctx;
    if (p->on_net_setup != NULL) {
        p->on_net_setup(p->on_net_ctx);
    }
}

/* -------------------------------------------------------------------------
 * Public lifecycle & control API
 * ------------------------------------------------------------------------- */
void ibr_pal_posix_cfg_default(ibr_pal_posix_cfg_t *out_cfg, ibr_hw_profile_t profile) {
    if (out_cfg == NULL) {
        return;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->profile         = profile;
    out_cfg->battery_percent = 100;
    out_cfg->network_online  = true;

    if (profile == IBR_PROFILE_S3) {
        out_cfg->custom_width          = 480u;
        out_cfg->custom_height         = 800u;
        out_cfg->custom_gray_levels    = 2u;
        out_cfg->custom_fmt            = IKB_PIX_I1;
        out_cfg->custom_has_touch      = false;
        out_cfg->custom_has_frontlight = false;
    } else {
        /* Default S31 470 profile */
        out_cfg->custom_width          = 684u;
        out_cfg->custom_height         = 1216u;
        out_cfg->custom_gray_levels    = 16u;
        out_cfg->custom_fmt            = IKB_PIX_I4;
        out_cfg->custom_has_touch      = true;
        out_cfg->custom_has_frontlight = true;
    }
}

ikb_err_t ibr_pal_posix_init(ibr_pal_posix_t **out_posix,
                             const ibr_pal_posix_cfg_t *cfg,
                             ibr_pal_t *out_pal) {
    if (out_posix == NULL || out_pal == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_posix = NULL;
    memset(out_pal, 0, sizeof(*out_pal));

    ibr_pal_posix_cfg_t eff;
    if (cfg != NULL) {
        eff = *cfg;
    } else {
        ibr_pal_posix_cfg_default(&eff, IBR_PROFILE_S31);
    }

    ibr_pal_posix_t *p = (ibr_pal_posix_t *)calloc(1u, sizeof(*p));
    if (p == NULL) {
        return IKB_ERR_NOMEM;
    }

    if (eff.profile == IBR_PROFILE_S3) {
        p->caps.width          = (eff.custom_width > 0u) ? eff.custom_width : 480u;
        p->caps.height         = (eff.custom_height > 0u) ? eff.custom_height : 800u;
        p->caps.gray_levels    = 2u;
        p->caps.native_fmt     = IKB_PIX_I1;
        p->caps.has_touch      = false;
        p->caps.has_frontlight = false;
    } else if (eff.profile == IBR_PROFILE_S31) {
        p->caps.width          = (eff.custom_width > 0u) ? eff.custom_width : 684u;
        p->caps.height         = (eff.custom_height > 0u) ? eff.custom_height : 1216u;
        p->caps.gray_levels    = 16u;
        p->caps.native_fmt     = IKB_PIX_I4;
        p->caps.has_touch      = true;
        p->caps.has_frontlight = true;
    } else {
        p->caps.width          = (eff.custom_width > 0u) ? eff.custom_width : 684u;
        p->caps.height         = (eff.custom_height > 0u) ? eff.custom_height : 1216u;
        p->caps.native_fmt     = (eff.custom_fmt == IKB_PIX_I1
                                  || eff.custom_fmt == IKB_PIX_I4
                                  || eff.custom_fmt == IKB_PIX_L8)
                               ? eff.custom_fmt
                               : IKB_PIX_I4;
        p->caps.gray_levels    = (eff.custom_gray_levels > 0u)
                               ? eff.custom_gray_levels
                               : ((p->caps.native_fmt == IKB_PIX_I1) ? 2u : 16u);
        p->caps.has_touch      = eff.custom_has_touch;
        p->caps.has_frontlight = eff.custom_has_frontlight;
    }

    p->fast_quota     = eff.fast_quota_bytes;
    p->large_quota    = eff.large_quota_bytes;
    p->manual_io_mode = eff.manual_io_mode;
    p->battery_pct    = eff.battery_percent;
    p->net_online     = eff.network_online;
    p->on_present     = eff.on_present;
    p->on_present_ctx = eff.on_present_ctx;
    p->on_net_setup   = eff.on_open_network_settings;
    p->on_net_ctx     = eff.on_net_ctx;

    pthread_mutex_init(&p->disp_lock, NULL);
    pthread_mutex_init(&p->mem_lock, NULL);
    pthread_mutex_init(&p->fs_lock, NULL);
    pthread_mutex_init(&p->inject_lock, NULL);
    pthread_mutex_init(&p->task_lock, NULL);
    pthread_cond_init(&p->io_cond, NULL);
    pthread_cond_init(&p->pre_cond, NULL);
    pthread_cond_init(&p->idle_cond, NULL);
    pthread_mutex_init(&p->evt_lock, NULL);
    pthread_cond_init(&p->evt_cond, NULL);
    pthread_mutex_init(&p->sys_lock, NULL);

    if (eff.ui_ttf_path != NULL
        && rd_ttf_font_open_file(&p->ui_ttf, eff.ui_ttf_path, &out_pal->ui_font) == IKB_OK) {
        p->ui_using_ttf = true;
    } else {
        rd_builtin_font_init(&p->ui_builtin, &out_pal->ui_font);
    }

    if (eff.book_ttf_path != NULL
        && rd_ttf_font_open_file(&p->book_ttf, eff.book_ttf_path, &out_pal->book_font) == IKB_OK) {
        p->book_using_ttf = true;
    } else {
        rd_builtin_font_init(&p->book_builtin, &out_pal->book_font);
    }

    rd_stb_image_decoder_init(&out_pal->image_decoder);

    if (pthread_create(&p->io_thread, NULL, io_worker_main, p) != 0) {
        if (p->ui_using_ttf) rd_ttf_font_close(&p->ui_ttf);
        if (p->book_using_ttf) rd_ttf_font_close(&p->book_ttf);
        free(p);
        return IKB_ERR_IO;
    }
    if (pthread_create(&p->pre_thread, NULL, prerender_worker_main, p) != 0) {
        pthread_mutex_lock(&p->task_lock);
        p->shutting_down = true;
        pthread_cond_broadcast(&p->io_cond);
        pthread_mutex_unlock(&p->task_lock);
        (void)pthread_join(p->io_thread, NULL);
        if (p->ui_using_ttf) rd_ttf_font_close(&p->ui_ttf);
        if (p->book_using_ttf) rd_ttf_font_close(&p->book_ttf);
        free(p);
        return IKB_ERR_IO;
    }
    p->threads_started = true;

    out_pal->fast_alloc.alloc          = pal_fast_alloc;
    out_pal->fast_alloc.free           = pal_fast_free;
    out_pal->fast_alloc.ctx            = p;
    out_pal->large_alloc.alloc         = pal_large_alloc;
    out_pal->large_alloc.free          = pal_large_free;
    out_pal->large_alloc.ctx           = p;
    out_pal->large_free_bytes          = pal_large_free_bytes;
    out_pal->mem_ctx                   = p;

    out_pal->display.get_caps          = pal_display_get_caps;
    out_pal->display.present           = pal_display_present;
    out_pal->display.ctx               = p;

    out_pal->input.poll_event          = pal_input_poll_event;
    out_pal->input.wake_ui             = pal_input_wake_ui;
    out_pal->input.ctx                 = p;

    out_pal->task.submit_io            = pal_submit_io;
    out_pal->task.submit_prerender     = pal_submit_prerender;
    out_pal->task.wait_prerender       = pal_wait_prerender;
    out_pal->task.wait_idle            = pal_wait_idle;
    out_pal->task.clock_us             = pal_clock_us;
    out_pal->task.ctx                  = p;

    out_pal->fs.open_read              = pal_fs_open_read;
    out_pal->fs.close_io               = pal_fs_close_io;
    out_pal->fs.detach_all             = pal_fs_detach_all;
    out_pal->fs.reattach_all           = pal_fs_reattach_all;
    out_pal->fs.atomic_write           = pal_fs_atomic_write;
    out_pal->fs.recover_dir            = pal_fs_recover_dir;
    out_pal->fs.list_dir               = pal_fs_list_dir;
    out_pal->fs.is_subpath             = pal_fs_is_subpath;
    out_pal->fs.ctx                    = p;

    out_pal->sys.battery_percent       = pal_sys_battery;
    out_pal->sys.network_online        = pal_sys_online;
    out_pal->sys.open_network_settings = pal_sys_open_net;
    out_pal->sys.ctx                   = p;

    *out_posix = p;
    return IKB_OK;
}

void ibr_pal_posix_destroy(ibr_pal_posix_t *p) {
    if (p == NULL) {
        return;
    }

    pthread_mutex_lock(&p->task_lock);
    p->manual_io_mode = false;
    pthread_cond_broadcast(&p->io_cond);
    pthread_cond_broadcast(&p->pre_cond);
    while (p->io_queued > 0u || p->io_running > 0u || p->pre_queued > 0u || p->pre_running > 0u) {
        pthread_cond_wait(&p->idle_cond, &p->task_lock);
    }
    p->shutting_down = true;
    pthread_cond_broadcast(&p->io_cond);
    pthread_cond_broadcast(&p->pre_cond);
    pthread_mutex_unlock(&p->task_lock);

    if (p->threads_started) {
        (void)pthread_join(p->io_thread, NULL);
        (void)pthread_join(p->pre_thread, NULL);
    }

    /* Clean up any unclosed IO handles */
    pthread_mutex_lock(&p->fs_lock);
    ibr_posix_file_t *cur = p->files_head;
    p->files_head = NULL;
    p->registered_count = 0u;
    pthread_mutex_unlock(&p->fs_lock);

    while (cur != NULL) {
        ibr_posix_file_t *next = cur->next;
        if (cur->fp != NULL) {
            (void)fclose(cur->fp);
        }
        pthread_mutex_destroy(&cur->lock);
        free(cur->path);
        free(cur);
        cur = next;
    }

    if (p->ui_using_ttf) {
        rd_ttf_font_close(&p->ui_ttf);
    }
    if (p->book_using_ttf) {
        rd_ttf_font_close(&p->book_ttf);
    }
    free(p->last_fb_buf);

    pthread_mutex_destroy(&p->disp_lock);
    pthread_mutex_destroy(&p->mem_lock);
    pthread_mutex_destroy(&p->fs_lock);
    pthread_mutex_destroy(&p->inject_lock);
    pthread_mutex_destroy(&p->task_lock);
    pthread_cond_destroy(&p->io_cond);
    pthread_cond_destroy(&p->pre_cond);
    pthread_cond_destroy(&p->idle_cond);
    pthread_mutex_destroy(&p->evt_lock);
    pthread_cond_destroy(&p->evt_cond);
    pthread_mutex_destroy(&p->sys_lock);
    free(p);
}

bool ibr_pal_posix_push_event(ibr_pal_posix_t *p, const ibr_event_t *evt) {
    if (p == NULL || evt == NULL) {
        return false;
    }
    pthread_mutex_lock(&p->evt_lock);
    if (p->evt_count >= IBR_EVT_RING_CAP) {
        pthread_mutex_unlock(&p->evt_lock);
        return false;
    }
    uint32_t tail = (p->evt_head + p->evt_count) % IBR_EVT_RING_CAP;
    p->evt_ring[tail] = *evt;
    p->evt_count++;
    pthread_cond_broadcast(&p->evt_cond);
    pthread_mutex_unlock(&p->evt_lock);
    return true;
}

bool ibr_pal_posix_push_key(ibr_pal_posix_t *p, ibr_key_t key) {
    ibr_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = IBR_EVT_KEY;
    ev.key  = key;
    return ibr_pal_posix_push_event(p, &ev);
}

bool ibr_pal_posix_push_tap(ibr_pal_posix_t *p, int16_t x, int16_t y) {
    ibr_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = IBR_EVT_TAP;
    ev.x    = x;
    ev.y    = y;
    return ibr_pal_posix_push_event(p, &ev);
}

void ibr_pal_posix_set_battery(ibr_pal_posix_t *p, int8_t percent) {
    if (p == NULL) {
        return;
    }
    pthread_mutex_lock(&p->sys_lock);
    p->battery_pct = percent;
    pthread_mutex_unlock(&p->sys_lock);
}

void ibr_pal_posix_set_online(ibr_pal_posix_t *p, bool online) {
    if (p == NULL) {
        return;
    }
    pthread_mutex_lock(&p->sys_lock);
    p->net_online = online;
    pthread_mutex_unlock(&p->sys_lock);
}

bool ibr_pal_posix_get_last_frame(const ibr_pal_posix_t *p_const,
                                  rd_fb_t *out_fb,
                                  ibr_waveform_t *out_wave,
                                  uint32_t *out_present_count) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)(uintptr_t)p_const;
    if (p == NULL) {
        return false;
    }
    pthread_mutex_lock(&p->disp_lock);
    bool has = p->has_frame;
    if (has && out_fb != NULL) {
        out_fb->pixels = p->last_fb_buf;
        out_fb->width  = p->caps.width;
        out_fb->height = p->caps.height;
        out_fb->stride = p->last_fb_stride;
        out_fb->fmt    = p->last_fb_fmt;
    }
    if (out_wave != NULL) {
        *out_wave = p->last_wave;
    }
    if (out_present_count != NULL) {
        *out_present_count = p->present_count;
    }
    pthread_mutex_unlock(&p->disp_lock);
    return has;
}

ikb_err_t ibr_pal_posix_copy_last_frame_l8(const ibr_pal_posix_t *p_const,
                                           uint8_t *dst_l8, size_t dst_cap) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)(uintptr_t)p_const;
    if (p == NULL || dst_l8 == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    size_t need = (size_t)p->caps.width * (size_t)p->caps.height;
    if (dst_cap < need) {
        return IKB_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&p->disp_lock);
    if (!p->has_frame || p->last_fb_buf == NULL) {
        pthread_mutex_unlock(&p->disp_lock);
        return IKB_ERR_NOT_FOUND;
    }
    ikb_err_t err = ikb_pixel_convert(p->last_fb_buf, p->last_fb_stride, p->last_fb_fmt,
                                      dst_l8, p->caps.width, IKB_PIX_L8,
                                      p->caps.width, p->caps.height,
                                      IKB_DITHER_NONE, NULL);
    pthread_mutex_unlock(&p->disp_lock);
    return err;
}

uint32_t ibr_pal_posix_waveform_count(const ibr_pal_posix_t *p_const, ibr_waveform_t wave) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)(uintptr_t)p_const;
    if (p == NULL || (uint32_t)wave >= 3u) {
        return 0u;
    }
    pthread_mutex_lock(&p->disp_lock);
    uint32_t c = p->wave_counts[(uint32_t)wave];
    pthread_mutex_unlock(&p->disp_lock);
    return c;
}

void ibr_pal_posix_mem_stats(const ibr_pal_posix_t *p_const,
                             ibr_pal_mem_stats_t *out_stats) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)(uintptr_t)p_const;
    if (p == NULL || out_stats == NULL) {
        return;
    }
    pthread_mutex_lock(&p->mem_lock);
    out_stats->fast_live_bytes   = p->fast_live_bytes;
    out_stats->fast_live_blocks  = p->fast_live_blocks;
    out_stats->fast_peak_bytes   = p->fast_peak_bytes;
    out_stats->large_live_bytes  = p->large_live_bytes;
    out_stats->large_live_blocks = p->large_live_blocks;
    out_stats->large_peak_bytes  = p->large_peak_bytes;
    out_stats->large_quota_bytes = p->large_quota;
    out_stats->large_oom_count   = p->large_oom_count;
    pthread_mutex_unlock(&p->mem_lock);
}

void ibr_pal_posix_set_large_quota(ibr_pal_posix_t *p, size_t quota_bytes) {
    if (p == NULL) {
        return;
    }
    pthread_mutex_lock(&p->mem_lock);
    p->large_quota = quota_bytes;
    pthread_mutex_unlock(&p->mem_lock);
}

size_t ibr_pal_posix_open_file_count(const ibr_pal_posix_t *p_const) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)(uintptr_t)p_const;
    if (p == NULL) {
        return 0u;
    }
    size_t open_cnt = 0u;
    pthread_mutex_lock(&p->fs_lock);
    for (ibr_posix_file_t *f = p->files_head; f != NULL; f = f->next) {
        pthread_mutex_lock(&f->lock);
        if (f->fp != NULL && !f->detached) {
            open_cnt++;
        }
        pthread_mutex_unlock(&f->lock);
    }
    pthread_mutex_unlock(&p->fs_lock);
    return open_cnt;
}

size_t ibr_pal_posix_registered_io_count(const ibr_pal_posix_t *p_const) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)(uintptr_t)p_const;
    if (p == NULL) {
        return 0u;
    }
    pthread_mutex_lock(&p->fs_lock);
    size_t cnt = p->registered_count;
    pthread_mutex_unlock(&p->fs_lock);
    return cnt;
}

void ibr_pal_posix_inject_io_error(ibr_pal_posix_t *p, size_t fail_next_reads) {
    if (p == NULL) {
        return;
    }
    pthread_mutex_lock(&p->inject_lock);
    p->io_err_remaining = fail_next_reads;
    pthread_mutex_unlock(&p->inject_lock);
}

void ibr_pal_posix_set_manual_io(ibr_pal_posix_t *p, bool manual) {
    if (p == NULL) {
        return;
    }
    pthread_mutex_lock(&p->task_lock);
    p->manual_io_mode = manual;
    if (!manual && p->io_queued > 0u) {
        pthread_cond_signal(&p->io_cond);
    } else if (manual && p->io_running == 0u && p->pre_queued == 0u && p->pre_running == 0u) {
        pthread_cond_broadcast(&p->idle_cond);
    }
    pthread_mutex_unlock(&p->task_lock);
}

size_t ibr_pal_posix_pending_io_count(const ibr_pal_posix_t *p_const) {
    ibr_pal_posix_t *p = (ibr_pal_posix_t *)(uintptr_t)p_const;
    if (p == NULL) {
        return 0u;
    }
    pthread_mutex_lock(&p->task_lock);
    size_t cnt = p->io_queued;
    pthread_mutex_unlock(&p->task_lock);
    return cnt;
}

bool ibr_pal_posix_step_io_at(ibr_pal_posix_t *p, size_t queue_index) {
    if (p == NULL) {
        return false;
    }
    pthread_mutex_lock(&p->task_lock);
    if (queue_index >= p->io_queued || p->io_head == NULL) {
        pthread_mutex_unlock(&p->task_lock);
        return false;
    }

    ibr_task_node_t *prev = NULL;
    ibr_task_node_t *cur  = p->io_head;
    for (size_t i = 0u; i < queue_index; i++) {
        prev = cur;
        cur  = cur->next;
    }
    if (prev != NULL) {
        prev->next = cur->next;
    } else {
        p->io_head = cur->next;
    }
    if (p->io_tail == cur) {
        p->io_tail = prev;
    }
    p->io_queued--;
    p->io_running++;
    pthread_mutex_unlock(&p->task_lock);

    cur->fn(cur->arg);
    free(cur);

    pthread_mutex_lock(&p->task_lock);
    p->io_running--;
    if (p->io_running == 0u && (p->manual_io_mode || p->io_queued == 0u)
        && p->pre_queued == 0u && p->pre_running == 0u) {
        pthread_cond_broadcast(&p->idle_cond);
    }
    pthread_mutex_unlock(&p->task_lock);
    return true;
}

bool ibr_pal_posix_step_io(ibr_pal_posix_t *p) {
    return ibr_pal_posix_step_io_at(p, 0u);
}
