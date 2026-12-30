#ifndef IBR_PROVIDER_H
#define IBR_PROVIDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ibr_pal/ibr_pal.h"
#include "reader/rd_session.h"
#include "reader/rd_source.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Content Provider & Dual-Mode Plugin VTable (IBR_PROVIDER_API_V2)
 *
 * Powers BOTH deployment shapes from the exact same provider implementation:
 *   1) Turnkey single-purpose app (e.g. standalone `weread-app` booting
 *      straight into `weread_provider` with zero plugin configuration);
 *   2) Extensible multi-source `ibreader` (built-in `local_provider` plus
 *      compile-time XIP static plugins on ESP32 or dlopen `.so` plugins on
 *      Raspberry Pi / Linux / macOS).
 *
 * ABI evolution rules:
 *   - `IBR_PROVIDER_API_V1` (1u) is preserved as a constant for recognition.
 *     Two historical V1 host layouts exist (`5b51227` 64 B and `f6c91c5` 72 B)
 *     that cannot be distinguished by version alone, so V2 hosts fail-closed
 *     and reject all V1 providers BEFORE calling `init`.
 *   - All V1 prefix fields of `ibr_provider_t` (`id` through `on_poll`) stay
 *     frozen in exact offset order so legacy V1 hosts can safely inspect
 *     `api_version` and reject V2 plugins pre-`init` with `IKB_ERR_UNSUPPORTED`.
 * ------------------------------------------------------------------------- */
#define IBR_PROVIDER_API_V1 1u
#define IBR_PROVIDER_API_V2 2u

typedef enum {
    IBR_VIEW_LIST   = 0, /* Paged shelf (with covers) or compact catalog/TOC list */
    IBR_VIEW_MODAL  = 1, /* QR login, progress bar, or sync conflict confirmation */
    IBR_VIEW_SHEET  = 2, /* Action / settings drawer */
    IBR_VIEW_READER = 3  /* Full-screen ibreader rd_session reading canvas */
} ibr_view_kind_t;

typedef struct {
    const char        *title;
    const char        *subtitle;
    const char        *meta_right;
    const char        *badge;
    uint8_t            indent_level;
    const rd_bitmap_t *cover; /* optional borrowed L8 thumbnail */
} ibr_list_item_t;

typedef struct {
    uint32_t    action_id;
    const char *label;
    bool        selected;
} ibr_action_item_t;

typedef struct {
    const char              *heading;
    const char              *status_text;
    uint32_t                 item_count;
    bool                     with_covers; /* true: ~5 rows/page; false: ~10 rows/page */
    bool                   (*get_item)(void *provider_ctx, uint32_t index,
                                       ibr_list_item_t *out_item);
    const ibr_action_item_t *toolbar_actions;
    uint8_t                  toolbar_count;
} ibr_list_view_t;

typedef struct {
    const char              *title;
    const char              *body;
    const rd_bitmap_t       *center_image; /* e.g. WeRead login QR code */
    int32_t                  progress_permille; /* < 0: hidden; 0..1000: bar */
    const ibr_action_item_t *buttons;
    uint8_t                  button_count;
} ibr_modal_view_t;

/* Hooks invoked by the shared ibreader reading engine during active reading.
 * Every time a new document opens (including closing and reopening the same
 * book), the host assigns a fresh monotonic `doc_generation` (1, 2, 3, ...)
 * and delivers it via `on_doc_opened` BEFORE `rd_session_open` queries the
 * source or triggers `on_missing_chapter`. */
typedef struct {
    void (*on_doc_opened)(void *doc_ctx, uint64_t doc_generation);
    void (*on_position_changed)(void *doc_ctx, uint32_t chapter_index,
                                rd_position_t pos, uint32_t page_index,
                                uint32_t page_count, uint32_t reading_delta_sec);
    void (*on_missing_chapter)(void *doc_ctx, uint32_t chapter_index,
                               uint32_t chapter_uid);
    void (*on_prefetch_next)(void *doc_ctx, uint32_t next_chapter_index,
                             uint32_t next_chapter_uid);
    void (*on_chapter_opened)(void *doc_ctx, uint32_t chapter_uid,
                              uint16_t ikc_flags);
    void (*on_close_doc)(void *doc_ctx);
} ibr_doc_hooks_t;

