/* Themes (accent and surface colours) and backgrounds, chosen in Settings and saved across reboots. */
#include "watch_core.h"

typedef struct {
    const char *name;
    uint32_t accent;
    uint32_t surface;
} theme_t;

/* Accents are bright enough for black text on top; surfaces are dark with a hint of the accent. */
static const theme_t THEMES[] = {
    {"Ember", 0xFF8A00, 0x202124},
    {"Ocean", 0x3BA7FF, 0x17222E},
    {"Mint", 0x2EE6A6, 0x162620},
    {"Rose", 0xFF5C93, 0x2B1B22},
    {"Violet", 0xB18CFF, 0x221D30},
    {"Gold", 0xFFD23F, 0x27241A},
    {"Mono", 0xE8EAED, 0x202124},
};
#define THEME_COUNT ((int)(sizeof(THEMES) / sizeof(THEMES[0])))

enum { BG_BLACK, BG_GLOW, BG_DAWN, BG_TINT, BG_COUNT };
static const char *const BG_NAMES[BG_COUNT] = {"Black", "Glow", "Dawn", "Tint"};

static int s_theme = -1, s_bg = -1;

static void load(void)
{
    if (s_theme < 0) {
        s_theme = settings_get_int("theme", 0);
        s_bg = settings_get_int("bg", BG_BLACK);
        if (s_theme < 0 || s_theme >= THEME_COUNT) {
            s_theme = 0;
        }
        if (s_bg < 0 || s_bg >= BG_COUNT) {
            s_bg = BG_BLACK;
        }
    }
}

int watch_theme_count(void)
{
    return THEME_COUNT;
}

const char *watch_theme_name(int index)
{
    return index >= 0 && index < THEME_COUNT ? THEMES[index].name : "";
}

int watch_theme_get(void)
{
    load();
    return s_theme;
}

void watch_theme_set(int index)
{
    load();
    if (index >= 0 && index < THEME_COUNT && index != s_theme) {
        s_theme = index;
        settings_set_int("theme", index);
    }
}

int watch_bg_count(void)
{
    return BG_COUNT;
}

const char *watch_bg_name(int index)
{
    return index >= 0 && index < BG_COUNT ? BG_NAMES[index] : "";
}

int watch_bg_get(void)
{
    load();
    return s_bg;
}

void watch_bg_set(int index)
{
    load();
    if (index >= 0 && index < BG_COUNT && index != s_bg) {
        s_bg = index;
        settings_set_int("bg", index);
    }
}

lv_color_t watch_color_accent(void)
{
    load();
    return lv_color_hex(THEMES[s_theme].accent);
}

lv_color_t watch_color_surface(void)
{
    load();
    return lv_color_hex(THEMES[s_theme].surface);
}

/* The accent, darkened: `strength` of 255 parts accent, the rest black. */
static lv_color_t tint(uint8_t strength)
{
    return lv_color_mix(watch_color_accent(), lv_color_black(), strength);
}

void watch_bg_apply(lv_obj_t *screen)
{
    load();
    lv_color_t top = lv_color_black(), bottom = lv_color_black();
    switch (s_bg) {
    case BG_GLOW:
        bottom = tint(95);
        break;
    case BG_DAWN:
        top = tint(95);
        break;
    case BG_TINT:
        top = bottom = tint(40);
        break;
    }
    lv_obj_set_style_bg_color(screen, top, 0);
    lv_obj_set_style_bg_grad_color(screen, bottom, 0);
    lv_obj_set_style_bg_grad_dir(screen, s_bg == BG_GLOW || s_bg == BG_DAWN ? LV_GRAD_DIR_VER : LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
}
