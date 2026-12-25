@echo off
setlocal EnableDelayedExpansion
cd /d "%~dp0"
title Chaos CPU DEBUG build + start

set "NOPAUSE=0"
if /I "%~1"=="nopause" set "NOPAUSE=1"

echo === Chaos CPU DEBUG: stop existing, build (logging in), start ===
echo.

rem Stop the renamed binary and any previous-name instance during upgrades.
call :stop_instance ChaosCPU.exe
if errorlevel 1 goto :fail
call :stop_instance ChaosCpuTray.exe
if errorlevel 1 goto :fail
goto :build

rem --- 2. Build DEBUG flavor (reuses build-debug.bat, incl. its running-instance guard).
:build
call build-debug.bat nopause
if errorlevel 1 goto :fail

rem --- 3. Start the freshly built app (it self-elevates via UAC on start,
rem        unless this console is already elevated or CHAOS_CPU_NO_ELEVATE=1).
echo.
echo Starting build\Release\ChaosCPU.exe ...
start "" "%CD%\build\Release\ChaosCPU.exe"
echo === Started. Look for the tray icon. ===
goto :done

:fail
set "EXITCODE=1"
goto :finish

:done
set "EXITCODE=0"

:finish
if "!NOPAUSE!"=="0" pause
exit /b %EXITCODE%

:stop_instance
set "IMAGE=%~1"
tasklist /FI "IMAGENAME eq %IMAGE%" 2>nul | find /I "%IMAGE%" >nul
if errorlevel 1 exit /b 0
echo Existing %IMAGE% is running - stopping it...
taskkill /IM %IMAGE% /F >nul 2>&1
set "WAITED=0"
:stop_wait
tasklist /FI "IMAGENAME eq %IMAGE%" 2>nul | find /I "%IMAGE%" >nul
if errorlevel 1 exit /b 0
if !WAITED! GEQ 10 goto :stop_elevated
timeout /t 1 /nobreak >nul
set /a WAITED+=1
goto :stop_wait

:stop_elevated
echo Still running ^(elevated instance^) - requesting Administrator to stop it...
powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process cmd -Verb RunAs -Wait -ArgumentList '/c taskkill /F /IM %IMAGE%'"
set "WAITED=0"
:stop_wait_elevated
tasklist /FI "IMAGENAME eq %IMAGE%" 2>nul | find /I "%IMAGE%" >nul
if errorlevel 1 exit /b 0
if !WAITED! GEQ 10 goto :stop_failed
timeout /t 1 /nobreak >nul
set /a WAITED+=1
goto :stop_wait_elevated

:stop_failed
echo [ERROR] Could not stop the running %IMAGE%.
echo         Exit it manually ^(tray icon -^> right-click -^> Exit^) and retry.
exit /b 1
