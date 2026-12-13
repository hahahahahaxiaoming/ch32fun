@echo off
setlocal EnableExtensions
title CH570 USB RS485 Factory Download - Bootloader + APP
if not "%~2"=="" goto :usage
set "PREVIEW="
if /i "%~1"=="-DryRun" set "PREVIEW=-DryRun"
if /i "%~1"=="-DetectOnly" set "PREVIEW=-DetectOnly"
if /i "%~1"=="-ImageOnly" set "PREVIEW=-ImageOnly"
if not "%~1"=="" if not defined PREVIEW goto :usage

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\..\tools\flash_wch_isp.ps1" -TargetMcu CH570 -Mode rs485 -HubPort 4 -HubHardwareId "VID_1A86&PID_8091" %PREVIEW%
set "RESULT=%ERRORLEVEL%"
if not "%RESULT%"=="0" echo ERROR: Factory download failed, code %RESULT%.
if not defined PREVIEW pause
exit /b %RESULT%

:usage
echo Usage: %~nx0 [-DetectOnly ^| -DryRun ^| -ImageOnly]
exit /b 2
