#include "io.h"

#include <atomic>

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifndef BLINKY_STATUS_LED_GPIO
#define BLINKY_STATUS_LED_GPIO GPIO_NUM_2
#endif

#ifndef BLINKY_STATUS_LED_ACTIVE_LEVEL
#define BLINKY_STATUS_LED_ACTIVE_LEVEL 1
#endif

namespace {

constexpr char kTag[] = "io";
constexpr gpio_num_t kStatusLed = BLINKY_STATUS_LED_GPIO;
constexpr gpio_num_t kBootButton = GPIO_NUM_0;
constexpr int kOnLevel = BLINKY_STATUS_LED_ACTIVE_LEVEL;
constexpr int kOffLevel = kOnLevel == 0 ? 1 : 0;
constexpr TickType_t kBlinkInterval = pdMS_TO_TICKS(500);
constexpr TickType_t kPollInterval = pdMS_TO_TICKS(20);
constexpr TickType_t kBootHold = pdMS_TO_TICKS(5000);
constexpr TickType_t kConfirmationInterval = pdMS_TO_TICKS(100);
constexpr TickType_t kTypingInterval = pdMS_TO_TICKS(100);

std::atomic<bool> g_typingPending{false};

int opposite_level(int level) {
    return level == kOnLevel ? kOffLevel : kOnLevel;
}

void flash_confirmation() {
    ESP_ERROR_CHECK(gpio_set_level(kStatusLed, kOffLevel));
    vTaskDelay(kConfirmationInterval);
    for (int flash = 0; flash < 3; ++flash) {
        ESP_ERROR_CHECK(gpio_set_level(kStatusLed, kOnLevel));
        vTaskDelay(kConfirmationInterval);
        ESP_ERROR_CHECK(gpio_set_level(kStatusLed, kOffLevel));
        vTaskDelay(kConfirmationInterval);
    }
}

} // namespace

void io_note_typing() {
    g_typingPending.store(true, std::memory_order_relaxed);
}

void io_run(esp_err_t (*on_boot_hold)()) {
    ESP_LOGI(kTag, "Blinking status LED on GPIO %d", static_cast<int>(kStatusLed));

    gpio_config_t config{};
    config.pin_bit_mask = 1ULL << static_cast<unsigned int>(kStatusLed);
    config.mode = GPIO_MODE_OUTPUT;
    config.pull_up_en = GPIO_PULLUP_DISABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&config));

    config.pin_bit_mask = 1ULL << static_cast<unsigned int>(kBootButton);
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&config));

    bool button_was_pressed = false;
    bool hold_handled = false;
    bool typing_pulse = false;
    TickType_t pressed_at = 0;
    TickType_t last_typing = 0;
    int led_level = kOnLevel;
    ESP_ERROR_CHECK(gpio_set_level(kStatusLed, led_level));
    TickType_t blink_started = xTaskGetTickCount();

    while (true) {
        const TickType_t now = xTaskGetTickCount();
        const bool pressed = gpio_get_level(kBootButton) == 0;
        if (!pressed) {
            hold_handled = false;
        } else if (!button_was_pressed) {
            pressed_at = now;
        } else if (!hold_handled && now - pressed_at >= kBootHold) {
            hold_handled = true;
            if (on_boot_hold() == ESP_OK) {
                flash_confirmation();
                g_typingPending.exchange(false, std::memory_order_relaxed);
                typing_pulse = false;
                led_level = kOffLevel;
                blink_started = xTaskGetTickCount();
            }
        }
        button_was_pressed = pressed;

        const TickType_t blink_now = xTaskGetTickCount();
        if (g_typingPending.exchange(false, std::memory_order_relaxed)) {
            // Invert the idle LED so the pulse is visible in either blink phase.
            if (!typing_pulse) {
                ESP_ERROR_CHECK(gpio_set_level(kStatusLed, opposite_level(led_level)));
                typing_pulse = true;
            }
            last_typing = blink_now;
        } else if (typing_pulse && blink_now - last_typing >= kTypingInterval) {
            ESP_ERROR_CHECK(gpio_set_level(kStatusLed, led_level));
            typing_pulse = false;
            blink_started = blink_now;
        } else if (!typing_pulse && blink_now - blink_started >= kBlinkInterval) {
            led_level = opposite_level(led_level);
            ESP_ERROR_CHECK(gpio_set_level(kStatusLed, led_level));
            blink_started = blink_now;
        }
        vTaskDelay(kPollInterval);
    }
}
