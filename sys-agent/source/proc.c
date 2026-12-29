#include "proc.h"
#include "input.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static bool g_pmdmnt_ok = false;
static bool g_pmshell_ok = false;
static bool g_pminfo_ok = false;

static void sleep_ms(u32 ms)
{
    if (ms > 0)
        svcSleepThread((u64)ms * 1000000ULL);
}

bool agent_proc_init(void)
{
    if (!g_pmdmnt_ok && R_SUCCEEDED(pmdmntInitialize()))
        g_pmdmnt_ok = true;
    if (!g_pmshell_ok && R_SUCCEEDED(pmshellInitialize()))
        g_pmshell_ok = true;
    if (!g_pminfo_ok && R_SUCCEEDED(pminfoInitialize()))
        g_pminfo_ok = true;

    return g_pmdmnt_ok || g_pmshell_ok;
}

void agent_proc_exit(void)
{
    if (g_pminfo_ok)  { pminfoExit();  g_pminfo_ok = false; }
    if (g_pmshell_ok) { pmshellExit(); g_pmshell_ok = false; }
    if (g_pmdmnt_ok)  { pmdmntExit();  g_pmdmnt_ok = false; }
}

bool agent_proc_is_ready(void)
{
    return g_pmdmnt_ok && g_pmshell_ok;
}

bool agent_proc_get_active(u64* out_pid, u64* out_program_id)
{
    if (out_pid) *out_pid = 0;
    if (out_program_id) *out_program_id = 0;

    u64 pid = 0;
    Result rc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    if (g_pmdmnt_ok)
        rc = pmdmntGetApplicationProcessId(&pid);
    if ((R_FAILED(rc) || pid == 0) && g_pmshell_ok)
        rc = pmshellGetApplicationProcessIdForShell(&pid);

    if (R_FAILED(rc) || pid == 0)
        return false;

    u64 tid = 0;
    if (g_pminfo_ok)
        (void)pminfoGetProgramId(&tid, pid);
    if (tid == 0 && g_pmdmnt_ok)
        (void)pmdmntGetProgramId(&tid, pid);

    if (out_pid) *out_pid = pid;
    if (out_program_id) *out_program_id = tid;
    return true;
}

Result agent_proc_kill_active(u64* out_killed_pid, bool* out_was_running, bool dismiss_dialog, bool keep_attached)
{
    if (out_killed_pid) *out_killed_pid = 0;
    if (out_was_running) *out_was_running = false;

    u64 pid = 0, tid = 0;
    if (!agent_proc_get_active(&pid, &tid))
        return 0;

    if (out_was_running) *out_was_running = true;
    if (out_killed_pid) *out_killed_pid = pid;

    if (!g_pmshell_ok)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    bool was_attached = agent_input_is_attached();

    Result rc = pmshellTerminateProcess(pid);
    if (R_FAILED(rc) && tid != 0)
        rc = pmshellTerminateProgram(tid);

    if (R_SUCCEEDED(rc))
    {
        /* Wait up to 4 seconds for the process to disappear */
        for (int i = 0; i < 40; ++i)
        {
            u64 cur_pid = 0;
            if (!agent_proc_get_active(&cur_pid, NULL) || cur_pid != pid)
                break;
            sleep_ms(100);
        }

        /* Auto-dismiss Horizon OS's "The software was closed because an error occurred." dialog */
        if (dismiss_dialog && agent_input_is_ready())
        {
            sleep_ms(850);
            (void)agent_input_click(HidNpadButton_A, 100, 350);
            if (!keep_attached && !was_attached)
                agent_input_detach();
        }
    }

    return rc;
}

