/* CO5300 AMOLED panel over QSPI, LVGL port and the touch controller. */
#include "board.h"
#include "board_priv.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_sh8601.h"
#include "esp_lcd_touch_cst816s.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "display";

#define LCD_HOST SPI2_HOST
#define DRAW_BUFFER_LINES 40
#define DRAW_BUFFER_PIXELS (BOARD_LCD_H_RES * DRAW_BUFFER_LINES)
/* The panel's first visible column is 22. */
#define LCD_X_GAP 22
/* In QSPI mode every command is sent as 0x02, 0x00, <command>, 0x00. */
#define LCD_QSPI_CMD(cmd) (0x02000000u | ((uint32_t)(cmd) << 8))
#define LCD_CMD_BRIGHTNESS 0x51

static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static lv_display_t *s_disp;
static lv_indev_t *s_touch_indev;
static const char *s_touch_name = "none";
static uint32_t s_touch_presses;
static lv_point_t s_touch_last;

/* Waveshare's sequence for this panel, minus its last step (full brightness), so the panel stays dark
   until the first frame has been drawn. */
static const sh8601_lcd_init_cmd_t s_init_cmds[] = {
    {0x11, (uint8_t[]){0x00}, 0, 120},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x44, (uint8_t[]){0x01, 0xD1}, 2, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 10},
    {0x63, (uint8_t[]){0xFF}, 1, 10},
    {0x51, (uint8_t[]){0x00}, 1, 10},
    {0x2A, (uint8_t[]){0x00, 0x16, 0x01, 0xAF}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xF5}, 4, 0},
    {0x29, (uint8_t[]){0x00}, 0, 10},
};

static const sh8601_vendor_config_t s_vendor_cfg = {
    .init_cmds = s_init_cmds,
    .init_cmds_size = sizeof(s_init_cmds) / sizeof(s_init_cmds[0]),
    .flags.use_qspi_interface = 1,
};

/* The panel only accepts areas that start on an even pixel and have an even size. */
static void round_area_cb(lv_event_t *e)
{
    lv_area_t *area = lv_event_get_param(e);
    area->x1 &= ~1;
    area->y1 &= ~1;
    area->x2 |= 1;
    area->y2 |= 1;
}

static esp_err_t panel_start(void)
{
    const spi_bus_config_t bus_cfg = SH8601_PANEL_BUS_QSPI_CONFIG(
        BOARD_PIN_LCD_CLK, BOARD_PIN_LCD_D0, BOARD_PIN_LCD_D1, BOARD_PIN_LCD_D2, BOARD_PIN_LCD_D3,
        DRAW_BUFFER_PIXELS * sizeof(uint16_t));
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO), TAG, "spi bus");

    const esp_lcd_panel_io_spi_config_t io_cfg = SH8601_PANEL_IO_QSPI_CONFIG(BOARD_PIN_LCD_CS, NULL, NULL);
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &s_io), TAG, "panel io");

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BOARD_PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = (void *)&s_vendor_cfg,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_sh8601(s_io, &panel_cfg, &s_panel), TAG, "panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "panel reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "panel init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(s_panel, LCD_X_GAP, 0), TAG, "panel gap");
    return esp_lcd_panel_disp_on_off(s_panel, true);
}

