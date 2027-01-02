# package_release.ps1 — Build a fully standalone gba.exe.
#
# Static-links SDL2 + libstdc++ + libgcc + libwinpthread so the
# released binary has zero third-party DLL dependencies. The dev
# tree's `build/` keeps using the dynamic link; this script always
# uses a separate `build-release/` so the two don't fight.
#
# Output: gba.exe in the engine checkout.
#
# Usage:
#   .\tools\package_release.ps1
#   .\tools\package_release.ps1 -Version v0.1.0 -BuildDir build-release

param(
    [string]$Version  = "v0.1.0",
    [string]$BuildDir = "build-release",
    [string]$Python = "python"
)

$ErrorActionPreference = "Stop"

$Root      = Resolve-Path (Join-Path $PSScriptRoot "..")
$BuildPath = Join-Path $Root $BuildDir
$ExeOut    = Join-Path $Root "gba.exe"
$MingwBin  = "C:\msys64\mingw64\bin"

$env:PATH = "$MingwBin;$env:PATH"

# Configure (idempotent — only runs if the build dir is fresh).
if (-not (Test-Path (Join-Path $BuildPath "CMakeCache.txt"))) {
    & "$MingwBin\cmake.exe" -S $Root -B $BuildPath -G Ninja `
        -DCMAKE_BUILD_TYPE=Release `
        -DGBARECOMP_BUILD_PROFILE=release `
        -DGBARECOMP_EXECUTION_PROFILE=hle `
        -DGBARECOMP_STATIC_RELEASE=ON `
        "-DCMAKE_EXE_LINKER_FLAGS=-static -static-libgcc -static-libstdc++"
    if ($LASTEXITCODE -ne 0) { throw "Release configure failed ($LASTEXITCODE)." }
}

# Build only what we ship.
& $Python (Join-Path $PSScriptRoot 'require_release.py') --build-dir $BuildPath
if ($LASTEXITCODE -ne 0) { throw 'Release profile validation failed.' }
& "$MingwBin\cmake.exe" --build $BuildPath --target bios_smoke
if ($LASTEXITCODE -ne 0) { throw "Release build failed ($LASTEXITCODE)." }

# Strip debug symbols — knocks the static-linked binary from ~6 MB
# down to ~2 MB without affecting behavior.
$BuiltExe = Join-Path $BuildPath "bios_smoke.exe"
& "$MingwBin\strip.exe" $BuiltExe

# A player's computer has only Windows' own libraries. Refuse anything else.
. (Join-Path $Root 'external/shared-cores/recomp-platform-core/windows/PackageCheck.ps1')
$env:RECOMP_PYTHON = (Get-Command $Python -ErrorAction Stop).Source
$Stage = Join-Path $BuildPath 'release-stage'
if (Test-Path -LiteralPath $Stage) { Remove-Item -LiteralPath $Stage -Recurse -Force }
New-Item -ItemType Directory -Path $Stage | Out-Null
Copy-Item -LiteralPath $BuiltExe -Destination $Stage
Write-Host (Assert-RecompPackage -StageDir $Stage)

# Rename to gba.exe and drop in the repo root.
if (Test-Path $ExeOut) {
    Remove-Item -Force $ExeOut
}
Copy-Item $BuiltExe $ExeOut

Write-Host ""
Write-Host "Built standalone: $ExeOut"
Get-Item $ExeOut | Format-List FullName, Length
