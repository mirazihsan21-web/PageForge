# Build the PageForge engine and run its tests.
#   .\build.ps1            build (Release)
#   .\build.ps1 -Test      build + run ctest
param([switch]$Test)
$ErrorActionPreference = 'Stop'

# Make sure MinGW-w64 (WinLibs) and CMake are on PATH even in an old shell.
$winlibs = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Directory -Filter 'BrechtSanders.WinLibs*' -ErrorAction SilentlyContinue |
    Select-Object -First 1
if ($winlibs) { $env:Path = "$($winlibs.FullName)\mingw64\bin;$env:Path" }
if (Test-Path 'C:\Program Files\CMake\bin') { $env:Path = "C:\Program Files\CMake\bin;$env:Path" }

$root = $PSScriptRoot
cmake -S "$root\engine" -B "$root\engine\build" -G Ninja -DCMAKE_BUILD_TYPE=Release
if ($LASTEXITCODE) { exit $LASTEXITCODE }
cmake --build "$root\engine\build"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
if ($Test) {
    ctest --test-dir "$root\engine\build" --output-on-failure
    exit $LASTEXITCODE
}
