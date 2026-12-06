@echo off
rem rVclient self-host game server setup for Windows. Starts Setup-Server.ps1 next to this file.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Setup-Server.ps1" %*
if errorlevel 1 pause
