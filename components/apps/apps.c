#include "apps.h"
#include "apps_internal.h"

// Registration order = default tile order (the menu config in the panel can reorder and hide).
void apps_register_all(void)
{
    launcher_register(&APP_FLIGHTS);
    launcher_register(&APP_CLOCK);
    launcher_register(&APP_CALENDAR);
    launcher_register(&APP_HOME);
    launcher_register(&APP_PC);     // tile appears once the PC agent has sent data
    launcher_register(&APP_SETTINGS);
    launcher_register(&APP_CALC);
    launcher_register(&APP_TILT);
    launcher_register(&APP_SETUP);  // hidden: the launcher opens it by itself when a network is needed
    launcher_register(&APP_PET);
}
