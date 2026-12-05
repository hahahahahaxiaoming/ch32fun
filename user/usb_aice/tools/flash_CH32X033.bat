@echo off
setlocal EnableExtensions
if not "%~2"=="" goto :usage
set "OPTION="
if /i "%~1"=="-DryRun" set "OPTION=-DryRun"
if /i "%~1"=="-BootMode" set "OPTION=-BootMode"
if not "%~1"=="" if not defined OPTION goto :usage

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\..\tools\flash_minichlink.ps1" -TargetMcu CH32X033 -Mode aice %OPTION%
set "RESULT=%ERRORLEVEL%"
if not "%RESULT%"=="0" echo ERROR: CH32X033 upgrade failed, code %RESULT%.
if /i not "%OPTION%"=="-DryRun" if not defined CH32X033_NO_PAUSE pause
exit /b %RESULT%

:usage
echo Usage: %~nx0 [-DryRun ^| -BootMode]
exit /b 2
