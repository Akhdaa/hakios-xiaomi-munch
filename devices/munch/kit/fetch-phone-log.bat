@echo off
rem fetch-phone-log.bat: the phone's whole console log over the network while iOS runs (fetch-phone-log.ps1).
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0fetch-phone-log.ps1" %*
pause
