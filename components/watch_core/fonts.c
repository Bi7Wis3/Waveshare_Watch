#include "esp_log.h"
#include "watch_core.h"

/* Montserrat Medium (SIL Open Font License), embedded by CMake. */
extern const uint8_t ttf_start[] asm("_binary_Montserrat_Medium_ttf_start");
extern const uint8_t ttf_end[] asm("_binary_Montserrat_Medium_ttf_end");

#define MAX_CACHED 12

static struct {
    int size;
    lv_font_t *font;
} s_cache[MAX_CACHED];
static int s_cached;

const lv_font_t *watch_font(int size)
{
    if (size <= 16) {
        return &lv_font_montserrat_14;
    }
    if (size <= 22) {
        return &lv_font_montserrat_20;
    }
    if (size <= 30) {
        return &lv_font_montserrat_28;
    }
    for (int i = 0; i < s_cached; i++) {
        if (s_cache[i].size == size) {
            return s_cache[i].font;
        }
    }
    if (s_cached == MAX_CACHED) {
        ESP_LOGW("fonts", "font cache full, size %d falls back to 28", size);
        return &lv_font_montserrat_28;
    }
    lv_font_t *font = lv_tiny_ttf_create_data(ttf_start, ttf_end - ttf_start, size);
    if (!font) {
        return &lv_font_montserrat_28;
    }
    font->fallback = &lv_font_montserrat_28; /* for the LV_SYMBOL_* icons */
    s_cache[s_cached].size = size;
    s_cache[s_cached].font = font;
    s_cached++;
    return font;
}
