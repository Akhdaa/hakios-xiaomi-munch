@echo off
setlocal
rem get-log.bat: the phone's log into logs\, by USB or by Wi-Fi, whichever is there (get-log.ps1):
rem   the phone in HakiOS's loader on USB (after iOS ended): the loader's copy of the log;
rem   iOS running with USB syslog enabled: live kernel messages over USB;
rem   iOS running, the PC on the same Wi-Fi: the whole console log (fetch-phone-log.ps1).
rem The Wi-Fi address, serial number and app session token are blanked out of the loader's log. A phone that rebooted
rem to Android has lost it: the log lives in RAM.
rem   get-log.bat -Usb or -Wifi: only that way;  -Boots N: the newest N boots;  -Phone IP: the phone's address
pushd "%~dp0" || ( echo Cannot open this folder. & pause & exit /b 1 )
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0get-log.ps1" %*
set "RESULT=%ERRORLEVEL%"
popd
pause
exit /b %RESULT%
