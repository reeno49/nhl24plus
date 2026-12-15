@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0update_live_copy.ps1" -Reset
pause
