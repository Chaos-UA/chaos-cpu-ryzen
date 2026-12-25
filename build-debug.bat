@echo off
setlocal
cd /d "%~dp0"
title Chaos CPU DEBUG build
echo === Chaos CPU DEBUG build - logging compiled in ===
echo Same optimized Release binary, with debug logging enabled.
echo.
set "CHAOS_ENABLE_LOGGING=ON"
call build.bat %~1
exit /b %errorlevel%