typedef struct {
    rd_source_t              source;
    rd_position_t            initial_pos;
    const char              *book_title;
    const ibr_doc_hooks_t   *hooks;
    void                    *doc_ctx;
    /* Optional provider-side document instance token; changing this value while
     * staying in IBR_VIEW_READER forces the host shell to close the previous
     * rd_session_t and mint a new host `doc_generation`. */
    uint64_t                 doc_generation;
    /* Optional provider-specific actions injected into the reading menu */
    const ibr_action_item_t *menu_actions;
    uint8_t                  menu_action_count;
} ibr_reader_doc_t;

typedef struct {
    ibr_view_kind_t  kind;
    ibr_list_view_t  list;
    ibr_modal_view_t modal;
    ibr_reader_doc_t reader;
} ibr_view_desc_t;

/* Host callbacks & optional directory roots exposed by ibreader shell */
typedef struct {
    uint32_t         api_version; /* IBR_PROVIDER_API_V2 */
    uint32_t         struct_size; /* sizeof(ibr_host_t) */
    const ibr_pal_t *pal;
    const char      *books_dir; /* optional user books directory for local_provider */
    const char      *cache_dir; /* optional provider cache root (skipped by local_provider) */
    void           (*request_redraw)(void *host_ctx);
    uint64_t       (*active_doc_generation)(void *host_ctx);
    ikb_err_t      (*notify_chapter_ready)(void *host_ctx, uint64_t doc_generation,
                                           uint32_t chapter_uid);
    ikb_err_t      (*notify_chapter_updated)(void *host_ctx, uint64_t doc_generation,
                                             uint32_t chapter_uid);
    void            *host_ctx;
    ikb_err_t      (*notify_chapter_ready_at)(void *host_ctx, uint64_t doc_generation,
                                              uint32_t chapter_uid,
                                              uint32_t text_offset);
} ibr_host_t;

typedef struct ibr_provider {
    /* V1 prefix fields & offsets are FROZEN so legacy V1 hosts (`5b51227`,
     * `f6c91c5`) can safely inspect `id`/`display_name`/`api_version`/`init`/
     * `describe_view` and reject V2 plugins pre-`init` with IKB_ERR_UNSUPPORTED. */
    const char *id;           /* e.g. "local", "weread" */
    const char *display_name; /* e.g. "本地书库", "微信读书" */
    uint32_t    api_version;  /* IBR_PROVIDER_API_V2 */

    ikb_err_t (*init)(void **out_ctx, const ibr_host_t *host);
    void      (*suspend)(void *ctx); /* close FILE* & free transient caches on standby */
    void      (*resume)(void *ctx);
    void      (*shutdown)(void *ctx);

    ikb_err_t (*describe_view)(void *ctx, ibr_view_desc_t *out_view);
    ikb_err_t (*on_select_item)(void *ctx, uint32_t index);
    ikb_err_t (*on_action)(void *ctx, uint32_t action_id);
    bool      (*on_back)(void *ctx); /* return true if handled internally */
    void      (*on_poll)(void *ctx); /* called on UI thread after wake_ui() */

    /* V2 additions appended strictly after the frozen V1 prefix */
    uint32_t    struct_size;                  /* sizeof(ibr_provider_t) */
    void      (*prepare_shutdown)(void *ctx); /* optional early cancel hook before quiesce */
} ibr_provider_t;

/* Shared static + dynamic provider ABI validator.
 * Inspects V1-prefix pointers and `api_version == IBR_PROVIDER_API_V2` BEFORE
 * reading `struct_size` so legacy V1 descriptors (`5b51227` / `f6c91c5`) are
 * rejected fail-closed pre-`init` with zero out-of-bounds read. */
static inline ikb_err_t ibr_provider_validate_abi(const ibr_provider_t *prov) {
    if (prov == NULL || prov->id == NULL || prov->display_name == NULL
        || prov->init == NULL || prov->describe_view == NULL) {
        return IKB_ERR_FORMAT;
    }
    if (prov->api_version != IBR_PROVIDER_API_V2) {
        return IKB_ERR_UNSUPPORTED;
    }
    if (prov->struct_size < (uint32_t)sizeof(ibr_provider_t)) {
        return IKB_ERR_UNSUPPORTED;
    }
    return IKB_OK;
}

/* Entry symbol exported by dynamic `.so` plugins on Linux / Raspberry Pi / macOS */
typedef const ibr_provider_t *(*ibr_plugin_entry_fn)(void);
#define IBR_PLUGIN_ENTRY_SYMBOL "ibr_plugin_entry"

#ifdef __cplusplus
}
#endif

#endif /* IBR_PROVIDER_H */
