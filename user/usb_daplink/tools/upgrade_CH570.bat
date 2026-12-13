@echo off
setlocal EnableExtensions
title CH570 DAPLink Automatic Upgrade
if not "%~2"=="" goto :usage
set "PREVIEW="
if /i "%~1"=="-DryRun" set "PREVIEW=-DryRun"
if not "%~1"=="" if not defined PREVIEW goto :usage

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\..\tools\flash_minichlink.ps1" -TargetMcu CH570 -Mode daplink -AutoBoot %PREVIEW%
set "RESULT=%ERRORLEVEL%"
if not "%RESULT%"=="0" echo ERROR: DAPLink upgrade failed, code %RESULT%.
pause
exit /b %RESULT%

:usage
echo Usage: %~nx0 [-DryRun]
pause
exit /b 2
