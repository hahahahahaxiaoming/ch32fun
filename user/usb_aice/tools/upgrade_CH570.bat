@echo off
setlocal EnableExtensions
title CH570 AICE Prototype Upgrade
if not "%~2"=="" goto :usage
set "PREVIEW="
if /i "%~1"=="-DryRun" set "PREVIEW=-DryRun"
if /i "%~1"=="-BootMode" set "PREVIEW=-BootMode"
if not "%~1"=="" if not defined PREVIEW goto :usage

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\..\tools\flash_minichlink.ps1" -TargetMcu CH570 -Mode aice %PREVIEW%
set "RESULT=%ERRORLEVEL%"
if not "%RESULT%"=="0" echo ERROR: AICE prototype upgrade failed, code %RESULT%.
if not defined AICE_NO_PAUSE pause
exit /b %RESULT%

:usage
echo Usage: %~nx0 [-DryRun ^| -BootMode]
if not defined AICE_NO_PAUSE pause
exit /b 2
