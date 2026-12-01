#pragma once

#include "esp_err.h"

void io_run(esp_err_t (*on_boot_hold)());
void io_note_typing();
