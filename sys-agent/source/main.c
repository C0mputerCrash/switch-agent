#include "input.h"
#include "power.h"
#include "proc.h"
#include "screen.h"
#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

/*
 * Lean memory budget (~2.0 MiB total sysmodule footprint — FW 20.x friendly):
 * - SocketInitConfig transfer memory:
 *     sb_efficiency * align_4k(tcp_tx_buf_max_size + tcp_rx_buf_max_size)
 *     = 4 * (128 KiB + 128 KiB) = 1.0 MiB (0x100000)
 *   16 KiB initial per-socket buffers -> 30+ sockets easily fit in 1.0 MiB Tmem.
 * - Remaining fake_heap: 768 KiB (0xC0000) -> fits lazy 512 KiB caps:sc JPEG buffer
 *   + 64 KiB streaming upload buffer + newlib/FS overhead.
 * - Total fake_heap: 1.75 MiB (0x1C0000).
 */
#define HEAP_SIZE 0x1C0000

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

static char g_fake_heap[HEAP_SIZE] __attribute__((aligned(0x1000)));
static bool g_socket_ok = false;

void __libnx_initheap(void)
{
    extern char* fake_heap_start;
    extern char* fake_heap_end;
    fake_heap_start = g_fake_heap;
    fake_heap_end   = g_fake_heap + HEAP_SIZE;
}

void __appInit(void)
{
    if (R_FAILED(smInitialize()))
        return;

    SetSysFirmwareVersion fw;
    if (R_SUCCEEDED(setsysInitialize()))
    {
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)))
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        setsysExit();
    }

    if (R_SUCCEEDED(fsInitialize()))
        (void)fsdevMountSdmc();

    (void)timeInitialize();

    static const SocketInitConfig socketInitConfig = {
        .tcp_tx_buf_size     = 0x4000,  /* 16 KiB initial */
        .tcp_rx_buf_size     = 0x4000,  /* 16 KiB initial */
        .tcp_tx_buf_max_size = 0x20000, /* 128 KiB max auto-scale */
        .tcp_rx_buf_max_size = 0x20000, /* 128 KiB max auto-scale */
        .udp_tx_buf_size     = 0,
        .udp_rx_buf_size     = 0,
        .sb_efficiency       = 4,
        .num_bsd_sessions    = 2,
        .bsd_service_type    = BsdServiceType_User,
    };

    if (R_SUCCEEDED(socketInitialize(&socketInitConfig)))
        g_socket_ok = true;

    /* Optional services — best effort, never fatalThrow */
    (void)agent_power_init();
    (void)agent_input_init();
    (void)agent_screen_init();
    (void)agent_proc_init();

    smExit();
}

void __appExit(void)
{
    agent_server_exit();
    agent_proc_exit();
    agent_screen_exit();
    agent_input_exit();
    agent_power_exit();
    if (g_socket_ok)
        socketExit();
    timeExit();
    fsdevUnmountAll();
    fsExit();
}

static uint16_t read_configured_port(void)
{
    FILE* fp = fopen("/config/sys-agent/port.txt", "r");
    if (!fp)
        return SYS_AGENT_DEFAULT_PORT;

    char buf[32] = {0};
    if (fgets(buf, sizeof(buf), fp))
    {
        int p = atoi(buf);
        fclose(fp);
        if (p > 0 && p <= 65535)
            return (uint16_t)p;
        return SYS_AGENT_DEFAULT_PORT;
    }
    fclose(fp);
    return SYS_AGENT_DEFAULT_PORT;
}

static void handle_sleep_until_wake(void)
{
    /* Quiesce all BSD sockets and HDLS work buffer before acknowledging sleep,
     * preventing omm 2165-1001 (PmRequestAborted) during suspend/wake. */
    agent_server_exit();
    agent_input_detach();
    agent_power_ack();

    while (true)
    {
        AgentPowerEvent ev = agent_power_wait(UINT64_MAX);
        if (ev == AgentPowerEvent_None)
            continue;

        agent_power_ack();
        if (ev == AgentPowerEvent_Wake)
            break;
    }
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    if (!g_socket_ok)
    {
        /* Stay idle rather than fatal-crashing Horizon OS, still acking PSC events */
        while (true)
        {
            AgentPowerEvent ev = agent_power_wait(5000000000ULL);
            if (ev != AgentPowerEvent_None)
                agent_power_ack();
        }
    }

    uint16_t port = read_configured_port();

    while (true)
    {
        AgentPowerEvent pre = agent_power_poll();
        if (pre == AgentPowerEvent_Sleep)
        {
            handle_sleep_until_wake();
            continue;
        }
        else if (pre == AgentPowerEvent_Wake)
        {
            agent_power_ack();
        }

        if (agent_server_init(port) == 0)
        {
            bool slept = false;
            while (agent_server_poll())
            {
                AgentPowerEvent ev = agent_power_poll();
                if (ev == AgentPowerEvent_Sleep)
                {
                    handle_sleep_until_wake();
                    slept = true;
                    break;
                }
                else if (ev == AgentPowerEvent_Wake)
                {
                    agent_power_ack();
                }
            }
            agent_server_exit();
            if (!slept)
            {
                AgentPowerEvent ev = agent_power_wait(500000000ULL);
                if (ev == AgentPowerEvent_Sleep)
                    handle_sleep_until_wake();
                else if (ev == AgentPowerEvent_Wake)
                    agent_power_ack();
            }
        }
        else
        {
            /* Wait 500ms before re-binding (e.g. Wi-Fi reconnecting after wake), reacting immediately to PSC */
            AgentPowerEvent ev = agent_power_wait(500000000ULL);
            if (ev == AgentPowerEvent_Sleep)
                handle_sleep_until_wake();
            else if (ev == AgentPowerEvent_Wake)
                agent_power_ack();
        }
    }

    return 0;
}
