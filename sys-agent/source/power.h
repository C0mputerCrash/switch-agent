#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <switch.h>

typedef enum {
    AgentPowerEvent_None = 0,
    AgentPowerEvent_Sleep,
    AgentPowerEvent_Wake,
} AgentPowerEvent;

/* Register PSC PM module while sm session is open in __appInit(). */
bool agent_power_init(void);
void agent_power_exit(void);

/* Non-blocking check for a pending PSC state transition. */
AgentPowerEvent agent_power_poll(void);

/* Wait up to timeout_ns (or UINT64_MAX) for a PSC event. */
AgentPowerEvent agent_power_wait(u64 timeout_ns);

/* Acknowledge the last event returned by agent_power_poll/wait. */
void agent_power_ack(void);