/* Boards ship with one of two touch chips: an FT-family part at 0x38 or a CST820B at 0x15. */
static esp_err_t touch_start(esp_lcd_touch_handle_t *touch)
{
    const gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << BOARD_PIN_TOUCH_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&rst_cfg);
    gpio_set_level(BOARD_PIN_TOUCH_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(BOARD_PIN_TOUCH_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    esp_lcd_touch_config_t cfg = {
        .x_max = BOARD_LCD_H_RES,
        .y_max = BOARD_LCD_V_RES,
        .rst_gpio_num = GPIO_NUM_NC,
        /* Read the chip only when it signals a touch. Polling an idle chip fails now and then (it dozes
           between scans) and costs power. */
        .int_gpio_num = BOARD_PIN_TOUCH_INT,
    };
    i2c_master_bus_handle_t bus = board_i2c_bus();
    esp_lcd_panel_io_handle_t io = NULL;

    if (i2c_master_probe(bus, BOARD_ADDR_TOUCH_FT, 100) == ESP_OK) {
        esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
        io_cfg.scl_speed_hz = BOARD_I2C_HZ;
        ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(bus, &io_cfg, &io), TAG, "touch io");
        s_touch_name = "FT (0x38)";
        return esp_lcd_touch_new_i2c_ft5x06(io, &cfg, touch);
    }
    if (i2c_master_probe(bus, BOARD_ADDR_TOUCH_CST, 100) == ESP_OK) {
        esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_CST816S_CONFIG();
        io_cfg.scl_speed_hz = BOARD_I2C_HZ;
        ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(bus, &io_cfg, &io), TAG, "touch io");
        s_touch_name = "CST820 (0x15)";
        return esp_lcd_touch_new_i2c_cst816s(io, &cfg, touch);
    }
    return ESP_ERR_NOT_FOUND;
}

static void touch_pressed_cb(lv_event_t *e)
{
    s_touch_presses++;
    lv_indev_get_point(lv_event_get_target(e), &s_touch_last);
}

uint32_t board_touch_stats(int *last_x, int *last_y)
{
    *last_x = s_touch_last.x;
    *last_y = s_touch_last.y;
    return s_touch_presses;
}

lv_display_t *board_display_start(void)
{
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_stack = 16384; /* room for runtime font rendering */
    ESP_ERROR_CHECK(lvgl_port_init(&port_cfg));
    ESP_ERROR_CHECK(panel_start());

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = s_io,
        .panel_handle = s_panel,
        .buffer_size = DRAW_BUFFER_PIXELS,
        .hres = BOARD_LCD_H_RES,
        .vres = BOARD_LCD_V_RES,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = {.buff_dma = true, .swap_bytes = true},
    };
    /* The LVGL port asks every panel to set its rotation; this driver has none and logs an error for it. */
    esp_log_level_set("sh8601", ESP_LOG_NONE);
    s_disp = lvgl_port_add_disp(&disp_cfg);
    esp_log_level_set("sh8601", ESP_LOG_INFO);
    if (!s_disp) {
        ESP_LOGE(TAG, "LVGL display registration failed");
        return NULL;
    }
    lvgl_port_lock(0);
    lv_display_add_event_cb(s_disp, round_area_cb, LV_EVENT_INVALIDATE_AREA, NULL);
    lvgl_port_unlock();

    esp_lcd_touch_handle_t touch = NULL;
    esp_err_t err = touch_start(&touch);
    if (err == ESP_OK) {
        const lvgl_port_touch_cfg_t touch_cfg = {.disp = s_disp, .handle = touch};
        s_touch_indev = lvgl_port_add_touch(&touch_cfg);
        if (s_touch_indev) {
            lvgl_port_lock(0);
            lv_indev_add_event_cb(s_touch_indev, touch_pressed_cb, LV_EVENT_PRESSED, NULL);
            lvgl_port_unlock();
        }
        ESP_LOGI(TAG, "touch: %s", s_touch_name);
    } else {
        s_touch_name = "none";
        ESP_LOGE(TAG, "no touch controller found (%s)", esp_err_to_name(err));
    }
    return s_disp;
}

lv_indev_t *board_touch_indev(void)
{
    return s_touch_indev;
}

const char *board_touch_name(void)
{
    return s_touch_name;
}

esp_err_t board_display_set_brightness(uint8_t level)
{
    return esp_lcd_panel_io_tx_param(s_io, LCD_QSPI_CMD(LCD_CMD_BRIGHTNESS), &level, 1);
}

esp_err_t board_display_power(bool on)
{
    return esp_lcd_panel_disp_on_off(s_panel, on);
}

bool board_lvgl_lock(uint32_t timeout_ms)
{
    return lvgl_port_lock(timeout_ms);
}

void board_lvgl_unlock(void)
{
    lvgl_port_unlock();
}
