#pragma once
#include <stdbool.h>
#include "cJSON.h"

/* Called only by the XiaoZhi worker. Caller owns returned JSON, or NULL for
 * notifications/responses. Photo recognition can block for capture/HTTP; it
 * runs on this existing worker, never on the WebSocket callback/task. */
cJSON *device_mcp_handle(const cJSON *payload);
/* Takes ownership of reply even on failure; adds the XiaoZhi transport wrapper. */
cJSON *device_mcp_wrap_reply(cJSON *reply, const char *session_id);
void device_mcp_reset_session(void);
void device_mcp_note_reply(bool sent);
/* Thread-safe diagnostics, including passive initialize vision detection.
 * No service URL/token is exposed; camera_vision retains session credentials
 * in PSRAM for the photo tool. Last probe survives disconnect. */
void device_mcp_add_state(cJSON *root);
