@echo off
setlocal
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0boot-ios.ps1" -Persist %*
exit /b %ERRORLEVEL%
