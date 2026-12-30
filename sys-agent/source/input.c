#include "input.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* 4 KiB page-aligned TransferMemory backing buffer for hiddbg HDLS */
static u8 g_hdls_workmem[0x1000] __attribute__((aligned(0x1000)));
static HiddbgHdlsSessionId g_hdls_session = {0};
static HiddbgHdlsHandle g_controller_handle = {0};
static bool g_hiddbg_ready = false;
static bool g_hdls_attached = false;
static bool g_controller_attached = false;
static u64 g_last_input_tick = 0;
static bool g_input_neutral = true;

#define AGENT_INPUT_IDLE_DETACH_NS (10ULL * 1000000000ULL)

static void sleep_ms(u32 ms)
{
    if (ms > 0)
        svcSleepThread((u64)ms * 1000000ULL);
}

static s32 clamp_stick(s32 v)
{
    if (v > JOYSTICK_MAX) return JOYSTICK_MAX;
    if (v < JOYSTICK_MIN) return JOYSTICK_MIN;
    return v;
}

bool agent_input_init(void)
{
    if (g_hiddbg_ready)
        return true;

    Result rc = hiddbgInitialize();
    if (R_FAILED(rc))
        return false;

    g_hiddbg_ready = true;
    return true;
}

void agent_input_exit(void)
{
    agent_input_detach();
    if (g_hdls_attached)
    {
        hiddbgReleaseHdlsWorkBuffer(g_hdls_session);
        g_hdls_attached = false;
    }
    if (g_hiddbg_ready)
    {
        hiddbgExit();
        g_hiddbg_ready = false;
    }
}

bool agent_input_is_ready(void)
{
    return g_hiddbg_ready;
}

bool agent_input_is_attached(void)
{
    if (!g_controller_attached || !g_hdls_attached)
        return false;

    bool attached = false;
    if (R_SUCCEEDED(hiddbgIsHdlsVirtualDeviceAttached(g_hdls_session, g_controller_handle, &attached)))
    {
        if (!attached)
            g_controller_attached = false;
    }
    return g_controller_attached;
}

Result agent_input_attach(void)
{
    if (!g_hiddbg_ready && !agent_input_init())
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    if (!g_hdls_attached)
    {
        memset(g_hdls_workmem, 0, sizeof(g_hdls_workmem));
        Result rc = hiddbgAttachHdlsWorkBuffer(&g_hdls_session, g_hdls_workmem, sizeof(g_hdls_workmem));
        if (R_FAILED(rc))
            return rc;
        g_hdls_attached = true;
    }

    if (agent_input_is_attached())
        return 0;

    HiddbgHdlsDeviceInfo device;
    memset(&device, 0, sizeof(device));
    device.deviceType = HidDeviceType_FullKey3;
    device.npadInterfaceType = HidNpadInterfaceType_Bluetooth;
    device.singleColorBody = 0xFF2D2D2D;
    device.singleColorButtons = 0xFFE6E6E6;
    device.colorLeftGrip = 0xFF00C3E3;
    device.colorRightGrip = 0xFFFF4554;

    Result rc = hiddbgAttachHdlsVirtualDevice(&g_controller_handle, &device);
    if (R_FAILED(rc))
    {
        if (g_hdls_attached)
        {
            (void)hiddbgReleaseHdlsWorkBuffer(g_hdls_session);
            g_hdls_attached = false;
            memset(&g_hdls_session, 0, sizeof(g_hdls_session));
        }
        return rc;
    }

    g_controller_attached = true;
    g_input_neutral = true;
    g_last_input_tick = armGetSystemTick();

    /* Send neutral initial state and give Horizon OS a brief moment to register the controller */
    HiddbgHdlsState neutral;
    memset(&neutral, 0, sizeof(neutral));
    neutral.battery_level = 4;
    neutral.flags = 1;
    (void)hiddbgSetHdlsState(g_controller_handle, &neutral);
    sleep_ms(120);

    return 0;
}

void agent_input_detach(void)
{
    if (g_controller_attached)
    {
        HiddbgHdlsState neutral;
        memset(&neutral, 0, sizeof(neutral));
        neutral.battery_level = 4;
        neutral.flags = 1;
        (void)hiddbgSetHdlsState(g_controller_handle, &neutral);
        sleep_ms(20);
        (void)hiddbgDetachHdlsVirtualDevice(g_controller_handle);
        g_controller_attached = false;
        memset(&g_controller_handle, 0, sizeof(g_controller_handle));
    }

    if (g_hdls_attached)
    {
        (void)hiddbgReleaseHdlsWorkBuffer(g_hdls_session);
        g_hdls_attached = false;
        memset(&g_hdls_session, 0, sizeof(g_hdls_session));
    }

    g_last_input_tick = 0;
    g_input_neutral = true;
}

