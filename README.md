# Snails (PDAmill, Palm OS 5, 480x320) for Android, Windows and the browser

Play in the browser: **https://rockenrooster.github.io/snails/**

Runs the original game - PDAmill's 2004 artillery game, released as freeware in 2008 - on modern
devices from its three Palm files, unchanged:

```
Snails480x320.prc          the Palm app: a 68k "Firefly / PalmGOS Extender" + the registration record
SnailsCDataDB480.pdb       the game engine, an ARM Windows-CE executable (355 KB)
SnailsDDataDB480x320.pdb   data.zip: sprites, levels, missions, sounds, music
```

The 68k extender is re-implemented natively (`core/machine.cpp`) and the ARM engine runs on our
own ARMv5 core: a JIT on 64-bit ARM (Android phones), a JIT to WebAssembly in the browser, a fast
interpreter elsewhere.  No Palm ROM, no emulator, no re-made art or sound: everything you see and
hear is the engine's own output.

## Status

Complete and playable:

* title, **Missions** (3 story campaigns: Moogums' Diary, Mr. Lupeez Wild Ride!, Nooginz in the
  Hood), **Deathmatch** (Robot hunt, Swap and kick, Computer life on all 10 maps), Help,
  Options (both pages), About, Exit, in-game menu (pause, sound/music volume, exit)
* saves: options and mission progress persist (the engine's own file system, see below)
* sound: the engine's FMOD mix (music + effects), 22050 Hz
* touch / mouse as the stylus (tap, drag for aiming and looking), keys and gamepads as the rocker
* the copy is registered: the PRC's record carries the registration (title shows the owner)

Verified: every frame of long runs (menus, a mission, 3000-frame AI-vs-AI matches on all 10
maps) is bit-identical between the AArch64 JIT, the WebAssembly JIT, the fast interpreter and the
reference interpreter - framebuffer and the whole 64 MiB guest memory.

## Performance

Fixed 30 Hz, the game's own frame rate.  Engine time per frame:

| | p50 | p99 | worst |
| --- | --- | --- | --- |
| Motorola One 5G Ace (2020 mid-range), JIT, AI match, in the app | 1.8 ms | 4.4-5.8 ms | 8-17 ms |
| same phone, JIT, all 10 maps, CLI on a big core | 0.55 ms | 2.1 ms | 8.4 ms |
| Ryzen 9 5950X, interpreter (Windows player), AI match | 1.6 ms | 5.3 ms | 15 ms |
| Ryzen 9 5950X, WebAssembly JIT (Node 24), AI match | 0.40 ms | 2.25 ms | 8 ms (plus compiles at the start) |
| Motorola One 5G Ace, Chrome, WebAssembly JIT, AI match | 6-14 ms | 23-29 ms | 30 ms (cap) |

In Chrome on the Moto the page runs on the phone's small cores at low clocks (a web page cannot
ask for the big cores the app pins itself to), so the game's heavy frames (an AI turn, a big
explosion: up to ~9M instructions against ~0.8M for a typical frame) need more than one 30 Hz
slot.  The page therefore computes frames up to two slots ahead of the screen and caps the engine
at ~26 ms per 33 ms slot: in AI matches 1 slot in 720 had no new frame to show (before the
WebAssembly JIT: p50 ~17 ms, ticks up to ~51 ms and frequent late frames).  Faster code there
mostly means lower clocks: the phone's governor slows the cores to the work.

The Android app uses about 11% of one core in a match; the screen is a 480x320 buffer the display
hardware scales and rotates itself (a hardware overlay: no GPU work), and the app does nothing
while paused.  On Android 13+ the engine thread reports its tick times to the OS (performance
hints) so clocks follow the actual work.

Before this rewrite the interpreter ran ~48M ARM instructions/s on the same phone (p99 frame 37 ms,
level loads ~10 s); now ~350M/s in the app with the JIT (level load ~1 s).  In WebAssembly the
interpreter runs ~200M/s on the Ryzen under Node and the JIT ~1.7G/s.

## Build and run

The three game files are not in this repository: put your own copies of `Snails480x320.prc`,
`SnailsCDataDB480.pdb` and `SnailsDDataDB480x320.pdb` in the project root first.

### Android (arm64, armv7, x86_64; Android 8+)

```
cd android
gradle :app:assembleRelease          # e.g. ~/.gradle/wrapper/dists/gradle-8.11.1-bin/*/gradle-8.11.1/bin/gradle
adb install -r app/build/outputs/apk/release/app-release.apk
```

The three game files are copied from the project root into the APK.  JAVA_HOME must point at a
JDK 17; `local.properties` points at the Android SDK.  The release APK is signed with the local
debug key (personal installs).

### Browser (GitHub Pages)

```
powershell -File tools\build-web.ps1        # -> build\web\site (needs the shared emsdk)
pwsh -File tools\publish-pages.ps1          # pushes the site to gh-pages of rockenrooster/snails
```

