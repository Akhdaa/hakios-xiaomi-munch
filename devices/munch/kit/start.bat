@echo off
setlocal EnableExtensions
rem start.bat: iOS on the POCO F4 (munch). Enter (or 1) boots it all in RAM, as before: fastboot boot of Mu-Silicium
rem and the loader, the system image uploaded, the kernel started. Nothing is flashed; a reboot brings Android back.
rem The other entries are optional: Android's DSU slot (Magisk root needed), logs and settings. The DSU entries are
rem alioth's separate DSU scripts in one menu (xiongnemo/hakios-alioth 624d7d2, 9fa7025). Made by assemble.sh.
pushd "%~dp0" || ( echo Cannot open this folder. & pause & exit /b 1 )
if exist "%~dp0bin\fastboot.exe" set "PT=%~dp0bin"
set "RESULT=0"

:menu
echo.
echo  iOS 16.5 on the POCO F4 (munch)
echo.
echo    1  Boot iOS in RAM (default; nothing is written to the phone)
echo    2  Boot iOS with the system image from the phone's DSU (faster; data stays in RAM)
if exist "dsu-data-ready.txt" echo    3  Boot iOS from the DSU and keep its data on the phone (unencrypted)
echo    4  DSU: status
echo    5  DSU: install the system image (Magisk root, Android running; asks INSTALL)
echo    6  DSU: update it with this package's system image (asks UPDATE)
echo    7  DSU: remove it
echo    8  Fetch the phone's console log over Wi-Fi (iOS running)
echo    9  Settings (settings.txt)
echo    0  Exit
echo.
set "PICK="
set /p "PICK=Choose [1]: "
if not defined PICK set "PICK=1"
if "%PICK%"=="1" goto ram
if "%PICK%"=="2" goto dsu
if "%PICK%"=="3" if exist "dsu-data-ready.txt" goto keep
if "%PICK%"=="4" goto status
if "%PICK%"=="5" goto install
if "%PICK%"=="6" goto update
if "%PICK%"=="7" goto remove
if "%PICK%"=="8" goto phonelog
if "%PICK%"=="9" goto settings
if "%PICK%"=="0" goto done
echo Not on the menu: %PICK%
goto menu

:sileo
rem a package built with Sileo has a second payload without it: which one, at each boot
set "BOOT_ARGS="
if not exist "run-payload-nojb.bin" exit /b 0
choice /C YN /N /M "Boot with Sileo (jailbreak prefix)? [Y/N]: "
if errorlevel 2 set "BOOT_ARGS=-NoJB"
exit /b 0

:ram
call :sileo
powershell.exe -STA -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\boot-ios.ps1" %BOOT_ARGS%
set "RESULT=%ERRORLEVEL%"
goto done

:dsu
call :sileo
powershell.exe -STA -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\boot-ios.ps1" -Dsu %BOOT_ARGS%
set "RESULT=%ERRORLEVEL%"
goto done

:keep
call :sileo
powershell.exe -STA -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\boot-ios.ps1" -Persist -Apply %BOOT_ARGS%
set "RESULT=%ERRORLEVEL%"
goto done

:status
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\dsu.ps1" status
goto menu

:install
echo.
echo  The DSU puts this package's system image into Android's own "Dynamic System" files in /data.
echo  No partition is changed. Needs Magisk root, the phone in Android, and about 10 GiB free after it.
echo  Do not use Android's DSU Loader or the Dynamic System notification afterwards: that deletes it.
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\dsu.ps1" install -SystemOnly
choice /C YN /N /M "Install it now? [Y/N]: "
if errorlevel 2 goto menu
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\dsu.ps1" install -SystemOnly -Apply
goto menu

:update
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\dsu.ps1" update -Apply
goto menu

:remove
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\dsu.ps1" remove
choice /C YN /N /M "Remove the DSU (and any iOS data kept there)? [Y/N]: "
if errorlevel 2 goto menu
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\dsu.ps1" remove -Apply
goto menu

:phonelog
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File ".\fetch-phone-log.ps1"
goto menu

:settings
call "%~dp0settings.bat"
goto menu

:done
popd
pause
exit /b %RESULT%
