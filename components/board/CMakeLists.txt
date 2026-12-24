idf_component_register(
    SRCS "board.c" "board_display.c" "board_imu.c" "board_sdcard.c" "board_audio.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_i2c esp_lcd
    PRIV_REQUIRES esp_driver_gpio esp_driver_spi esp_driver_sdmmc fatfs esp_driver_i2s esp_codec_dev)
