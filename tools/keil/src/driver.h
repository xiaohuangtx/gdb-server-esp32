#ifndef DRIVER_H
#define DRIVER_H

// State shared by the parts of the µVision driver (Windows only)

#define _IN_TARG_  // AGDI.H: declare the AG_xxx functions as our exports
#include <windows.h>

#include "AGDI.H"
#include "BOM.H"

#include "debug_session.h"
#include "driver_config.h"

#include <cstdint>

namespace driver {

extern HMODULE module;         // This DLL (µVision's state: 'pio', declared by BOM.H)

extern pCBF callback;          // µVision's callback function
extern HWND main_window;       // µVision's main window
extern DriverConfig config;    // Settings from the project
extern DebugSession* session;  // While debugging (or flashing)
extern volatile bool running;  // Go/Step in progress

// Current registers (halted); also tells µVision the PC
bool GetRegisters(DebugSession::Registers* registers);
bool SetRegister(int number, uint64_t value);
// Cycle counter of the core (DWT CYCCNT), 64 bits, 0 when it has none
uint64_t GetCycles();

// Text for the command window (build window when flashing), shown at the next
// Flush: µVision must not be waited for while a connection is in use
void Print(const char* format, ...);
void Flush();
UINT MessageBoxText(const char* text, UINT type);

} // namespace driver

#endif // DRIVER_H
