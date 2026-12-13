#pragma once
#include <stdbool.h>
#include "cJSON.h"
#include "esp_err.h"

/* Called only by the existing chat worker. Credentials stay in bounded PSRAM,
 * are replaced at initialize, and are erased/freed on disconnect. */
void camera_vision_identity(const char *mac, const char *uuid);
void camera_vision_configure(const cJSON *vision);
void camera_vision_reset_session(void);
/* Caller frees a successful response with free(). No image storage. */
esp_err_t camera_vision_explain(const char *question, char **response);
bool camera_vision_succeeded(void);
void camera_vision_add_state(cJSON *root);
