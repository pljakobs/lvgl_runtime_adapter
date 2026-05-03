/**
 * lvgl_runtime_adapter.c
 *
 * Wires LVGL v8 to an abstract display_driver_t.
 *
 * Draw buffer strategy
 * --------------------
 * We allocate two PSRAM draw buffers each 1/10 the size of the full framebuffer
 * (480×48×2 = 46 080 bytes each).  LVGL renders a band into the active buffer;
 * the flush callback hands it to the display driver; LVGL switches buffers and
 * starts the next band while the driver DMA's the previous one.
 *
 * Tick source
 * -----------
 * Driven by LV_TICK_CUSTOM → esp_timer_get_time() — no extra ISR needed.
 *
 * Task
 * ----
 * A single FreeRTOS task calls lv_task_handler() every LVGL_HANDLER_PERIOD_MS.
 * A mutex protects all lv_* calls so application code can call lv_* from other
 * tasks after acquiring lvgl_runtime_adapter_lock().
 */

#include "lvgl_runtime_adapter/lvgl_runtime_adapter.h"

#include "lvgl.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "lvgl_adapter";

#define DRAW_BUF_LINES        48   /* height in lines of each draw buffer */
#define LVGL_HANDLER_PERIOD_MS 5   /* target lv_task_handler() call interval */
/* Minimum delay ticks — vTaskDelay(0) is a yield, not a sleep; we need at
 * least 1 tick to allow the idle task to run and reset the WDT. */
#define LVGL_HANDLER_TICKS    (pdMS_TO_TICKS(LVGL_HANDLER_PERIOD_MS) < 1 \
                                ? 1 : pdMS_TO_TICKS(LVGL_HANDLER_PERIOD_MS))

/* ---- module state -------------------------------------------------------- */
static display_driver_t        *s_driver;
static lv_disp_drv_t            s_disp_drv;
static lv_disp_t               *s_disp;
static lv_disp_draw_buf_t       s_draw_buf;
static lv_color_t              *s_buf1;
static lv_color_t              *s_buf2;
static lv_indev_drv_t           s_indev_drv;
static lv_indev_t              *s_indev;
static lvgl_touch_read_cb_t     s_touch_cb;
static SemaphoreHandle_t        s_mutex;

/* ---- flush callback ------------------------------------------------------
 * Called by LVGL when a draw buffer is ready to be sent to the display.
 * We must not call lv_disp_flush_ready() until the panel has finished using
 * the provided draw buffer, otherwise LVGL may reuse/overwrite it mid-transfer
 * and cause visible segmentation/tearing artifacts.
 */
static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area,
                           lv_color_t *color_map)
{
    display_driver_t *dd = (display_driver_t *)drv->user_data;

    uint16_t x1 = (uint16_t)area->x1;
    uint16_t y1 = (uint16_t)area->y1;
    uint16_t x2 = (uint16_t)area->x2;
    uint16_t y2 = (uint16_t)area->y2;
    size_t   len = (size_t)(x2 - x1 + 1) * (y2 - y1 + 1) * sizeof(lv_color_t);

    esp_err_t err = display_driver_flush(dd, x1, y1, x2, y2, color_map, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "flush failed: %d", err);
        lv_disp_flush_ready(drv);
        return;
    }

    err = display_driver_wait_flush_complete(dd);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wait_flush_complete failed: %d", err);
    }

    lv_disp_flush_ready(drv);
}

/* ---- touch read callback ------------------------------------------------- */
static void lvgl_touch_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    if (s_touch_cb == NULL) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    int16_t x = 0, y = 0;
    bool pressed = s_touch_cb(&x, &y);
    data->point.x = x;
    data->point.y = y;
    data->state   = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/* ---- handler task -------------------------------------------------------- */
static void lvgl_handler_task(void *arg)
{
    (void)arg;
    while (1) {
        if (xSemaphoreTake(s_mutex, LVGL_HANDLER_TICKS) == pdTRUE) {
            lv_task_handler();
            xSemaphoreGive(s_mutex);
        }
        vTaskDelay(LVGL_HANDLER_TICKS);
    }
}

/* ---- public API ---------------------------------------------------------- */

esp_err_t lvgl_runtime_adapter_init(display_driver_t *driver)
{
    if (driver == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_driver = driver;

    uint16_t w = display_driver_get_width(driver);
    uint16_t h = display_driver_get_height(driver);
    if (w == 0 || h == 0) {
        ESP_LOGE(TAG, "driver reports zero size");
        return ESP_ERR_INVALID_STATE;
    }

    /* Allocate draw buffers from PSRAM */
    size_t buf_bytes = (size_t)w * DRAW_BUF_LINES * sizeof(lv_color_t);
    s_buf1 = heap_caps_malloc(buf_bytes, MALLOC_CAP_SPIRAM);
    s_buf2 = heap_caps_malloc(buf_bytes, MALLOC_CAP_SPIRAM);
    if (!s_buf1 || !s_buf2) {
        ESP_LOGE(TAG, "draw buffer alloc failed (need %zu B each)", buf_bytes);
        free(s_buf1);
        free(s_buf2);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "draw buffers: 2 × %zu B in PSRAM", buf_bytes);

    /* Initialise LVGL */
    lv_init();

    lv_disp_draw_buf_init(&s_draw_buf, s_buf1, s_buf2, w * DRAW_BUF_LINES);

    lv_disp_drv_init(&s_disp_drv);
    s_disp_drv.hor_res    = (lv_coord_t)w;
    s_disp_drv.ver_res    = (lv_coord_t)h;
    s_disp_drv.flush_cb   = lvgl_flush_cb;
    s_disp_drv.draw_buf   = &s_draw_buf;
    s_disp_drv.user_data  = driver;
    s_disp = lv_disp_drv_register(&s_disp_drv);
    if (!s_disp) {
        ESP_LOGE(TAG, "lv_disp_drv_register failed");
        return ESP_FAIL;
    }

    /* Register pointer input device (touch) */
    lv_indev_drv_init(&s_indev_drv);
    s_indev_drv.type    = LV_INDEV_TYPE_POINTER;
    s_indev_drv.read_cb = lvgl_touch_read_cb;
    s_indev = lv_indev_drv_register(&s_indev_drv);

    /* Mutex protecting lv_* calls */
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        return ESP_ERR_NO_MEM;
    }

    /* Handler task.
     * Sming builds with CONFIG_FREERTOS_UNICORE=y (only core 0 exists).
     * Use tskNO_AFFINITY so the task runs on whichever core is available;
     * this is safe under both unicore and dual-core configurations. */
    BaseType_t rc = xTaskCreatePinnedToCore(
        lvgl_handler_task, "lvgl_handler",
        8192, NULL, 4, NULL, tskNO_AFFINITY);
    if (rc != pdPASS) {
        ESP_LOGE(TAG, "failed to create handler task");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "LVGL v%d.%d.%d initialised (%"PRIu16"×%"PRIu16")",
             LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH, w, h);
    return ESP_OK;
}

void lvgl_runtime_adapter_set_touch_cb(lvgl_touch_read_cb_t cb)
{
    s_touch_cb = cb;
}

void lvgl_runtime_adapter_lock(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
}

void lvgl_runtime_adapter_unlock(void)
{
    xSemaphoreGive(s_mutex);
}
