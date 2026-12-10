#ifndef UPLOAD_ALGORITHM_H
#define UPLOAD_ALGORITHM_H

#include <functional>
#include <string>

#include <windows.h>

// What µVision tells the settings dialog about the project (system code
// page, any may be empty)
struct ProjectContext {
    std::string project;    // Project file, e.g. C:\work\blinky\blinky.uvprojx
    std::string target;     // Current target's name
    std::string tool_root;  // e.g. C:\Keil_v5\ARM
};

// The settings dialog's "Upload algorithm" button: the user picks a .FLM
// (the file dialog opens in the device's pack, the project's default
// algorithm chosen), the driver checks it and stores it in the debugger at
// host, bound to the chip connected now. show: progress for the info box.
// Returns what happened (UTF-8), "" if the user closed the file dialog.
std::string UploadAlgorithm(HINSTANCE instance, HWND parent, size_t language, const std::string& host,
                            const ProjectContext& project, const std::function<void(const std::string&)>& show);

#endif // UPLOAD_ALGORITHM_H
