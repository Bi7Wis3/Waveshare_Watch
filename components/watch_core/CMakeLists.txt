idf_component_register(
    SRCS "app_manager.c" "settings.c" "time_service.c" "power.c" "alerts.c" "fonts.c" "console.c"
    INCLUDE_DIRS "include"
    REQUIRES board
    PRIV_REQUIRES nvs_flash console mbedtls esp_timer
    EMBED_FILES "../../assets/fonts/Montserrat-Medium.ttf")

target_compile_definitions(${COMPONENT_LIB} PRIVATE WATCH_BUILD_EPOCH=${WATCH_BUILD_EPOCH})
