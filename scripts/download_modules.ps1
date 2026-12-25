# Downloads the official signed PawnIO modules (0.2.12) and extracts RyzenSMU.bin
# into assets\modules\. The driver only accepts signed modules, so always use
# the official release, never a self-compiled blob.
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dest = Join-Path $root "assets\modules"
New-Item -ItemType Directory -Force $dest | Out-Null
$zip = Join-Path $env:TEMP "pawnio_modules.zip"
$ProgressPreference = "SilentlyContinue"
Invoke-WebRequest "https://github.com/namazso/PawnIO.Modules/releases/download/0.2.12/release_0_2_12.zip" -OutFile $zip -Headers @{"User-Agent"="chaos-cpu"}
$extract = Join-Path $env:TEMP "pawnio_modules_extract"
Expand-Archive -Force $zip $extract
Copy-Item (Join-Path $extract "RyzenSMU.bin") (Join-Path $dest "RyzenSMU.bin") -Force
Write-Host "OK: $(Join-Path $dest 'RyzenSMU.bin')"
Get-FileHash (Join-Path $dest "RyzenSMU.bin") -Algorithm SHA256 | Format-List Hash, Path
