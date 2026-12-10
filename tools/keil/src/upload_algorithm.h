#ifndef UPLOAD_ALGORITHM_H
#define UPLOAD_ALGORITHM_H

#include <functional>
#include <string>

#include <windows.h>

// What µVision tells the settings dialog about the project (system code
// page, any may be empty)
struct ProjectContext {
    std::string project;    // Project file as given, e.g. C:\work\blinky\blinky.uvprojx
    std::string project_path;  // The debug block's project path, the same or another form of it
    std::string target;     // Current target's name
    std::string tool_root;  // e.g. C:\Keil_v5\ARM
};

// The settings dialog's "Upload algorithm" button: the project's default
// algorithm is checked and shown, and stored once the user agrees; "Other
// file..." (or no algorithm found in the project) opens the file dialog in
// the device's pack. The algorithm is stored in the debugger at host, bound
// to the chip connected now. show: progress for the info box.
// Returns what happened (UTF-8), "" if the user cancelled.
std::string UploadAlgorithm(HINSTANCE instance, HWND parent, size_t language, const std::string& host,
                            const ProjectContext& project, const std::function<void(const std::string&)>& show);

#endif // UPLOAD_ALGORITHM_H
