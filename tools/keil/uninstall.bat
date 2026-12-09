@echo off
rem Removes the ESP32 GDB Server debug driver from Keil MDK (close uVision first)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" -Uninstall %*
pause
