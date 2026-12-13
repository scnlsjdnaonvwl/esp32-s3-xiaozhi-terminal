#pragma once
#include "cJSON.h"
void crash_diagnostics_init(void);
void crash_diagnostics_add_state(cJSON *root);
