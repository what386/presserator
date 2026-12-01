#include "bluetooth.h"
#include "esp_err.h"
#include "io.h"
#include "usb.h"

extern "C" void app_main() {
    ESP_ERROR_CHECK(usb_init());
    ESP_ERROR_CHECK(bluetooth_init());
    io_run(bluetooth_clear_bonds);
}
