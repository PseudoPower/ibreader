#ifndef IBR_PLUGIN_H
#define IBR_PLUGIN_H

#include "ibr_ui/ibr_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Dynamic `.so` / `.dylib` Content Provider Plugin Loader
 *
 * Supported on POSIX (Linux / Raspberry Pi / macOS) via `dlopen`.
 * Returns `IKB_ERR_UNSUPPORTED` on MCU (`ESP_PLATFORM`).
 *
 * Teardown rule (docs/architecture.md §4):
 *   Call `ibr_shell_remove_provider(shell, plugin.provider)` (which drains
 *   active background tasks and calls `provider->shutdown`) BEFORE calling
 *   `ibr_plugin_unload(&plugin)`!
 * ------------------------------------------------------------------------- */
typedef struct {
    void                 *dl_handle;
    const ibr_provider_t *provider;
} ibr_plugin_t;

ikb_err_t ibr_plugin_load(const char *so_path, ibr_plugin_t *out_plugin);
void      ibr_plugin_unload(ibr_plugin_t *plugin);

#ifdef __cplusplus
}
#endif

#endif /* IBR_PLUGIN_H */
