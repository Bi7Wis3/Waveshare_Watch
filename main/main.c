/* esp-watch: boot order. Hardware first, then the time, the screen, the apps, and the console last. */
#include "apps.h"
#include "board.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "watch_core.h"

void app_main(void)
{
    settings_init();
    ESP_ERROR_CHECK(board_init());
    time_service_init();

    if (!board_display_start()) {
        ESP_LOGE("main", "display did not start");
        return;
    }

    board_lvgl_lock(0);
    apps_register_all();
    app_manager_start("clock");
    watch_power_init();
    watch_steps_init();
    board_lvgl_unlock();

    watch_wifi_init();
    watch_bt_init();
    watch_phone_link_init();
    watch_sip_init();
    watch_gps_init();

    /* Let the first frame reach the panel before it lights up. */
    vTaskDelay(pdMS_TO_TICKS(150));
    board_lvgl_lock(0);
    watch_screen_on();
    board_lvgl_unlock();

    watch_console_start();
}
