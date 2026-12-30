#include "ibr_ui/ibr_provider.h"

#include <stdint.h>
#include <string.h>

#if defined(_WIN32)
#define ABI_SPY_EXPORT __declspec(dllexport)
#else
#define ABI_SPY_EXPORT __attribute__((visibility("default")))
#endif

static uint32_t g_spy_init_calls = 0u;

static ikb_err_t spy_init(void **out_ctx, const ibr_host_t *host) {
    g_spy_init_calls++;
    if (out_ctx == NULL || host == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
#ifdef IBR_PROVIDER_API_V2
    if (host->api_version < IBR_PROVIDER_API_V2
        || host->struct_size < (uint32_t)sizeof(ibr_host_t)) {
        return IKB_ERR_UNSUPPORTED;
    }
#endif
    *out_ctx = (void *)(uintptr_t)1u;
    return IKB_OK;
}

static void spy_shutdown(void *ctx) {
    (void)ctx;
}

static ikb_err_t spy_describe(void *ctx, ibr_view_desc_t *out_view) {
    (void)ctx;
    if (out_view == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    memset(out_view, 0, sizeof(*out_view));
    out_view->kind         = IBR_VIEW_LIST;
    out_view->list.heading = "AbiSpy";
    return IKB_OK;
}

static const ibr_provider_t k_abi_spy_provider = {
    "abi_spy",
    "ABI Spy Plugin",
#ifdef IBR_PROVIDER_API_V2
    IBR_PROVIDER_API_V2,
#else
    IBR_PROVIDER_API_V1,
#endif
    spy_init,
    NULL,
    NULL,
    spy_shutdown,
    spy_describe,
    NULL,
    NULL,
    NULL,
    NULL
#ifdef IBR_PROVIDER_API_V2
    ,
    (uint32_t)sizeof(ibr_provider_t),
    NULL
#endif
};

ABI_SPY_EXPORT const ibr_provider_t *ibr_plugin_entry(void);
ABI_SPY_EXPORT uint32_t abi_spy_init_calls(void);

const ibr_provider_t *ibr_plugin_entry(void) {
    return &k_abi_spy_provider;
}

uint32_t abi_spy_init_calls(void) {
    return g_spy_init_calls;
}
