@echo off
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0basalt-service.ps1" -Stop %*
exit /b %errorlevel%
