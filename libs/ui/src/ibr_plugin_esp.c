#include "ibr_ui/ibr_plugin.h"

#if defined(ESP_PLATFORM)
ikb_err_t ibr_plugin_load(const char *so_path, ibr_plugin_t *out_plugin) {
    (void)so_path;
    if (out_plugin != NULL) {
        out_plugin->dl_handle = NULL;
        out_plugin->provider  = NULL;
    }
    return IKB_ERR_UNSUPPORTED;
}

void ibr_plugin_unload(ibr_plugin_t *plugin) {
    if (plugin != NULL) {
        plugin->dl_handle = NULL;
        plugin->provider  = NULL;
    }
}
#else
typedef int ibr_plugin_esp_nonempty_tu_t;
#endif
