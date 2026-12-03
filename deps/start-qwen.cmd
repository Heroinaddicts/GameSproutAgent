@echo off
setlocal
call "%~dp0start-strata.cmd" %*
exit /b %errorlevel%
