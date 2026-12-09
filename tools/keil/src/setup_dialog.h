#ifndef SETUP_DIALOG_H
#define SETUP_DIALOG_H

#include "driver_config.h"

#include <windows.h>

// The driver's settings dialog (Debug and Utilities "Settings"). true: OK,
// *config holds the new settings.
bool ShowSetupDialog(HINSTANCE instance, HWND parent, DriverConfig* config);

#endif // SETUP_DIALOG_H
