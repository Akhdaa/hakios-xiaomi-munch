@echo off
rem settings.bat: open settings.txt, the boot arguments start.bat adds to the kernel's line at every start.
rem Based on xiongnemo/hakios-alioth 82b96e5.
cd /d "%~dp0"
if not exist settings.txt (echo # KEY=VALUE, one per line: lang=zh-Hans ...> settings.txt)
start "" notepad.exe "%~dp0settings.txt"
