@echo off
setlocal EnableExtensions
set "TOOLS_DIR=%~dp0"
set "OPTION="
set "GPIO="
if /i "%~1"=="-Gpio" (
    set "GPIO=-Gpio"
    shift
)
if not "%~2"=="" goto :usage
if /i "%~1"=="-DryRun" set "OPTION=-DryRun"
if /i "%~1"=="-BootMode" set "OPTION=-BootMode"
if not "%~1"=="" if not defined OPTION goto :usage

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%TOOLS_DIR%..\..\tools\flash_minichlink.ps1" -TargetMcu CH32X033 -Mode aice %GPIO% %OPTION%
set "RESULT=%ERRORLEVEL%"
if not "%RESULT%"=="0" echo ERROR: CH32X033 upgrade failed, code %RESULT%.
if /i not "%OPTION%"=="-DryRun" if not defined CH32X033_NO_PAUSE pause
exit /b %RESULT%

:usage
echo Usage: %~nx0 [-Gpio] [-DryRun ^| -BootMode]
exit /b 2
