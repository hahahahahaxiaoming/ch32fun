@echo off
setlocal EnableExtensions
if not "%~2"=="" goto :usage
set "OPTION="
if /i "%~1"=="-DetectOnly" set "OPTION=-DetectOnly"
if /i "%~1"=="-DryRun" set "OPTION=-DryRun"
if /i "%~1"=="-ImageOnly" set "OPTION=-ImageOnly"
if not "%~1"=="" if not defined OPTION goto :usage

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\..\tools\flash_wch_isp.ps1" -TargetMcu CH32X033 -Mode uart -HubPort 2 %OPTION%
set "RESULT=%ERRORLEVEL%"
if not "%RESULT%"=="0" echo ERROR: CH32X033 factory failed, code %RESULT%.
if not defined OPTION if not defined CH32X033_NO_PAUSE pause
exit /b %RESULT%

:usage
echo Usage: %~nx0 [-DetectOnly ^| -DryRun ^| -ImageOnly]
exit /b 2
