@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Builds the test programs on this computer: tools\windows\build.ps1, docs\START_HERE_KO.md.
rem From PowerShell 7 its module path would come along, and 5.1 would not find its own commands.
setlocal
set "PSModulePath="
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" %*
exit /b %ERRORLEVEL%
