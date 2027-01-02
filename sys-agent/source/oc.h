#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool sysclk_running;
    bool overrides_cleared;
    bool home_oc_detected;
    bool sysclk_disabled;
    uint32_t api_version;
} AgentOcResetResult;

/*
 * Best-effort OC reset via sys:clk IPC (ephemeral smInitialize/smExit — holds 0 persistent sm: sessions).
 * 1. Clears any temporary CPU/GPU/MEM frequency overrides (SetOverride(module, 0)).
 * 2. If check_home_oc is true and sys:clk still reports active target frequencies (e.g. a Home Menu
 *    OC profile), disables sys:clk (SetEnabled(false)) so clocks drop back to stock.
 */
void agent_oc_reset(bool check_home_oc, AgentOcResetResult* out_res);
