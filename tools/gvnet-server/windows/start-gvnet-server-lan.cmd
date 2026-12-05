@echo off
setlocal
cd /d "%~dp0"
if not exist "gvnet-server.exe" (
    echo gvnet-server.exe is missing. Extract the whole zip first.
    pause
    exit /b 1
)
echo Starting gvnet-server on 0.0.0.0:31333 with LAN discovery.
echo Use this only on a trusted LAN. Do not expose UDP 31337 to the internet.
echo Allow Private networks only in the Windows firewall prompt; do not allow Public.
echo Status stays on loopback: http://127.0.0.1:31336/status
echo Press Ctrl+C to stop.
gvnet-server.exe --bind 0.0.0.0 --port 31333 --status-port 31336 --status-bind 127.0.0.1 --discovery-port 31337 --announce --name "%COMPUTERNAME%" %*
if errorlevel 1 pause
