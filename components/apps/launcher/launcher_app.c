/* The app list. Opened by swiping up on the clock or pressing the lower button. */
#include "watch_core.h"

static void open_cb(lv_event_t *e)
{
    const watch_app_t *app = lv_event_get_user_data(e);
    app_manager_launch(app->id);
}

static void create(lv_obj_t *screen)
{
    lv_obj_t *list = lv_obj_create(screen);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, lv_pct(100), lv_pct(100));
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(list, WATCH_SAFE_PAD_Y - 14, 0);
    lv_obj_set_style_pad_bottom(list, WATCH_SAFE_PAD_Y + 20, 0);
    lv_obj_set_style_pad_row(list, 14, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    lv_obj_t *title = lv_label_create(list);
    lv_label_set_text(title, "Apps");
    lv_obj_set_style_text_font(title, watch_font(28), 0);
    lv_obj_set_style_text_color(title, WATCH_COLOR_DIM, 0);

    for (size_t i = 0; i < app_manager_count(); i++) {
        const watch_app_t *app = app_manager_get(i);
        if (!app_manager_listed(app)) {
            continue;
        }
        lv_obj_t *row = lv_button_create(list);
        lv_obj_set_size(row, BOARD_LCD_H_RES - 2 * WATCH_SAFE_PAD_X, 84);
        lv_obj_set_style_radius(row, 42, 0);
        lv_obj_set_style_bg_color(row, WATCH_COLOR_SURFACE, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_add_event_cb(row, open_cb, LV_EVENT_CLICKED, (void *)app);

        lv_obj_t *icon = lv_label_create(row);
        lv_label_set_text(icon, app->icon ? app->icon : LV_SYMBOL_FILE);
        lv_obj_set_style_text_font(icon, watch_font(28), 0);
        lv_obj_set_style_text_color(icon, WATCH_COLOR_ACCENT, 0);
        lv_obj_align(icon, LV_ALIGN_LEFT_MID, 14, 0);

        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text(name, app->name);
        lv_obj_set_style_text_font(name, watch_font(28), 0);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 70, 0);
    }
}

const watch_app_t launcher_app = {
    .id = "launcher",
    .name = "Apps",
    .hidden = true,
    .create = create,
};
