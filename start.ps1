# Start the PageForge dashboard (builds the engine first if it is missing).
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
if (-not (Test-Path "$root\engine\build\pageforge.exe")) { & "$root\build.ps1" }
Start-Process "http://localhost:7323"
node "$root\server\server.js"