void agent_input_poll_idle(void)
{
    if (!g_hdls_attached && !g_controller_attached)
        return;
    if (!g_input_neutral)
        return;

    u64 now = armGetSystemTick();
    if (g_last_input_tick != 0 && armTicksToNs(now - g_last_input_tick) >= AGENT_INPUT_IDLE_DETACH_NS)
    {
        agent_input_detach();
    }
}

static u64 parse_single_button(const char* tok, size_t len)
{
    static const struct { const char* name; u64 bit; } map[] = {
        { "A",       HidNpadButton_A },
        { "B",       HidNpadButton_B },
        { "X",       HidNpadButton_X },
        { "Y",       HidNpadButton_Y },
        { "LSTICK",  HidNpadButton_StickL },
        { "LS",      HidNpadButton_StickL },
        { "L3",      HidNpadButton_StickL },
        { "RSTICK",  HidNpadButton_StickR },
        { "RS",      HidNpadButton_StickR },
        { "R3",      HidNpadButton_StickR },
        { "L",       HidNpadButton_L },
        { "R",       HidNpadButton_R },
        { "ZL",      HidNpadButton_ZL },
        { "ZR",      HidNpadButton_ZR },
        { "PLUS",    HidNpadButton_Plus },
        { "+",       HidNpadButton_Plus },
        { "START",   HidNpadButton_Plus },
        { "MINUS",   HidNpadButton_Minus },
        { "-",       HidNpadButton_Minus },
        { "SELECT",  HidNpadButton_Minus },
        { "LEFT",    HidNpadButton_Left },
        { "DLEFT",   HidNpadButton_Left },
        { "UP",      HidNpadButton_Up },
        { "DUP",     HidNpadButton_Up },
        { "RIGHT",   HidNpadButton_Right },
        { "DRIGHT",  HidNpadButton_Right },
        { "DOWN",    HidNpadButton_Down },
        { "DDOWN",   HidNpadButton_Down },
        { "HOME",    HiddbgNpadButton_Home },
        { "CAPTURE", HiddbgNpadButton_Capture },
        { "CAP",     HiddbgNpadButton_Capture },
    };

    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); ++i)
    {
        if (strlen(map[i].name) == len && strncasecmp(tok, map[i].name, len) == 0)
            return map[i].bit;
    }
    return 0;
}

u64 agent_input_parse_buttons(const char* expr)
{
    if (!expr || !expr[0] || strcasecmp(expr, "NONE") == 0 || strcmp(expr, "0") == 0)
        return 0;

    u64 mask = 0;
    const char* p = expr;
    while (*p)
    {
        while (*p && (*p == '+' || *p == ',' || *p == '|' || isspace((unsigned char)*p)))
            ++p;
        if (!*p)
            break;
        const char* start = p;
        while (*p && *p != '+' && *p != ',' && *p != '|' && !isspace((unsigned char)*p))
            ++p;
        mask |= parse_single_button(start, (size_t)(p - start));
    }
    return mask;
}

Result agent_input_set_state(u64 buttons, s32 lx, s32 ly, s32 rx, s32 ry, u32 hold_ms, u32 wait_ms)
{
    Result rc = agent_input_attach();
    if (R_FAILED(rc))
        return rc;

    HiddbgHdlsState state;
    memset(&state, 0, sizeof(state));
    state.battery_level = 4;
    state.flags = 1;
    state.buttons = buttons;
    state.analog_stick_l.x = clamp_stick(lx);
    state.analog_stick_l.y = clamp_stick(ly);
    state.analog_stick_r.x = clamp_stick(rx);
    state.analog_stick_r.y = clamp_stick(ry);

    rc = hiddbgSetHdlsState(g_controller_handle, &state);
    if (R_FAILED(rc))
        return rc;

    g_input_neutral = (buttons == 0 && state.analog_stick_l.x == 0 && state.analog_stick_l.y == 0 &&
                       state.analog_stick_r.x == 0 && state.analog_stick_r.y == 0);
    g_last_input_tick = armGetSystemTick();

    if (hold_ms > 0)
    {
        if (hold_ms > 30000) hold_ms = 30000;
        sleep_ms(hold_ms);

        HiddbgHdlsState neutral;
        memset(&neutral, 0, sizeof(neutral));
        neutral.battery_level = 4;
        neutral.flags = 1;
        rc = hiddbgSetHdlsState(g_controller_handle, &neutral);
        g_input_neutral = true;
        g_last_input_tick = armGetSystemTick();
    }

    if (wait_ms > 0)
    {
        if (wait_ms > 30000) wait_ms = 30000;
        sleep_ms(wait_ms);
        g_last_input_tick = armGetSystemTick();
    }
    return rc;
}

