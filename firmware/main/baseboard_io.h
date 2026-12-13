#pragma once
#include "esp_err.h"
#include "cJSON.h"

esp_err_t baseboard_io_start(void);
void baseboard_io_add_state(cJSON *root);
/* LED test, on-screen diagnostics, and retry after power/reset. */
esp_err_t baseboard_io_action(const char *action);
