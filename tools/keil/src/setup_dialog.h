#ifndef SETUP_DIALOG_H
#define SETUP_DIALOG_H

#include "driver_config.h"
#include "upload_algorithm.h"

#include <windows.h>

// The driver's settings dialog (Debug and Utilities "Settings"). true: OK,
// *config holds the new settings. project: for "Upload algorithm".
bool ShowSetupDialog(HINSTANCE instance, HWND parent, DriverConfig* config, const ProjectContext& project);

#endif // SETUP_DIALOG_H
