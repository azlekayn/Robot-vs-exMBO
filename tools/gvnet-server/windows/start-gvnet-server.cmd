@echo off
setlocal
cd /d "%~dp0"
if not exist "gvnet-server.exe" (
    echo gvnet-server.exe is missing. Extract the whole zip first.
    pause
    exit /b 1
)
echo Starting gvnet-server on 0.0.0.0:31333 (safe default: no LAN announcement).
echo Allow Private networks only in the Windows firewall prompt; do not allow Public.
echo Status stays on loopback: http://127.0.0.1:31336/status
echo Press Ctrl+C to stop.
gvnet-server.exe --bind 0.0.0.0 --port 31333 --status-port 31336 --status-bind 127.0.0.1 --name "%COMPUTERNAME%" %*
if errorlevel 1 pause
