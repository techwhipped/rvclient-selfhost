@echo off
rem rVclient self-host: sets up the backend, the game servers and the firewall on this PC. Asks for your game folder.
rem It asks once for administrator rights (for Windows Firewall).
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup\install-windows.ps1" %*
