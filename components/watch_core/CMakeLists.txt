idf_component_register(
    SRCS "app_manager.c" "settings.c" "time_service.c" "power.c" "alerts.c" "wifi_service.c" "bt_service.c" "phone_link.c" "sip_proto.c" "sip_service.c" "gps_math.c" "gps_service.c" "steps.c" "recorder.c" "player.c" "fonts.c" "theme.c" "lv_mem_external.c" "console.c"
    INCLUDE_DIRS "include"
    REQUIRES board
    PRIV_REQUIRES nvs_flash console mbedtls esp_timer esp_wifi esp_event esp_netif lwip bt
    EMBED_FILES "../../assets/fonts/Montserrat-Medium.ttf")

target_compile_definitions(${COMPONENT_LIB} PRIVATE WATCH_BUILD_EPOCH=${WATCH_BUILD_EPOCH})

# The screen library takes its allocator from lv_mem_external.c; nothing here refers to that file, so the
# linker has to be told to keep it.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u lv_malloc_core")
