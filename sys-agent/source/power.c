#include "power.h"

#include <string.h>

/* Unique arbitrary PM module ID ("AG" = sys-agent) */
#define AGENT_PSC_MODULE_ID ((PscPmModuleId)0x4147)

static PscPmModule g_pm_module;
static PscPmState  g_pending_state;
static bool        g_pm_initialized = false;

bool agent_power_init(void)
{
    if (g_pm_initialized)
        return true;

    if (R_FAILED(pscmInitialize()))
        return false;

    /* Depend on Fs so PSC notifies us early on sleep (before Fs/Bsd suspend)
     * and late on wake (after Fs/Bsd resume). */
    static const u32 deps[] = { PscPmModuleId_Fs };
    Result rc = pscmGetPmModule(&g_pm_module, AGENT_PSC_MODULE_ID,
                                deps, sizeof(deps) / sizeof(deps[0]), true);
    if (R_FAILED(rc))
    {
        pscmExit();
        return false;
    }

    g_pm_initialized = true;
    return true;
}

void agent_power_exit(void)
{
    if (!g_pm_initialized)
        return;

    (void)pscPmModuleFinalize(&g_pm_module);
    pscPmModuleClose(&g_pm_module);
    eventClose(&g_pm_module.event);
    pscmExit();
    g_pm_initialized = false;
}

static AgentPowerEvent fetch_pending_request(void)
{
    u32 flags = 0;
    if (R_FAILED(pscPmModuleGetRequest(&g_pm_module, &g_pending_state, &flags)))
        return AgentPowerEvent_None;

    switch (g_pending_state)
    {
        case PscPmState_ReadySleep:
        case PscPmState_ReadySleepCritical:
        case PscPmState_ReadyShutdown:
            return AgentPowerEvent_Sleep;

        case PscPmState_ReadyAwaken:
        case PscPmState_ReadyAwakenCritical:
        case PscPmState_Awake:
        default:
            return AgentPowerEvent_Wake;
    }
}

AgentPowerEvent agent_power_poll(void)
{
    if (!g_pm_initialized)
        return AgentPowerEvent_None;

    if (R_FAILED(eventWait(&g_pm_module.event, 0)))
        return AgentPowerEvent_None;

    return fetch_pending_request();
}

AgentPowerEvent agent_power_wait(u64 timeout_ns)
{
    if (!g_pm_initialized)
    {
        if (timeout_ns != UINT64_MAX && timeout_ns > 0)
            svcSleepThread(timeout_ns);
        return AgentPowerEvent_None;
    }

    if (R_FAILED(eventWait(&g_pm_module.event, timeout_ns)))
        return AgentPowerEvent_None;

    return fetch_pending_request();
}

void agent_power_ack(void)
{
    if (g_pm_initialized)
        (void)pscPmModuleAcknowledge(&g_pm_module, g_pending_state);
}
