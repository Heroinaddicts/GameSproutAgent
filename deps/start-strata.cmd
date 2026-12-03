@echo off
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0start-strata.ps1" %*
exit /b %errorlevel%
