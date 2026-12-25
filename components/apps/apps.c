#include "apps.h"
#include "watch_core.h"

extern const watch_app_t clock_app;
extern const watch_app_t launcher_app;
extern const watch_app_t panel_app;
extern const watch_app_t stopwatch_app;
extern const watch_app_t timer_app;
extern const watch_app_t alarms_app;
extern const watch_app_t wifi_app;
extern const watch_app_t steps_app;
extern const watch_app_t flight_app;
extern const watch_app_t phone_app;
extern const watch_app_t bluetooth_app;
extern const watch_app_t sensors_app;
extern const watch_app_t sysinfo_app;
extern const watch_app_t recorder_app;
extern const watch_app_t audio_app;
extern const watch_app_t calculator_app;
extern const watch_app_t calendar_app;
extern const watch_app_t flashlight_app;
extern const watch_app_t breathe_app;
extern const watch_app_t metronome_app;
extern const watch_app_t dice_app;
extern const watch_app_t tilt_app;
extern const watch_app_t settings_app;

/* To add an app: write it in its own folder, list its source in CMakeLists.txt and register it here. */
void apps_register_all(void)
{
    app_manager_register(&clock_app);
    app_manager_register(&launcher_app);
    app_manager_register(&panel_app);
    app_manager_register(&phone_app);
    app_manager_register(&stopwatch_app);
    app_manager_register(&timer_app);
    app_manager_register(&alarms_app);
    app_manager_register(&steps_app);
    app_manager_register(&flight_app);
    app_manager_register(&wifi_app);
    app_manager_register(&bluetooth_app);
    app_manager_register(&calculator_app);
    app_manager_register(&calendar_app);
    app_manager_register(&flashlight_app);
    app_manager_register(&breathe_app);
    app_manager_register(&metronome_app);
    app_manager_register(&dice_app);
    app_manager_register(&tilt_app);
    app_manager_register(&recorder_app);
    app_manager_register(&audio_app);
    app_manager_register(&sensors_app);
    app_manager_register(&sysinfo_app);
    app_manager_register(&settings_app);
}