Result agent_input_click(u64 buttons, u32 hold_ms, u32 wait_ms)
{
    if (hold_ms == 0)
        hold_ms = 100;
    return agent_input_set_state(buttons, 0, 0, 0, 0, hold_ms, wait_ms);
}

Result agent_input_touch(u32 x, u32 y, u32 hold_ms, u32 wait_ms)
{
    if (!g_hiddbg_ready && !agent_input_init())
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    if (x > 1279) x = 1279;
    if (y > 719)  y = 719;
    if (hold_ms == 0) hold_ms = 100;
    if (hold_ms > 10000) hold_ms = 10000;
    if (wait_ms > 30000) wait_ms = 30000;

    HidTouchState touch;
    memset(&touch, 0, sizeof(touch));
    touch.attributes = HidTouchAttribute_Start;
    touch.finger_id = 0;
    touch.x = x;
    touch.y = y;
    touch.diameter_x = 15;
    touch.diameter_y = 15;

    Result rc = hiddbgSetTouchScreenAutoPilotState(&touch, 1);
    if (R_FAILED(rc))
        return rc;

    sleep_ms(hold_ms);

    /* Touch release followed by unset */
    (void)hiddbgSetTouchScreenAutoPilotState(NULL, 0);
    sleep_ms(30);
    (void)hiddbgUnsetTouchScreenAutoPilotState();

    if (wait_ms > 0)
        sleep_ms(wait_ms);

    return 0;
}

int agent_input_run_sequence(const char* script)
{
    if (!script)
        return -1;

    int steps_executed = 0;
    const char* p = script;

    while (*p)
    {
        while (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t')
            ++p;
        if (!*p)
            break;

        char line[256];
        size_t len = 0;
        while (*p && *p != '\r' && *p != '\n' && len < sizeof(line) - 1)
            line[len++] = *p++;
        line[len] = '\0';

        if (line[0] == '#' || line[0] == '\0')
            continue;

        char cmd[32] = {0};
        char arg1[96] = {0};
        s32 a = 0, b = 0, c = 0, d = 0;
        u32 u1 = 0, u2 = 0;

        if (sscanf(line, "%31s", cmd) != 1)
            continue;

        if (strcasecmp(cmd, "click") == 0)
        {
            u1 = 100; u2 = 150;
            if (sscanf(line, "%*s %95s %u %u", arg1, &u1, &u2) >= 1)
            {
                u64 mask = agent_input_parse_buttons(arg1);
                if (R_FAILED(agent_input_click(mask, u1, u2)))
                    return -1;
                ++steps_executed;
            }
        }
        else if (strcasecmp(cmd, "stick") == 0)
        {
            u1 = 200; u2 = 100;
            if (sscanf(line, "%*s %d %d %d %d %u %u", &a, &b, &c, &d, &u1, &u2) >= 4)
            {
                if (R_FAILED(agent_input_set_state(0, a, b, c, d, u1, u2)))
                    return -1;
                ++steps_executed;
            }
        }
        else if (strcasecmp(cmd, "state") == 0)
        {
            u1 = 0; u2 = 0;
            if (sscanf(line, "%*s %95s %d %d %d %d %u %u", arg1, &a, &b, &c, &d, &u1, &u2) >= 5)
            {
                u64 mask = agent_input_parse_buttons(arg1);
                if (R_FAILED(agent_input_set_state(mask, a, b, c, d, u1, u2)))
                    return -1;
                ++steps_executed;
            }
        }
        else if (strcasecmp(cmd, "touch") == 0)
        {
            u1 = 100; u2 = 150;
            if (sscanf(line, "%*s %d %d %u %u", &a, &b, &u1, &u2) >= 2)
            {
                if (R_FAILED(agent_input_touch((u32)(a < 0 ? 0 : a), (u32)(b < 0 ? 0 : b), u1, u2)))
                    return -1;
                ++steps_executed;
            }
        }
        else if (strcasecmp(cmd, "wait") == 0)
        {
            if (sscanf(line, "%*s %u", &u1) == 1)
            {
                if (u1 > 30000) u1 = 30000;
                sleep_ms(u1);
                ++steps_executed;
            }
        }
        else if (strcasecmp(cmd, "detach") == 0)
        {
            agent_input_detach();
            ++steps_executed;
        }
    }

    return steps_executed;
}
