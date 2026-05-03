## Sming component: LVGL v8 runtime adapter
##
## Bridges LVGL v8 to the abstract display_driver_t interface.
## Depends on:
##   - lvgl            (LVGL v8 source, in libs/lvgl)
##   - esp_lcd_adapter (provides display_driver_interface.h)

COMPONENT_SRCDIRS  := src
COMPONENT_INCDIRS  := include

COMPONENT_DEPENDS  := lvgl esp_lcd_adapter

COMPONENT_SOC      := esp32*
