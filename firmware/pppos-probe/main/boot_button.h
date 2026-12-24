#pragma once

#include "esp_err.h"

void boot_button_start(void);
void boot_button_get(const char **short_action, const char **long_action);
esp_err_t boot_button_set(const char *short_action, const char *long_action);
