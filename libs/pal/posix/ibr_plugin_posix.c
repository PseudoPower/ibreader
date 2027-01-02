#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1

#include "ibr_ui/ibr_plugin.h"

#include <dlfcn.h>
#include <string.h>

ikb_err_t ibr_plugin_load(const char *so_path, ibr_plugin_t *out_plugin) {
    if (so_path == NULL || so_path[0] == '\0' || out_plugin == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    memset(out_plugin, 0, sizeof(*out_plugin));

    int dl_flags = RTLD_NOW | RTLD_LOCAL;
#if defined(__SANITIZE_ADDRESS__) && defined(RTLD_NODELETE)
    /* Keep ASan global descriptors mapped across dlclose so macOS dyld + ASan
     * error/leak symbolization never dereferences unmapped __asan_global metadata. */
    dl_flags |= RTLD_NODELETE;
#elif defined(__has_feature) && defined(RTLD_NODELETE)
#if __has_feature(address_sanitizer)
    dl_flags |= RTLD_NODELETE;
#endif
#endif
    void *dl = dlopen(so_path, dl_flags);
    if (dl == NULL) {
        return IKB_ERR_IO;
    }

    void *sym = dlsym(dl, IBR_PLUGIN_ENTRY_SYMBOL);
    if (sym == NULL) {
        (void)dlclose(dl);
        return IKB_ERR_FORMAT;
    }

    ibr_plugin_entry_fn entry_fn = NULL;
    memcpy(&entry_fn, &sym, sizeof(entry_fn));
    const ibr_provider_t *prov = (entry_fn != NULL) ? entry_fn() : NULL;
    ikb_err_t abi_err = ibr_provider_validate_abi(prov);
    if (abi_err != IKB_OK) {
        (void)dlclose(dl);
        return abi_err;
    }

    out_plugin->dl_handle = dl;
    out_plugin->provider  = prov;
    return IKB_OK;
}

void ibr_plugin_unload(ibr_plugin_t *plugin) {
    if (plugin == NULL) {
        return;
    }
    if (plugin->dl_handle != NULL) {
        (void)dlclose(plugin->dl_handle);
    }
    memset(plugin, 0, sizeof(*plugin));
}
