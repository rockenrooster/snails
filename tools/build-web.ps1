# Builds the browser version into build\web\site: index.html, the game code (two WebAssembly
# builds: snails.* uses WebAssembly tail calls, snails-compat.* runs on browsers without them),
# the three game files, the manifest and the icons.  Uses the shared emsdk at
# D:\Stuff\DevFolder\emsdk (read only).
#   tools\build-web.ps1 [-Emsdk <folder>] [-NodeCli]
#   -NodeCli also builds build\web\cli_node.js: tools/cli.cpp for Node, for headless checks.
param(
    [string]$Emsdk = 'D:\Stuff\DevFolder\emsdk',
    [switch]$NodeCli
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$emscripten = Join-Path $Emsdk 'upstream\emscripten'
if (-not (Test-Path (Join-Path $emscripten 'em++.exe'))) { throw "no Emscripten in $Emsdk" }
$env:EMSDK = $Emsdk
$env:EM_CONFIG = Join-Path $Emsdk '.emscripten'
$env:PATH = "$emscripten;$env:PATH"
$emcc = Join-Path $emscripten 'em++.exe'

$out = Join-Path $root 'build\web'
$site = Join-Path $out 'site'
New-Item -ItemType Directory -Force $site | Out-Null
$core = 'game', 'machine', 'cpu', 'jit_a64', 'jit_wasm', 'natives', 'palm', 'pe' | ForEach-Object { Join-Path $root "core\$_.cpp" }
$common = @('-std=c++17', '-O3', '-fno-exceptions', '-I', (Join-Path $root 'core'),
            '-sALLOW_MEMORY_GROWTH=1', '-sINITIAL_MEMORY=134217728', '-sSTACK_SIZE=1048576',
            '-sALLOW_TABLE_GROWTH=1')
$page = @('-sMODULARIZE=1', '-sEXPORT_NAME=Snails', '-sENVIRONMENT=web', '-sFILESYSTEM=0',
          '-sEXPORTED_RUNTIME_METHODS=HEAPU8,HEAP16,UTF8ToString')
$main = Join-Path $root 'web\web_main.cpp'

& $emcc @common @page -mtail-call $main @core -o (Join-Path $site 'snails.js')
if ($LASTEXITCODE) { throw 'emcc (tail calls) failed' }
& $emcc @common @page $main @core -o (Join-Path $site 'snails-compat.js')
if ($LASTEXITCODE) { throw 'emcc (compat) failed' }
if ($NodeCli) {
    & $emcc @common -mtail-call '-sENVIRONMENT=node' '-sNODERAWFS=1' (Join-Path $root 'tools\cli.cpp') @core `
        -o (Join-Path $out 'cli_node.js')
    if ($LASTEXITCODE) { throw 'emcc (node cli) failed' }
}
foreach ($f in 'index.html', 'manifest.webmanifest', 'icon-180.png', 'icon-192.png', 'icon-512.png') {
    Copy-Item (Join-Path $root "web\$f") $site -Force
}
foreach ($f in 'Snails480x320.prc', 'SnailsCDataDB480.pdb', 'SnailsDDataDB480x320.pdb') {
    Copy-Item (Join-Path $root $f) $site -Force
}
$wasm = (Get-Item (Join-Path $site 'snails.wasm')).Length
Write-Host ("[web] {0} (snails.wasm {1:N0} KB)" -f $site, ($wasm / 1KB))
