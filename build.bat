@echo off
setlocal EnableDelayedExpansion
cd /d "%~dp0"
title Chaos CPU build

echo === Chaos CPU build ===
if not defined CHAOS_ENABLE_LOGGING set "CHAOS_ENABLE_LOGGING=OFF"
echo Logging compiled in: !CHAOS_ENABLE_LOGGING!  ^(build-debug.bat turns it ON^)
echo.

rem --- Refuse to build while the tray app is running: it locks the exe.
tasklist /FI "IMAGENAME eq ChaosCPU.exe" 2>nul | find /I "ChaosCPU.exe" >nul
if not errorlevel 1 (
    echo [ERROR] ChaosCPU.exe is currently running ^(tray icon^).
    echo         Exit it first: tray icon -^> right-click -^> Exit, then run this again.
    goto :fail
)
rem Detect the previous output name during upgrades.
tasklist /FI "IMAGENAME eq ChaosCpuTray.exe" 2>nul | find /I "ChaosCpuTray.exe" >nul
if not errorlevel 1 (
    echo [ERROR] The previous ChaosCpuTray.exe is still running ^(tray icon^).
    echo         Exit it first: tray icon -^> right-click -^> Exit, then run this again.
    goto :fail
)

rem --- Locate the PawnIO RyzenSMU module (download official signed release if missing).
if not exist "assets\modules\RyzenSMU.bin" (
    echo RyzenSMU.bin not found - downloading official signed module...
    powershell -ExecutionPolicy Bypass -File "scripts\download_modules.ps1"
    if errorlevel 1 (
        echo [ERROR] Module download failed. Check internet connection and retry.
        goto :fail
    )
)

rem --- Find cmake: PATH first, then VS-bundled CMake (via vswhere, then known folders).
set "CMAKE="
where cmake >nul 2>&1 && set "CMAKE=cmake"
if not defined CMAKE (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    if exist "!VSWHERE!" (
        for /f "usebackq delims=" %%I in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%I"
    )
)
if not defined CMAKE if defined VSINSTALL (
    if exist "!VSINSTALL!\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" set "CMAKE=!VSINSTALL!\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
)
if not defined CMAKE (
    for %%D in ("18" "2022\17") do (
        for /d %%E in ("%ProgramFiles%\Microsoft Visual Studio\%%D\*\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin") do (
            if exist "%%~E\cmake.exe" set "CMAKE=%%~E\cmake.exe"
        )
    )
)
if not defined CMAKE (
    echo [ERROR] cmake not found. Install Visual Studio ^(C++ workload^) or CMake, then retry.
    goto :fail
)
echo Using cmake: %CMAKE%

rem --- Pick the VS generator matching the installed VS major version (fallback: default).
set "GEN="
if defined VSINSTALL (
    for /f "usebackq tokens=1 delims=." %%V in (`"!VSWHERE!" -latest -products * -property installationVersion`) do set "VSMAJOR=%%V"
)
if "!VSMAJOR!"=="18" set "GEN=Visual Studio 18 2026"
if "!VSMAJOR!"=="17" set "GEN=Visual Studio 17 2022"
if "!VSMAJOR!"=="16" set "GEN=Visual Studio 16 2019"

echo.
echo --- Configure ---
if defined GEN (
    "%CMAKE%" -S . -B build -G "!GEN!" -A x64 -DCHAOS_ENABLE_LOGGING=!CHAOS_ENABLE_LOGGING!
) else (
    "%CMAKE%" -S . -B build -A x64 -DCHAOS_ENABLE_LOGGING=!CHAOS_ENABLE_LOGGING!
)
if errorlevel 1 (
    echo [ERROR] CMake configure failed.
    goto :fail
)

echo.
echo --- Build Release ---
"%CMAKE%" --build build --config Release
if errorlevel 1 (
    echo.
    echo [ERROR] Build failed ^(see compiler output above^).
    goto :fail
)

echo.
echo === BUILD OK: %CD%\build\Release\ChaosCPU.exe ===
echo Run it - it will self-elevate via UAC on start.
goto :done

:fail
set "EXITCODE=1"
goto :finish

:done
set "EXITCODE=0"

:finish
if /I not "%~1"=="nopause" pause
exit /b %EXITCODE%
