@echo off
setlocal
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0dsu.ps1" reset-data %*
exit /b %ERRORLEVEL%
