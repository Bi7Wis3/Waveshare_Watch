idf_component_register(
    SRCS "apps.c"
         "clock/clock_app.c" "clock/face_digital.c" "clock/face_stack.c" "clock/face_analog.c" "clock/face_minimal.c" "clock/face_words.c"
         "launcher/launcher_app.c"
         "stopwatch/stopwatch_app.c"
         "timer/timer_app.c"
         "alarms/alarms_app.c"
         "wifi/wifi_app.c"
         "steps/steps_app.c"
         "sensors/sensors_app.c"
         "sysinfo/sysinfo_app.c"
         "recorder/recorder_app.c"
         "audio/audio_app.c"
         "settings/settings_app.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "clock"
    REQUIRES watch_core
    PRIV_REQUIRES esp_timer esp_app_format app_update esp_hw_support spi_flash espressif__esp-dsp)
