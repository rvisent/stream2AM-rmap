/*
 * LED RGB Control - Builtin WS2812B RGB LED control with led_strip driver
 */

#ifndef LED_CONTROL_H
#define LED_CONTROL_H

#include <stdint.h>

extern SemaphoreHandle_t led_mutex;

// Initialize builtin RGB LED (WS2812B on GPIO48)
void led_init(void);

// Flash LED with specified color and duration (blocking)
void led_flash(uint8_t red, uint8_t green, uint8_t blue, uint32_t duration_ms);

// Set LED color (0-255 for each channel)
void led_set_color(uint8_t red, uint8_t green, uint8_t blue);

// Turn off LED
void led_off(void);

#endif // LED_CONTROL_H
