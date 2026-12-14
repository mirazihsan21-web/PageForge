# Build, test and package PageForge into a zip that runs on any 64-bit Windows 10/11 PC.
#   .\package.ps1            -> dist\PageForge-<version>-win64.zip
#   .\package.ps1 -SkipTests
param([switch]$SkipTests)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$version = '1.0.0'
$name = "PageForge-$version-win64"
$dist = Join-Path $root 'dist'
$out = Join-Path $dist $name

if ($SkipTests) { & "$root\build.ps1" } else { & "$root\build.ps1" -Test }
if ($LASTEXITCODE) { throw "build or tests failed" }

if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory -Force "$out\bin", "$out\docs" | Out-Null

# Programs (statically linked: no MinGW or Visual C++ runtime needed)
foreach ($exe in 'pfcache', 'pfbench', 'pfhog', 'pageforge', 'productdb') {
    Copy-Item "$root\engine\build\$exe.exe" "$out\bin\"
}
# Dashboard (needs Node.js 18+, no npm packages)
Copy-Item -Recurse "$root\server" "$out\server"
Copy-Item -Recurse "$root\web" "$out\web"
# Docs
Copy-Item "$root\README.md", "$root\LICENSE" "$out\"
Copy-Item "$root\docs\*.md" "$out\docs\"
Copy-Item -Recurse "$root\docs\img" "$out\docs\img"
# Library headers, for programs that want pf::Memory directly
New-Item -ItemType Directory -Force "$out\include" | Out-Null
Copy-Item "$root\engine\src\lib\memory.hpp" "$out\include\"

# One-click starters (plain ASCII, so the encoding cannot go wrong)
$cache = @'
@echo off
rem Starts the PageForge cache on port 6379. Options: bin\pfcache.exe --help
cd /d "%~dp0"
bin\pfcache.exe %*
pause
'@
$dash = @'
@echo off
rem Opens the PageForge dashboard at http://localhost:7323 (needs Node.js 18+).
cd /d "%~dp0"
where node >nul 2>nul || (echo Node.js is needed for the dashboard: https://nodejs.org & pause & exit /b 1)
set PAGEFORGE_BIN=%~dp0bin
start "" http://localhost:7323
node server\server.js
'@
[IO.File]::WriteAllText("$out\Start cache.cmd", $cache, [Text.Encoding]::ASCII)
[IO.File]::WriteAllText("$out\Start dashboard.cmd", $dash, [Text.Encoding]::ASCII)

$zip = "$dist\$name.zip"
if (Test-Path $zip) { Remove-Item $zip }
# Windows' own tar writes standard zips (Compress-Archive in PowerShell 5.1
# stores backslashes in paths, which other unzip tools mangle).
& "$env:SystemRoot\System32\tar.exe" -a -c -f $zip -C $dist $name
if ($LASTEXITCODE) { throw "zip failed" }
$mb = [math]::Round((Get-Item $zip).Length / 1MB, 1)
Write-Host "Packaged $zip ($mb MB)"
