#define NX_SERVICE_ASSUME_NON_DOMAIN
#include "oc.h"

#include <string.h>
#include <switch.h>

#define SYSCLK_IPC_SERVICE_NAME "sys:clk"
#define SYSCLK_IPC_API_VERSION  4

enum {
    SysClkIpcCmd_GetApiVersion     = 0,
    SysClkIpcCmd_GetCurrentContext = 2,
    SysClkIpcCmd_SetEnabled        = 7,
    SysClkIpcCmd_SetOverride       = 8,
};

typedef struct {
    uint32_t module;
    uint32_t hz;
} SysClkSetOverrideArgs;

/* Matches retronx-team/sys-clk API v4 SysClkContext layout on AArch64 */
typedef struct {
    uint8_t  enabled;
    uint64_t applicationId;
    uint32_t profile;
    uint32_t freqs[3];
    uint32_t realFreqs[3];
    uint32_t overrideFreqs[3];
    uint32_t temps[3];
    int32_t  power[2];
    uint32_t ramLoad[2];
} SysClkContextV4;

static bool sysclk_service_is_registered(void)
{
    Handle handle = INVALID_HANDLE;
    SmServiceName name = smEncodeName(SYSCLK_IPC_SERVICE_NAME);
    Result rc = smRegisterService(&handle, name, false, 1);
    if (R_SUCCEEDED(rc))
    {
        /* Not running — immediately unregister our probe handle */
        svcCloseHandle(handle);
        (void)smUnregisterService(name);
        return false;
    }
    return true;
}

void agent_oc_reset(bool check_home_oc, AgentOcResetResult* out_res)
{
    AgentOcResetResult res;
    memset(&res, 0, sizeof(res));

    if (R_FAILED(smInitialize()))
    {
        if (out_res) *out_res = res;
        return;
    }

    if (!sysclk_service_is_registered())
    {
        smExit();
        if (out_res) *out_res = res;
        return;
    }

    Service srv;
    memset(&srv, 0, sizeof(srv));
    if (R_SUCCEEDED(smGetService(&srv, SYSCLK_IPC_SERVICE_NAME)))
    {
        res.sysclk_running = true;

        u32 api_ver = 0;
        if (R_SUCCEEDED(serviceDispatchOut(&srv, SysClkIpcCmd_GetApiVersion, api_ver)))
            res.api_version = api_ver;

        /* 1. Clear temporary CPU (0), GPU (1), and MEM (2) overrides */
        bool any_ok = false;
        for (u32 mod = 0; mod < 3; ++mod)
        {
            SysClkSetOverrideArgs args = { .module = mod, .hz = 0 };
            if (R_SUCCEEDED(serviceDispatchIn(&srv, SysClkIpcCmd_SetOverride, args)))
                any_ok = true;
        }
        res.overrides_cleared = any_ok;

        /* 2. If requested and API v4 matches, verify whether Home Menu still has an active OC */
        if (check_home_oc && res.api_version == SYSCLK_IPC_API_VERSION)
        {
            /* Give sys-clk's polling loop (~500ms) a moment to apply cleared overrides / Home Menu profile */
            svcSleepThread(550000000ULL);

            SysClkContextV4 ctx;
            memset(&ctx, 0, sizeof(ctx));
            if (R_SUCCEEDED(serviceDispatchOut(&srv, SysClkIpcCmd_GetCurrentContext, ctx)))
            {
                bool active_oc = (ctx.enabled != 0) &&
                                 (ctx.freqs[0] != 0 || ctx.freqs[1] != 0 || ctx.freqs[2] != 0 ||
                                  ctx.overrideFreqs[0] != 0 || ctx.overrideFreqs[1] != 0 || ctx.overrideFreqs[2] != 0);
                if (active_oc)
                {
                    res.home_oc_detected = true;
                    u8 disable_flag = 0;
                    if (R_SUCCEEDED(serviceDispatchIn(&srv, SysClkIpcCmd_SetEnabled, disable_flag)))
                        res.sysclk_disabled = true;
                }
            }
        }

        serviceClose(&srv);
    }

    smExit();

    if (out_res) *out_res = res;
}
