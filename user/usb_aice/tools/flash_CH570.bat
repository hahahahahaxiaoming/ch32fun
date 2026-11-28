@echo off
setlocal EnableExtensions
if not "%~2"=="" goto :usage
if /i "%~1"=="-DryRun" (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0upgrade_CH570.ps1" -BootMode -DryRun
    exit /b
)
if not "%~1"=="" goto :usage
call "%~dp0upgrade_CH570.bat" -BootMode
exit /b

:usage
echo Usage: %~nx0 [-DryRun]
if not defined AICE_NO_PAUSE pause
exit /b 2
