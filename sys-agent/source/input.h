#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <switch.h>

bool agent_input_init(void);
void agent_input_exit(void);
bool agent_input_is_ready(void);
bool agent_input_is_attached(void);

Result agent_input_attach(void);
void agent_input_detach(void);
void agent_input_poll_idle(void);

/* Parse button expression like "A+B", "HOME", "ZL+ZR+PLUS" into HidNpadButton/HiddbgNpadButton mask */
u64 agent_input_parse_buttons(const char* expr);

/* Set virtual Pro Controller state (buttons + sticks); if hold_ms > 0, auto-resets to neutral after hold_ms */
Result agent_input_set_state(u64 buttons, s32 lx, s32 ly, s32 rx, s32 ry, u32 hold_ms, u32 wait_ms);

/* Convenience click: press buttons for hold_ms, release, wait wait_ms */
Result agent_input_click(u64 buttons, u32 hold_ms, u32 wait_ms);

/* Single-finger touch tap at (x, y) on 1280x720 touchscreen */
Result agent_input_touch(u32 x, u32 y, u32 hold_ms, u32 wait_ms);

/* Execute newline-delimited action script:
 *   click <BUTTONS> [hold_ms] [wait_ms]
 *   stick <lx> <ly> <rx> <ry> [hold_ms] [wait_ms]
 *   state <BUTTONS> <lx> <ly> <rx> <ry> [hold_ms] [wait_ms]
 *   touch <x> <y> [hold_ms] [wait_ms]
 *   wait <ms>
 *   detach
 */
int agent_input_run_sequence(const char* script);