The site bundles the three game files (the owner's decision, 2026-12-01) and two WebAssembly
builds; browsers with WebAssembly tail calls get the faster one (for code the JIT has not compiled
yet).  Hot code is compiled to WebAssembly at run time (`core/jit_wasm.cpp`, in the background);
`?nojit` runs the interpreter only.  Frames are computed up to two 30 Hz slots before they are
shown (heavy frames borrow time instead of stalling the screen).  Saves live in localStorage.
On a phone the page goes full screen at the first touch (iPhone: Add to Home Screen).  `?stats`
shows, every 2 s: JIT windows compiled and blocks missed, engine milliseconds per slot (p50 /
p99 / max), slots with no new frame ("stalls") and guest instructions per ms.  The site is the
repository's `gh-pages` branch; the source is on `main`, without the game files.

### Windows

```
powershell -File tools\build-windows.ps1     # -> build\windows\Snails.exe + the three files
```

Needs g++ (MinGW-w64 UCRT) and SDL2 for ucrt64 (MSYS2).  `Snails.exe` is self-contained; it
looks for the three game files next to itself.  Full screen: F11 or Alt+Enter.

### Test / benchmark CLI (any platform)

```
g++ -std=c++17 -O3 -Icore -o build/snails_cli tools/cli.cpp core/*.cpp
build/snails_cli --frames 600 --tap 7:178:239 --shot 60:shot.bmp --hash --stats
```

Options: `--tap f:x:y`, `--drag f:x0:y0:x1:y1:n`, `--key f:k[:hold]`, `--script file`,
`--shot f:file.bmp`, `--dump f:file`, `--hash`, `--memhash`, `--stats`, `--saves file`,
`--wav file`, `--pace` (real time, 30 Hz), `--jit`, `--no-natives`, `--ref` (reference
interpreter), `--budget n`.  Every run is silent.  `tools\build-web.ps1 -NodeCli` builds the same
CLI as `build\web\cli_node.js` for Node (`--jit` then uses the WebAssembly JIT); comparing its
`--hash --memhash` output with the native CLI's checks the WebAssembly JIT frame by frame.  The AI-vs-AI soak used for the numbers above:
`printf '5 tap 178 261\n15 tap 240 218\n25 tap 400 295\n35 tap 130 72\n45 tap 400 295\n' > soak.txt`
then `--frames 3000 --script soak.txt --stats` (map rows are 16 px apart from y = 72).

## Controls

| | Android | Windows |
| --- | --- | --- |
| stylus | touch (tap, drag) | left mouse button |
| rocker up/down/left/right | d-pad / WASD on a keyboard | arrows or WASD |
| select | d-pad centre, Enter, gamepad A | Enter or Space |
| hard buttons 1-4 | gamepad X/Y/L1/R1, keys 1-4 | 1-4 |
| leave | Back keeps the game in the background; Exit in the game quits | close the window |

## Saves

The engine keeps `settings.ini` and one `story_N_mission_M` file per mission in its own small file
system (the 'FFFS' database the Palm extender stored them in) and asks the host to persist it
whenever a file changes.  The host writes it to `snails.sav` (Android: the app's files directory;
Windows: `%APPDATA%\Snails\snails.sav`).

## How it works

```
core/palm.*      PRC/PDB parser (the three original files)
core/pe.*        loads the engine PE at 0x100000
core/cpu.*       ARMv5 core: decoded basic blocks, tail-call threaded handlers, literal folding;
                 `interp` is the reference interpreter (all verification runs compare against it)
core/jit_a64.cpp AArch64 JIT: guest r0-r14 in w0-w14, guest NZCV in host NZCV, block chaining
core/jit_wasm.cpp WebAssembly JIT: hot 4 KiB windows of engine code become WebAssembly functions
                 (registers and flags in locals, a br_table over the window's blocks, tight loops
                 as wasm loops, calls through the code's function pointers inlined), compiled in
                 the background
core/natives.cpp native versions of the hottest engine routines (signed divide, memcpy, memset,
                 strncpy, the terrain probe of the physics update): exact, including the stack
                 words and scratch registers they leave
core/machine.*   the extender: memory layout, the `gos` block, call68k services, the file table
core/game.*      what frontends drive: 30 Hz ticks, input queue, audio ring, saves
android/         Kotlin activity + android_main.cpp (vsync pacing, ANativeWindow, AAudio)
desktop/         SDL2 player (Windows)
tools/cli.cpp    headless driver for tests and benchmarks
docs/abi.md      the reverse-engineered interface (read the corrections at the top first)
```

The facts that made the game complete (all in docs/abi.md): the screen is 480x**320** (the old
port said 480, which pushed the bottom HUD off screen and made level loads ask to quit over a
missing `minimapvis480.zbm`); the "display record" the engine checks is the PRC's own `PD02`
#1190 registration record; call68k selectors `0x3C`/`0x3D` are the Palm traps
MemSemaphoreReserve/Release; command results `0x10001` = quit and `0x10002` = persist the file
table; the extender's clock is in milliseconds.

## Legal

The game files are PDAmill's copyright (released as freeware in 2008).  This port is for personal
use with your own copy: the source on `main` does not include them; the web build on `gh-pages`
bundles them (the owner's decision, 2026-12-01).  Nothing here is suitable for a store release
without permission.  No Palm OS ROM is used.
