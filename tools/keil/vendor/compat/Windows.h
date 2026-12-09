// The Arm headers include <Windows.h>; MinGW ships <windows.h>. Needed where
// file names are case sensitive (building on Linux). include_next: where they
// are not (macOS), <windows.h> would find this file again.
#include_next <windows.h>
