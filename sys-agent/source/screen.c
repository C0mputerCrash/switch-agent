#include "screen.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool g_capssc_ready = false;

bool agent_screen_init(void)
{
    if (g_capssc_ready)
        return true;

    Result rc = capsscInitialize();
    if (R_FAILED(rc))
        return false;

    g_capssc_ready = true;
    return true;
}

void agent_screen_exit(void)
{
    if (g_capssc_ready)
    {
        capsscExit();
        g_capssc_ready = false;
    }
}

bool agent_screen_is_ready(void)
{
    return g_capssc_ready;
}

Result agent_screen_capture_jpeg(const char* layer_name, u8** out_buf, size_t* out_size)
{
    if (!out_buf || !out_size)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    *out_buf = NULL;
    *out_size = 0;

    if (!g_capssc_ready && !agent_screen_init())
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    u8* buf = (u8*)malloc(CAPSSC_JPEG_BUFFER_SIZE);
    if (!buf)
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);

    ViLayerStack primary = ViLayerStack_Default;
    bool allow_fallback = true;

    if (layer_name && layer_name[0] != '\0')
    {
        if (strcasecmp(layer_name, "screenshot") == 0)
        {
            primary = ViLayerStack_Screenshot;
            allow_fallback = false;
        }
        else if (strcasecmp(layer_name, "application") == 0 || strcasecmp(layer_name, "app") == 0)
        {
            primary = ViLayerStack_ApplicationForDebug;
            allow_fallback = true;
        }
        else if (strcasecmp(layer_name, "lcd") == 0)
        {
            primary = ViLayerStack_Lcd;
            allow_fallback = true;
        }
    }

    u64 jpeg_size = 0;
    const s64 timeout_ns = 100000000LL; /* 100 ms */
    Result rc = capsscCaptureJpegScreenShot(&jpeg_size, buf, CAPSSC_JPEG_BUFFER_SIZE, primary, timeout_ns);

    if ((R_FAILED(rc) || jpeg_size == 0) && allow_fallback && primary != ViLayerStack_Screenshot)
    {
        jpeg_size = 0;
        rc = capsscCaptureJpegScreenShot(&jpeg_size, buf, CAPSSC_JPEG_BUFFER_SIZE, ViLayerStack_Screenshot, timeout_ns);
    }

    if (R_FAILED(rc) || jpeg_size == 0 || jpeg_size > CAPSSC_JPEG_BUFFER_SIZE)
    {
        free(buf);
        return R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_IoError);
    }

    *out_buf = buf;
    *out_size = (size_t)jpeg_size;
    return 0;
}
