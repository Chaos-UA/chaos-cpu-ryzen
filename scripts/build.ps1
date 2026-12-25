# Build Chaos CPU (Release/x64). Finds CMake from PATH or the VS install.
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

$cmd = Get-Command cmake -ErrorAction SilentlyContinue
$cmake = if ($cmd) { $cmd.Source } else { $null }
if (-not $cmake) {
    $cand = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\*\*\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cand) { $cmake = $cand.FullName }
}
if (-not $cmake) { throw "cmake not found (install Visual Studio with C++ workload or CMake)" }

& $cmake -S $root -B "$root\build" -G "Visual Studio 18 2026" -A x64
if ($LASTEXITCODE -ne 0) {
    # Fall back to whatever VS2022-era generator exists on this machine.
    & $cmake -S $root -B "$root\build" -A x64
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
}
& $cmake --build "$root\build" --config Release
if ($LASTEXITCODE -ne 0) { throw "build failed" }
Write-Host "Built: $root\build\Release\ChaosCPU.exe"
Write-Host "Note: run it elevated (scheduled task 'highest privileges' or the in-app Restart-as-admin button)."