Result agent_proc_close_graceful(u32 timeout_ms, bool keep_attached, u64* out_closed_pid, bool* out_was_running, bool* out_used_force)
{
    if (out_closed_pid) *out_closed_pid = 0;
    if (out_was_running) *out_was_running = false;
    if (out_used_force) *out_used_force = false;

    u64 pid = 0, tid = 0;
    if (!agent_proc_get_active(&pid, &tid))
        return 0;

    if (out_was_running) *out_was_running = true;
    if (out_closed_pid) *out_closed_pid = pid;

    if (timeout_ms == 0) timeout_ms = 8000;
    if (timeout_ms > 20000) timeout_ms = 20000;

    bool was_attached = agent_input_is_attached();

    if (agent_input_is_ready() && R_SUCCEEDED(agent_input_attach()))
    {
        /* HOME -> wait 1.4s for heavy apps/recomps to suspend cleanly to Home menu -> X -> A */
        (void)agent_input_click(HiddbgNpadButton_Home, 120, 1400);
        (void)agent_input_click(HidNpadButton_X, 120, 700);
        (void)agent_input_click(HidNpadButton_A, 120, 500);

        u32 waited = 0;
        bool retried = false;
        while (waited < timeout_ms)
        {
            u64 cur_pid = 0;
            if (!agent_proc_get_active(&cur_pid, NULL) || cur_pid != pid)
            {
                if (!keep_attached && !was_attached)
                    agent_input_detach();
                return 0;
            }

            /* If still running after 2.5s (e.g. Home took extra time), retry X -> A once */
            if (!retried && waited >= 2500)
            {
                retried = true;
                (void)agent_input_click(HidNpadButton_X, 120, 700);
                (void)agent_input_click(HidNpadButton_A, 120, 500);
                waited += 1440;
                continue;
            }

            sleep_ms(150);
            waited += 150;
        }
    }

    /* Timed out (frozen/unresponsive app) or input unavailable: fall back to hard kill + auto-dismiss */
    if (out_used_force) *out_used_force = true;
    u64 dummy_pid = 0;
    bool dummy_run = false;
    Result rc = agent_proc_kill_active(&dummy_pid, &dummy_run, true, keep_attached || was_attached);
    if (!keep_attached && !was_attached)
        agent_input_detach();
    return rc;
}

Result agent_proc_relaunch(bool user_select, u32 wait_ms, bool force_kill, u64* out_pid, u64* out_program_id)
{
    if (out_pid) *out_pid = 0;
    if (out_program_id) *out_program_id = 0;
    if (wait_ms == 0) wait_ms = 5000;
    if (wait_ms > 20000) wait_ms = 20000;

    /* 1. Close currently running app gracefully (HOME -> X -> A) so logs/saves flush and no
     *    error dialog appears; falls back to hard kill automatically if the app is frozen. */
    u64 closed_pid = 0;
    bool was_running = false;
    bool used_force = false;
    if (force_kill)
        (void)agent_proc_kill_active(&closed_pid, &was_running, true, true);
    else
        (void)agent_proc_close_graceful(8000, true, &closed_pid, &was_running, &used_force);

    /* Brief settle on Home menu */
    sleep_ms(450);

    Result rc = agent_input_attach();
    if (R_FAILED(rc))
        return rc;

    /* Launch leftmost icon (e.g. Agent Runner forwarder) */
    rc = agent_input_click(HidNpadButton_A, 100, 900);
    if (R_FAILED(rc))
        return rc;

    /* If app didn't start yet (e.g. user selection prompt), press A once more */
    if (!agent_proc_get_active(out_pid, out_program_id))
    {
        if (user_select)
        {
            (void)agent_input_click(HidNpadButton_A, 100, 900);
        }
        else
        {
            sleep_ms(500);
            if (!agent_proc_get_active(out_pid, out_program_id))
                (void)agent_input_click(HidNpadButton_A, 100, 900);
        }
    }

    /* Poll until the launched application registers its PID */
    u32 waited = 0;
    while (waited < wait_ms)
    {
        if (agent_proc_get_active(out_pid, out_program_id))
            return 0;
        sleep_ms(150);
        waited += 150;
    }

    return 0;
}

static void scan_crash_dir(const char* dir_path, char* best_path, size_t best_cap, time_t* best_mtime)
{
    DIR* dp = opendir(dir_path);
    if (!dp)
        return;

    struct dirent* ent;
    char full[384];
    while ((ent = readdir(dp)) != NULL)
    {
        size_t nlen = strlen(ent->d_name);
        if (nlen < 5 || strcmp(ent->d_name + nlen - 4, ".log") != 0)
            continue;

        int rc = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (rc < 0 || (size_t)rc >= sizeof(full))
            continue;

        struct stat st;
        if (stat(full, &st) == 0 && st.st_mtime >= *best_mtime)
        {
            *best_mtime = st.st_mtime;
            snprintf(best_path, best_cap, "%s", full);
        }
    }

    closedir(dp);
}

bool agent_proc_find_latest_crash(char* out_path, size_t out_cap, time_t* out_mtime)
{
    if (!out_path || out_cap == 0)
        return false;

    out_path[0] = '\0';
    time_t best_mtime = 0;
    scan_crash_dir("/atmosphere/crash_reports", out_path, out_cap, &best_mtime);
    scan_crash_dir("/atmosphere/fatal_reports", out_path, out_cap, &best_mtime);

    if (out_mtime)
        *out_mtime = best_mtime;
    return out_path[0] != '\0';
}
