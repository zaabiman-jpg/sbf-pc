@echo off
rem Sega Bass Fishing PC port - opens the setup window.
start "" powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%~dp0setup\setup.ps1"
