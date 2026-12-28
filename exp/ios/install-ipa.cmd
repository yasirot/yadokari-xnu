@echo off
rem SPDX-License-Identifier: MIT
rem Drop .ipa files on this file in Explorer to install them on iOS (see install-ipa.ps1).
chcp 65001 >nul
set PYTHONUTF8=1
if "%~1"=="" (
	echo Drop one or more .ipa files on this file.
	goto end
)
:next
echo.
echo == "%~nx1"
pwsh -NoProfile -ExecutionPolicy Bypass -File "%~dp0install-ipa.ps1" "%~f1"
if errorlevel 1 (echo    NG) else (echo    OK - iOS will install it within a few seconds, or at the next boot)
shift /1
if not "%~1"=="" goto next
:end
echo.
if not defined YDK_NOPAUSE pause
