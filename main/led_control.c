/*
 * LED RGB Control - Builtin WS2812B RGB LED control with led_strip driver
 */

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "led_control.h"
#include "led_strip.h"

static const char *TAG = "LED_CONTROL";

// GPIO for WS2812B RGB LED
#define LED_STRIP_GPIO  48
#define LED_STRIP_LEDS  1  // Single LED

// LED strip handle
static led_strip_handle_t led_strip = NULL;

/* Initialize RGB LED with led_strip driver */
void led_init(void)
{
    // LED strip configuration (WS2812B uses RMT)
    led_strip_config_t strip_config = {
        .strip_gpio_num = LED_STRIP_GPIO,
        .max_leds = LED_STRIP_LEDS,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,  // WS2812B uses GRB
        .led_model = LED_MODEL_WS2812,
        .flags.invert_out = false,
    };

    led_strip_rmt_config_t rmt_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,  // 10 MHz
        .flags.with_dma = false,
    };

    esp_err_t ret = led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LED strip init error: %s", esp_err_to_name(ret));
        return;
    }

    // Turn off LED at startup
    led_strip_clear(led_strip);
    ESP_LOGI(TAG, "RGB LED initialized on GPIO%d", LED_STRIP_GPIO);
}

/* Set LED color (0-255 for each channel) */
void led_set_color(uint8_t red, uint8_t green, uint8_t blue)
{
    if (!led_strip) return;

    xSemaphoreTake(led_mutex, portMAX_DELAY);
    led_strip_set_pixel(led_strip, 0, red, green, blue);
    led_strip_refresh(led_strip);
    xSemaphoreGive(led_mutex);
}

/* Flash LED with specified color and duration (blocking) */
void led_flash(uint8_t red, uint8_t green, uint8_t blue, uint32_t duration_ms)
{
    if (!led_strip) return;

    led_set_color(red, green, blue);
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    led_off();
}

/* Turn off LED */
void led_off(void)
{
    if (!led_strip) return;

    xSemaphoreTake(led_mutex, portMAX_DELAY);
    led_strip_clear(led_strip);
    xSemaphoreGive(led_mutex);
}
