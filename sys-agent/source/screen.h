#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <switch.h>

bool agent_screen_init(void);
void agent_screen_exit(void);
bool agent_screen_is_ready(void);

/* Capture a JPEG screenshot directly from Horizon OS framebuffer into a newly malloc()'d buffer.
 * Caller must free(*out_buf).
 * layer_name: NULL or "default" -> ViLayerStack_Default (fallback Screenshot),
 *             "screenshot" -> ViLayerStack_Screenshot,
 *             "application" or "app" -> ViLayerStack_ApplicationForDebug.
 */
Result agent_screen_capture_jpeg(const char* layer_name, u8** out_buf, size_t* out_size);
