#pragma once

/**
 * lvgl_runtime_adapter.h
 *
 * Wires an abstract display_driver_t (and optional touch driver) into LVGL v8.
 *
 * Usage:
 *   1. Call lvgl_runtime_adapter_init() once after display driver is initialised.
 *   2. Optionally register a touch read callback with lvgl_runtime_adapter_set_touch_cb().
 *   3. LVGL's tick is driven by LV_TICK_CUSTOM (esp_timer) — no extra timer needed.
 *   4. A FreeRTOS task calls lv_task_handler() every LVG_HANDLER_PERIOD_MS ms.
 *   5. Use lv_scr_act() to build your UI.
 */

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esp_lcd_adapter/display_driver_interface.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Period of the lv_task_handler() FreeRTOS task in milliseconds. */
#define LVGL_HANDLER_PERIOD_MS  5

/**
 * Touch read callback type.
 * Implementation must fill *x, *y (display coordinates) and return true when
 * a touch point is active, false when the screen is not touched.
 */
typedef bool (*lvgl_touch_read_cb_t)(int16_t *x, int16_t *y);

/**
 * Initialise LVGL and register the display driver.
 *
 * Allocates a draw buffer in PSRAM (1/10 of the full framebuffer, double-buffered),
 * registers an lv_disp_drv_t that calls display_driver_flush(), then starts the
 * lv_task_handler task.
 *
 * @param driver   Initialised display_driver_t instance.
 * @return ESP_OK on success.
 */
esp_err_t lvgl_runtime_adapter_init(display_driver_t *driver);

/**
 * Register a touch input device.  May be called after lvgl_runtime_adapter_init().
 * Pass NULL to unregister.
 *
 * @param cb  Callback that reads the current touch state.
 */
void lvgl_runtime_adapter_set_touch_cb(lvgl_touch_read_cb_t cb);

/**
 * Acquire the LVGL mutex before calling any lv_* API from a task other than
 * the handler task.  Always pair with lvgl_runtime_adapter_unlock().
 */
void lvgl_runtime_adapter_lock(void);
void lvgl_runtime_adapter_unlock(void);

#ifdef __cplusplus
}
#endif
