#ifndef IBR_LOCAL_PROVIDER_H
#define IBR_LOCAL_PROVIDER_H

#include "ibr_ui/ibr_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Built-in Local `.ikb` Bookshelf Provider (`local_provider`)
 *
 * - Recursively scans `host->books_dir` for `*.ikb` files via `pal->fs.list_dir`
 * - Strictly ignores `*.ikc` fragments and skips `host->cache_dir`
 * - Reads 96B IKB1 header + streaming zero-heap metadata + cover thumbnail
 *   (~3 `read_at` calls per book; never loads TOC or chapter text during scan)
 * - Persists `(chapter_uid, text_offset)` anchor in `<book_path>.pos` via
 *   `pal->fs.atomic_write` and provides multi-level TOC navigation
 * ------------------------------------------------------------------------- */
typedef enum {
    IBR_LOCAL_ACT_RESCAN = 1,
    IBR_LOCAL_ACT_TOC    = 2,
    IBR_LOCAL_ACT_SHELF  = 3
} ibr_local_action_id_t;

const ibr_provider_t *ibr_local_provider_get(void);

/* Optional programmatic inspection & rescan helpers */
ikb_err_t   ibr_local_provider_rescan(void *provider_ctx);
uint32_t    ibr_local_provider_book_count(const void *provider_ctx);
const char *ibr_local_provider_book_path(const void *provider_ctx, uint32_t index);
const char *ibr_local_provider_book_title(const void *provider_ctx, uint32_t index);

#ifdef __cplusplus
}
#endif

#endif /* IBR_LOCAL_PROVIDER_H */
