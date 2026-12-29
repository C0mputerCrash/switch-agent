#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <switch.h>

bool agent_proc_init(void);
void agent_proc_exit(void);
bool agent_proc_is_ready(void);

/* Query foreground application process ID and program ID. Returns true if an app is running. */
bool agent_proc_get_active(u64* out_pid, u64* out_program_id);

/* Terminate current foreground application (returns 0 if killed or nothing running).
 * If dismiss_dialog is true, waits for Horizon's "Software was closed" popup and clicks A.
 * If keep_attached is false and controller was not attached beforehand, detaches after dismissing. */
Result agent_proc_kill_active(u64* out_killed_pid, bool* out_was_running, bool dismiss_dialog, bool keep_attached);

/* Gracefully close current foreground application via HOME -> X -> A, waiting up to timeout_ms
 * for the process to exit cleanly before falling back to hard kill.
 * out_used_force is set true if fallback hard-kill was needed. */
Result agent_proc_close_graceful(u32 timeout_ms, bool keep_attached, u64* out_closed_pid, bool* out_was_running, bool* out_used_force);

/* Close foreground app (gracefully via HOME->X->A by default, or hard kill if force_kill is true),
 * settle in Home menu, and press A (optionally twice for user select) to relaunch the leftmost icon. */
Result agent_proc_relaunch(bool user_select, u32 wait_ms, bool force_kill, u64* out_pid, u64* out_program_id);

/* Find the newest .log file in /atmosphere/crash_reports or /atmosphere/fatal_reports. */
bool agent_proc_find_latest_crash(char* out_path, size_t out_cap, time_t* out_mtime);
