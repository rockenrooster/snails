# Builds the Windows player (one static Snails.exe) into build\windows, with the three game files
# copied next to it.  Needs g++ for MinGW-w64 UCRT (e.g. WinLibs) and SDL2 for ucrt64
# (MSYS2 package mingw-w64-ucrt-x86_64-SDL2; set SDL2_DIR if it is not in C:\msys64\ucrt64).
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$sdl = if ($env:SDL2_DIR) { $env:SDL2_DIR } else { 'C:/msys64/ucrt64' }
$out = Join-Path $root 'build\windows'
New-Item -ItemType Directory -Force $out | Out-Null
$src = 'desktop/main.cpp', 'core/game.cpp', 'core/machine.cpp', 'core/cpu.cpp', 'core/jit_a64.cpp',
       'core/natives.cpp', 'core/palm.cpp', 'core/pe.cpp' | ForEach-Object { Join-Path $root $_ }
& g++ -std=c++17 -O3 -s -I (Join-Path $root 'core') "-I$sdl/include/SDL2" -Dmain=SDL_main `
    -o (Join-Path $out 'Snails.exe') @src -static -mwindows -lmingw32 "$sdl/lib/libSDL2main.a" `
    "$sdl/lib/libSDL2.a" -lm -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lversion `
    -luuid -ladvapi32 -lsetupapi -lshell32 -ldinput8
if ($LASTEXITCODE -ne 0) { throw 'build failed' }
foreach ($f in 'Snails480x320.prc', 'SnailsCDataDB480.pdb', 'SnailsDDataDB480x320.pdb') {
    Copy-Item (Join-Path $root $f) $out
}
Write-Host "built $out\Snails.exe"
