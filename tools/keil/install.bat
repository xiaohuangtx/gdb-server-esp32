@echo off
rem Installs the ESP32 GDB Server debug driver into Keil MDK (close uVision first)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
pause
