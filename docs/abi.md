# Snails runtime ABI

Everything in this document was read out of the three files in the project root
and then *executed* (desktop harness + C++ core), not guessed. Addresses are
virtual addresses in the loaded ARM image (`ImageBase 0x100000`); 68k addresses
are offsets in the loaded `code#1` resource.

## 0. Corrections (2026-12-01 rewrite) - read these first

Sections 1-12 below are the prototype's investigation log.  Reading the 68k extender's
event loop and services (`build/listing68k.txt`) showed several of its conclusions were wrong;
`core/machine.cpp` implements the corrected interface:

1. **Screen height.**  The validator at `0x1432A4` takes the landscape path for a 'L' record
   with `gos+8 == 480` and builds `{480, gos+0xC, 16, 2, 960, *(gos+4)}`: `gos+0xC` is the
   *height*, 320.  With 480 there the engine drew a 480x480 screen: the bottom HUD (snail,
   team bars, wind) landed off screen, the clip rect was 480x480, and every level load opened
   `minimapvis480.zbm`, which does not exist - that failed open is what set result `0x10001`
   (quit) at the end of the level load (section 12.8 table).  With 320 it opens
   `minimapvis320.zbm` and the load is 17% shorter.
2. **The "display record" is the registration record.**  `gos+0xF5C` points at the PRC's
   resource `PD02` #1190 (`[PDAMILLSYS] MODE=L DMEMMIN DMEMMAX R_ID=... U_NAME=... CRRC=...`);
   the extender locks it at `0x1AD5` and also reads its two memory sizes.  The flip at
   `0x1438D8` checks its CRC: with the real record the engine clears the menu gate `0x1546F8`
   itself (`0x13C0E4`) and the title shows the registered owner instead of "Please register!".
   The prototype's per-frame write of `0x1546F8` is gone.
3. **`0x3C` / `0x3D` are not display commits.**  call68k's `r1` is a Palm trap index relative
   to `sysTrapBase` (or an extender routine): `0xA03C` MemSemaphoreReserve and `0xA03D`
   MemSemaphoreRelease, issued in mode 2 around writes to storage memory (FMOD's lock does
   it too - the "25 presents per audio pump").  The host returns 0.
4. **Command results.**  After every PceNativeCall the extender reads `ctx[0]`: `0x10001` =
   the game asks to quit (`0x143C30`: Exit, or a failed fopen), `0x10002` = the writable file
   table changed (`0x101A30`, after fclose of a written file).  On `0x10002` the extender wrote
   every named slot of `gos+0xF64` into the 'FFFS'/'PD02' database (record unique ID = slot
   index, record = `{name[32], BE size, data}`; `0x3A7B`), then sent command 5 (free),
   reloaded the table (`0x3919`) and sent command 6 (load).  At start-up `0x3919` fills the
   slots (name + record pointer) before command 1, whose `0x101AA8` copies them into the heap.
   The game's files there are `settings.ini` and `story_<s>_mission_<m>`; nothing else needs
   pre-registering - every asset comes from `data.zip` through the engine's own unzip.
5. **Paged memory files.**  `0x311B` opens `SnailsCDataDB` as "firefly.exe" (`gos+0x17C`) and
   `SnailsDDataDB` as "data.zip" (`gos+0x86C`): +0 page count, +4 size, +8 0, +0xC open DB,
   +0x10.. page pointers (32 KiB records), +0x380.. handles.  Both are installed.
6. **The clock** `gos+0x2C` is milliseconds (`TimGetTicks() * 1000 / SysTicksPerSecond()`).
7. **Input.**  Pen: command 3 with `ctx[4] = 0x10000 | 1/2/4` (down/up/move), `ctx[8] =
   y << 16 | x`.  Keys: the extender stores `KeyCurrentState()` in `gos+0x297C` before each
   frame and sends command 3 with `0x20000 | (down ? 0x8000 : 0) | key` - 1 up (pageUp),
   2 down (pageDown), 3 left (`0x40000`), 4 right (`0x80000`), 5 select (`0x100000`), 7-10
   hard keys 1-4 (`0x8`, `0x10`, `0x20`, `0x40`).  Exit: `gos+0x2980 = -1` (system stop) or
   0, then command 4.
8. **Modes.**  The extender sets `gos+0x178` to 1 when the Palm sound manager exists (mode 1:
   one message or one timer per command 2, sound requests serviced through the request block)
   or 0 (no sound).  Mode 2 (the port's choice) drains every message and due timer per call
   and brackets storage writes with the semaphore traps; both modes reach the same game code.
9. **Audio.**  `0x114B20(dest, frames)` always mixes one fixed `0x800`-sample block
   (`FSOUND_Update([r7+0x28] * 0x800)`) and copies `frames` of it, so the host keeps a ring
   buffer and pumps a block whenever it runs low instead of once per frame.

## 1. What the three files contain

| File | Content |
| --- | --- |
| `Snails480x320.prc` | Palm OS 5 application, creator `PD02`. 13 resources in a 10-byte entry table. `code#1` = 19,234 bytes of Motorola 68k: the **Firefly / PalmGOS Extender v2.0**, not the game. |
| `SnailsCDataDB480.pdb` | 11 records concatenated = 355,328-byte ARM **Windows-CE PE** (`machine 0x01C0`, subsystem 9, `ImageBase 0x100000`, entry RVA `0x2854`, 2,710 HIGHLOW relocations, no imports/exports, 5 sections). This is the game engine. |
| `SnailsDDataDB480x320.pdb` | 95 records = 3,092,060-byte ZIP with 290 entries: 167 `.zbm` sprites, 91 `.wav`, 10 `.lev`, 5 `.xm`, `weapons.dat`, `ui/*`. |

The 68k code loads the data PDBs, loads and relocates the PE, builds the shared
context described below, and calls the engine through `sysTrapPceNativeCall`.

## 2. Loading the engine

* Sections must be placed at their **RVAs**, not at their file offsets (the file
  has `.text` at 0x400 but RVA 0x1000). Mapping the raw file at 0x100000 executes
  data; this was the first bring-up bug.
* All internal pointers are link-time addresses (`0x100000 + RVA`), so at load
  base `0x100000` the 2,710 HIGHLOW relocations are a no-op. The C++ loader
  applies the delta anyway so the image can be moved.
* `SizeOfImage` = `0x5C000` (376,832 bytes); entry = `0x102854`.

### Entry trampoline (`0x102854`)

```
push  {r1-r8,sb,sl,fp,lr}
mov   r4, r0                  ; r0 = userData (the 20-byte command block)
mov   r5, r1
ldr   r1, [r1, #0x10]         ; r1 = gos struct pointer
ldr   r1, [r1, #0x24]         ; r1 = ARM stack top the host allocated
mov   r0, sp
mov   sp, r1                  ; switch to the engine's own stack
str   r0, [sp, #-4]!          ; save the caller's SP on that stack
bl    0x101000                ; the real dispatcher
ldr   sp, [sp]
pop   {r1-r8,sb,sl,fp,pc}
```

### Dispatcher (`0x101000`)

```
push  {r4-r6,lr}
mov   r4, r0                  ; userData
str   r1, [gos_global]        ; 0x157F14
str   r2, [call68k_global]    ; 0x157F18  (r2 = call68KFuncP)
str   r3, [emulstate_global]  ; 0x157F20
ldr   r3, [r4]                ; command
ldr   r3, [table, r3, lsl #2] ; 7-entry table at 0x157EF4 (VMA 0x157EF4)
blx   r3
bl    0x104034                ; flush the display request block (see §5)
mov   r0, #0
pop   {r4-r6,pc}
```

## 3. The command block (`userData`, 20 bytes, little-endian)

| Offset | Meaning |
| --- | --- |
| `+0x00` | command (0..6) |
| `+0x04` | argument / flags |
| `+0x08` | arg 1 -- for command 3: `(y << 16) \| x` pen position |
| `+0x0C` | arg 2 |
| `+0x10` | pointer to the `gos` struct |

Commands (little-endian integers; the 68k side writes them big-endian, which is
why the extender's `0x0N000000` stores appear as `N` to the ARM):

| # | Handler | Purpose | Verified behaviour |
| --- | --- | --- | --- |
| 0 | `0x1DD0` | ping / capability | sets a scratch field, returns |
| 1 | `0x1E28` | init | calls `0x2594` (heap init), `0x1BA0` (first frame), `0x1E74`, `0x433D8`, then sets a global and returns 0 |
| 2 | `0x434B4` | message | |
| 3 | `0x434C4` | input | extender's `0x2E45` writes `userData[2] = (y<<16)\|x` and sets bit 16 of `userData[4]` |
| 4 | `0x1E54` | exit | |
| 5 | `0x1B54` | sound / object sweep | walks 0x34-byte records from `gos+0xF64`, releasing entries whose first byte is non-zero |
| 6 | `0x1B9C` | frame | `0x1AA8`: same 0x34-stride table; per entry byteswaps a field, calls `0x1F58`, copies a NUL-terminated string |

The handlers run with `sp = *(gos+0x24)`. Each call is independent: the entry
point may be re-entered for every command.

## 4. The `gos` shared struct (0x299C bytes, allocated by the extender)

The extender allocates `0x299C` bytes (68k `MemPtrNew` at `0x1E65`) and stores it
in the command block at `+0x10`. The ARM reads it **little-endian**; the 68k side
stores every 32-bit field byte-swapped (the `lsr #8 / andi #$ff00 / lsl #8`
dance at `0x2827`, `0x285F`, `0x28A1`, ¦). Consequence for a host: write values
in ARM order.

Fields proven by execution:

| Offset | Type | Meaning |
| --- | --- | --- |
| `+0x04` | ptr | **the screen**: `0x1011ac` stores 16-bit pixels at `*(gos+4) + offset`, and the fatal handler (`0x102750`, `0x102774`) fills the same buffer with `0x33`/`0xFF` patterns. It is *not* the heap base. |
| `+0x24` | ptr | ARM stack pointer (the extender writes an `MemPtrNew` block here) |
| `+0x28` | u32 | ticks per second; the extender writes `100` |
| `+0x30` | ptr | display request block (see §5) |
| `+0x34` | u32 | heap chunk count (68k longword; extender `0x4885` does `addq.l #1,$34(a0)`) |
| `+0x38 + i*16` | ptr | chunk *i* base, temporary slot the extender fills before the record is committed (`0x482F`) |
| `+0x3c + i*16` | ptr | chunk *i* base (`0x484F`); the ARM reads it at `0x102608` and byte-swaps it |
| `+0x40 + i*16` | u32 | chunk *i* commit flag, `1` (`0x487F`/`0x4881`) |
| `+0x44 + i*16` | u32 | chunk *i* size (`0x485B`); read and byte-swapped at `0x102604` |
| `+0xF64` | array | engine object table, 0x34-byte stride, walked by commands 5/6 |
| `+0x178` | u32 | display mode: 1 = "Frg1" (set when the engine reports tag `Frg1`), 2 = the harsher mode the extender picks for tag `Frg2`. The engine only ever reads it at `0x101140`. |
| `+0x2964` | ptr | `DlkGetSyncInfo` result (bswapped) |
| `+0x2968` | ptr | event/queue pointer (bswapped) |
| `+0x296C` | u32 | 2 -- bytes per pixel |
| `+0x2970` | u32 | screen width: `0x80020000` (ARM 0x280 = 640) or `0x40010000` (ARM 0x140 = 320) depending on the device |
| `+0x2974` | u32 | display flags from `PrefGetPreference` |
| `+0x2978` | u32 | engine build tag: `D051`, `Frg1`, `Frg2`, `H101`, `22iZ`, `5TnT`, `TnT5` |
| `+0x2984`, `+0x2988` | ptr | 68k code pointers the engine calls through `call68KFuncP` (bswapped); the extender computes them from its own PC at `0x2895`/`0x28D7` (`+0x67E`/`+0x79C`), which is `0x2F19`/`0x3079` with the resource at offset 0. Only `+0x2984` is used during init. |
| `+0x298C`¦`+0x2998` | ptr | engine-owned words: the engine reads `+0x298C` and writes `+0x2990`, `+0x2994`, `+0x2998` (pc `0x101370`¦) |

The chunk table was pinned down from the extender's own writer rather than by
guessing: `0x4829` reads the count, shifts it by 4 to get a byte offset, and
stores the freshly allocated chunk at the temporary slot `+0x38`; `0x484F`
copies it to `+0x3c` and `0x485B` stores the size at `+0x44`. Every one of those
fields is a native 68k longword, so it sits in memory big-endian and the ARM
side byte-swaps all of them (`0x1025D8`--`0x1025F0` for the count,
`0x102604`--`0x102644` for size and base). A record is therefore 16 bytes,
base at `+0x3c` and size at `+0x44`.

The engine's heap is a compact allocator whose block headers carry the size in
the top five bits of the first word (`bic r3, r3, #0xf8000000` all over
`0x102060`--`0x102150`). `0x2594` initialises it from the chunk table and logs

```
"Not enought memory, r:%d %s"
"Total: %d Allocd: %d"
```

before halting in `b .` at `0x102808` when it runs out. Feeding it the chunk
table above moves it past the out-of-memory panic and into chunk setup, which is
where the remaining work is (§8).

## 5. Display: where the pixels actually go

The engine has **two** display paths and `gos+0x178` selects between them. The
dispatcher tail is `0x101134`:

```
0x10113c  r1 = *(0x157f14)          ; gos
0x101140  r3 = [r1, #0x178]         ; mode
0x101144  cmp r3, #2
0x101148  bne 0x101164              ; mode != 2 -> call 0x1010d4
0x10114c  cmp r0, #0
0x101150  beq 0x101158
0x101154  bl  0x101074              ; mode 2 path
```

* **mode 2** (`0x101074`) and **mode 1** (`0x1010d4`) are identical except for the
  selector: both call the extender through `*(0x157f18)` with `r1 = 0x3C` (mode 2)
  or `0x3D` (mode 1), one argument `1` and `r3 = 4`:
  `call68K(*(0x157f20), 0x3C|0x3D, &{1}, 4)`. That is the engine's **frame
  commit**; this host implements both as `Host::frames_` and returns 0.
* Drawing itself is direct: `0x1011ac: ldr r3,[r3,#4]` loads `*(gos+4)` and
  `0x1011bc: strh r11,[r3]` writes a 16-bit pixel there. So the host must point
  `gos+4` at a real 480x320x2 buffer (this port uses `0x00440000`); pointing it at
  the heap base makes every frame overwrite the allocator's headers.
* `0x104034` (called at the end of `0x101000` after every command) only does
  anything when `gos+0x178 == 1`: it walks the request block. In mode 2 it
  returns immediately at `0x104048`.

## 5a. Display request block (`*(gos+0x30)`)

After every command the dispatcher calls `0x104034`:

```
if (gos->[0x178] == 1 && req->[0] != 0 && emulstate_global) {
    length = bswap(req->[4]);
    blit(req + 0xC, length);      // 0x14B20
    req->[0] = 0;
}
```

so the engine hands the host runs of **16-bit pixels** in a struct:

| Offset | Meaning |
| --- | --- |
| `+0x00` | pending flag / request type (host clears it) |
| `+0x04` | pixel count (ARM order; the extender byte-swaps it) |
| `+0x08` | buffer pointer the extender swaps for double buffering (`0x659`) |
| `+0x0C` | pixel data, RGB565, little-endian |

`0x14B20` computes the destination as `req->[0x28] * stride` and copies
`length * 2` bytes, i.e. one span of a row per request.

## 6. `call68KFuncP`

`r2` at the entry is the 68k callback pointer; the engine stores it at
`0x157F18` and calls it as `(funcP, argListP, argSize)`. The marshalling is
visible at `0x101D80`--`0x101DA8`: `r1` = the selector, `r2` = pointer to the
arguments on the ARM stack, `r3` = argument byte count, return address in `r14`,
result in `r0`.

Once the heap table was correct the engine did call back: **8 calls during
init**, all from `0x101DAC`, all `selector = 0`, `size = 4`, `args[0] = 1`. The
selector is 0 because the engine loads it from `gos+0x2984`/`+0x2988`, which the
extender fills with two 68k code pointers; a host that does not run 68k code has
to put its own selectors there and implement the two services. Everything else
observed so far still goes through `gos` and the request block.

## 7. Engine diagnostics

* `0x1012DC(level, length, ptr, ...)` -- the engine's formatted logger; it builds
  its message with `vsprintf` into a 0x210-byte stack buffer and sends it out.
* `0x103FBC(level, fmt, ...)` -- the printf-style entry used for the OOM and
  RIFF/WAV diagnostics.
* `0x102724` -- out-of-memory handler: fills the arena with `0x33` (heap) and
  `0xFF` (headers) patterns, logs, then `b .` at `0x102808`.
* Strings of interest in `.rdata`: `"Not enought memory,r:%d %s"`,
  `"Total: %d Allocd: %d"`, `"FSOUND P¦"`, `"RIFF"`, `"fmt "`, `"data"`.

## 8. Open items

1. ~~Heap chunk records.~~ **Solved.** The records are 16 bytes at `gos+0x3c`,
   big-endian, and the count is byte-swapped too; see §4. With the correct table
   the allocator initialises all ten chunks and init runs 406,854 instructions
   instead of 48,943.
2. ~~The 68k service at `gos+0x2984` -- the file read.~~ **Implemented.** The
   engine calls it with the constant argument `1`; the real request is in four
   `gos` words that the wrapper at `0x101354` fills in before each call:

   | `gos` | meaning |
   | --- | --- |
   | `+0x298c` | address of the fetched bytes (the host owns this word) |
   | `+0x2990` | byte offset, byte-swapped |
   | `+0x2994` | byte count, byte-swapped |
   | `+0x2998` | file reference |
   | `+0x2984` | the selector the host installs (this port uses `0x534E5201`) |

   The wrapper returns `gos+0x298c`, so the host must leave a valid buffer there;
   with it zero every resource read handed the engine address 0 (a mapped page of
   zeros). The host now points it at a 64 KiB scratch buffer at `0x005E0000`,
   serves `count` bytes of the archive for `offset` into that buffer before each
   call and returns 0. The eight init reads (offsets 0,4,6,8,10,12,16,20 with
   counts 4,2,2,2,2,4,4,2) now return real archive bytes.

3. ~~The level list is never built.~~ **Solved -- the real cause was the file
   table.** `gos+0xf64` holds the engine's own **open-file table**: 128 slots of
   0x34 bytes, `name` at +0 (a zero first byte means a free slot), `size` at
   +0x20 and the data pointer at +0x2c. `0x101728` looks a name up by `strcmp`
   over the 128 slots; `0x1016a4` registers a new one; `0x101780` reads straight
   out of memory (`[[file+4]+0x2c] + offset`, size `[[file+4]+0x20]`); `0x1017b8`
   seeks. The table ends at `gos+0x2964`, immediately below the service slots --
   the extender owned it.

   The engine's VFS is provider-based: `[0x154990]` is the file-system object
   (`+0` provider array, `+4` count), it registers two providers
   (`vtable 0x14df70`, `0x14df58`) and `0x144ab0` walks them calling vtable slot
   1. The second provider's `find` (`0x1448e0`) opens through the slot table.
   `0x143c50(name, mode)` is the engine's own open; it refuses a name that is not
   already in the table unless the mode contains `'w'`
   (`0x101978 strchr(mode,'w')`), and init opens everything with `"rb"`. So the
   extender had to **pre-register** the resource list. Its init then closes every
   handle (`0x101aa8`, the `strb #0` at `0x101b18`), which wiped the table and
   left the level list empty: `0x129628` formatted `"levels/%s"` from element 0 of
   the empty vector at `[ctx+0x1b8]` and dereferenced `0xABABABAB`.

   This port now mounts the 290 extracted assets into the table at boot
   (`build/gamedata/assets`, root-level files first, `/` and `\` written as
   `'~'` because `0x101940` normalises them that way, data copied into a 8 MiB
   arena at `0x01000000`) and re-binds a slot whenever the engine clears its
   name, so the registry survives the close-all. With that in place
   `0x129638`/`0x129644` is no longer reached with a poisoned pointer and the
   engine runs **200,000,000** instructions without a fault.

4. **Display -- measured end to end, see section 11.** The engine never writes
   the request block; it commits a frame by calling the extender with selector
   `0x3c` (mode 2, from `0x101074`) or `0x3d` (mode 1, from `0x1010d4`), one
   4-byte argument equal to 1. Driving command 2 (`0x1434b4`, the game loop)
   produces 96 such requests and **0** writes to `0x700000`.
5. **Resource records -- format proven.** A table slot is
   `{name[32] at +0, size at +0x20, record pointer at +0x28, data at +0x2c}` and
   the record is `{name[32] at +0, size as a 68k longword at +0x20, bytes at
   +0x24}`: `0x101aa8` reads `[record+0x20]`, byte-swaps it, allocates that many
   bytes, `strcpy`s the name out of `record+0` (`0x101b10`) and `memcpy`s from
   `record+0x24` (`0x101b38`). The host builds exactly this (`mount_assets`).
6. ~~The allocator fatal.~~ **Misdiagnosed and now solved.** The fatal at
   `0x102724` on a 16-byte request from `0x1314d4` is *not* an out-of-memory
   report. Hooking `0x102724` with the whole archive mounted prints
   `lr=0x1016F0 r0=0x3 r1=0x14E82C r2=0x14E858 r3=0x80`, and the return stack is
   `0x1019C4 0x13FACC 0x142BE4 0x143498 0x101E3C 0x101050 0x102880`: the caller is
   `0x1016f0`, inside the **slot register** function `0x1016a4`, which walks all
   128 table slots (`r3` running to `0x80`, `cmp r3,#0x80` at `0x1016dc`) and,
   finding none free, logs and calls the fatal with **error code 3**. The host was
   pre-filling all 128 slots with the 290-file archive, so the engine's first
   on-demand registration killed the process. Free-list state was never the
   problem (the free counter still read `0x1BFFFF0`).

   The fix is the mount shape, not the heap: `mount_assets` now builds a record
   for **every** file in the arena but writes only **81** slots (the seven root
   files, `ui/` and `fonts/`), leaving 47 slots for the engine to register into,
   and the write hook (`service_slot`) binds any name the engine registers. With
   the full 290-file archive present, boot now completes: command 1 runs
   **28,087,423** instructions and returns `0x00010002`, command 6 runs
   **233,411**. The fatal needs a *miss* as well as a full table, which is why the
   old alphabetical pre-fill produced it: root 7 + `Fx` 12 + `Missions` 9 +
   `ammo` 25 + `characters` 16 + `fonts` 13 + `levels` 20 + `music` 5 = 107 slots
   before `sounds/`, so `ui/` (61 files) sorted past slot 128 and the engine had
   to register `ui/intro1.zbm` into a full table. `SNAILS_MOUNT=all` pre-registers
   the same 128 slots in the new order (root, `ui`, `fonts` first), so it runs 40M
   instructions without the fatal -- the code-3 path is reachable in principle
   (`0x1016a4` -> `0x1016f0`), not reached by this mount.

7. **The entry stack overlapped the engine's own stack.** `0x102854` pushes its
   14-register context on the host's stack, then `0x102868 ldr r1,[r1,#0x10]` /
   `0x102864 ldr r1,[r1,#0x24]` loads the *body* stack top from `*(gos+0x24)`,
   `0x10286c mov sp,r1` switches to it and `0x102870 str r0,[sp,#-4]!` pushes the
   old sp. The host was writing `kStackBase + kStackSize - 16` (`0x33FFF0`) into
   `gos+0x24`, i.e. exactly the entry sp, so that push landed on the entry's saved
   `lr` at `0x33FFEC` and the epilogue `0x102884 ldmia sp!,{r1-r11,pc}` returned
   into `0x33FFC0`. Both hosts then agreed on the wreckage (`pc=0x33FFC8`
   executing `ldrbvc r7,[r1,#-0x36f]!` and reading `0xFFFFFC91`), which is what
   made it look like an engine bug. `*(gos+0x24)` is now
   `kStackBase + kStackSize - 0x100`, a 0x100-byte guard below the entry frame,
   and no sandbox fault occurs in a 28M-instruction run.

8. **The read reference -- a real handle now, see section 11.** The engine
   loads it from the extender-owned word `*(gos+0x874)` (`0x1015b4`/`0x1015bc`),
   pushes it at `0x1015c8`, the wrapper stores it at `0x1013d0` and the service
   receives it in `gos+0x2998`. The host now numbers the archive 1 and each
   mounted file 2..N; every boot read logs `ref=1` and byte-exact archive data.
5. **Sound -- measured, see 12.9.** The engine's FMOD build contains two output
   driver tables: `0x150674` "No Sound Driver" and `0x1506dc` "Palm GOS
   Output" (strings at `0x1506c0` / `0x150728`).  It selects the Palm driver;
   its entry `0x114B20(dest, frames)` locks the mixer, runs `FSOUND_Update`
   (`0x1154b4`) and copies `frames` 16-bit samples from the live mix buffer.
   The 68k extender pulled that through `SndStreamCreate(..., 0x5622, ...)`
   (22050 Hz, mono), so audio is a pull model: the host calls the driver entry
   once per engine frame.  Without that call the engine is silent even though
   FSOUND is initialised and the music is loaded.

9. **The frame loop beyond frame 1 -- settled, see 12.3-12.5.** The engine paints its
   first frame (48 `sel=0x3C` from `0x1010B8` + 48 `sel=0x3D` from `0x101118`, 96
   commits, `framebuffer: 301708 non-zero bytes`) and then repaints only when a queued
   message handler draws. `--frames N` drives real entries into `0x101000` with an
   advancing `gos+0x2c`: every later frame runs the drain (`0x14453C`), the timed-task
   list and the message-10 handler, and the tilemap pass really draws (99 tile blits
   on frame 3, 59 on frame 4), but no frame after the first issues `0x3C`/`0x3D`.
   Section 12.5 proves why no host input can change that: the publish sites are four
   instructions (`0x101154`, `0x101160`, `0x119648`, `0x119694`), their only callers
   are the message-driven draw helper and the sprite primitives, messages enter
   the queue only at `0x144068`, and a sweep of 56 pen positions plus five key events
   through cmd 3 produced 0 draws. The frame-level draw hooks `0x13B240` / `0x13B244`
   are `mov pc,lr` stubs in this image, so the frame-to-frame object posting the
   original 68k app performed has no counterpart here. Section 12.7 measures the
   other half of the picture: the engine *does* repaint its mode-2 surface in
   response to clicks (menu -> Options), it just never publishes again, so the
   port has to blit `*(gos+4)` instead of waiting for a `0x3C`/`0x3D`.

## 9. Verification

`harness/boot.py` (Unicorn) and `core/` (C++ interpreter) are compared
instruction by instruction and byte by byte in memory.  Both write a trace and
a state dump (`--dump`), and `tools/compare_state.py` is the only thing that
decides whether they agree:

```
python harness/boot.py --cmds 1 --mode 1 --count 600000 \
    --dump build/py.dump --trace build/py.trace
./build/snails_core.exe --image build/gamedata/engine.bin --cmds 1 --mode 1 \
    --steps 600000 --dump build/cpp.dump --trace build/cpp.trace
python tools/compare_state.py --a build/cpp.trace --b build/py.trace --trace
python tools/compare_state.py --a build/cpp.dump --b build/py.dump
```

Result (historical, when this host pair was built): `trace: identical (600000
instructions)` and `state: identical` for all five dumped regions (image, gos,
stack, ctx, request) with the full 290-file archive mounted and the slot/stack
changes above applied.

**Perf-pass recheck:** before the file-table bounds fix, the pre-change C++
binary and the current one produced byte-identical 600000-step dumps.  After
that fix the only differing range is the phantom slot at `gos+0x2964..+0x2992`
(33 bytes): the old host wrote a 129th slot there, while the current host
leaves the service word intact; the 30/50-frame hashes are unchanged.  The Python harness no longer reproduces the
C++ dump under the current Python 3.14 / Unicorn host; that predates this change
and is a harness/environment issue, not an interpreter regression. The harness used to hand Unicorn an
8-second timeout, which silently cut traced runs short and made the two hosts
look different at whatever instruction the clock ran out on; the step budget is
now the only limit. The trace tooling found and fixed five
interpreter bugs: `PC+8` register reads, PC
write-back after `mov pc, ¦`, `S` operations dropping their result, the
halfword/signed-byte selector mask, and LDRD/STRD being misdetected -- which is
why the comparison is part of the tooling rather than a one-off.

An earlier revision matched 199,758 instructions, but that measurement predated
the heap table. The decisive step was reading the extender's own chunk-record
writer (`0x4701`/`0x4881`) instead of guessing: the records are 16 bytes at
`gos+0x3c`, and the count is a byte-swapped longword too. Both hosts now build
the identical gos image and agree for 406,854 instructions. There used to be an
in-process FNV digest meant to summarise the state; it disagreed with itself on
the two sides and was
replaced by the byte-for-byte dump comparison above, which cannot drift from the
bytes it claims to describe.

## 10. File-layer verification

```
# parity, 600,000 instructions, both hosts, all five regions
./build/snails_core.exe --image build/gamedata/engine.bin --cmds 1 --mode 1 \n    --steps 600000 --dump build/cpp.dump --trace build/cpp.trace
python harness/boot.py --cmds 1 --mode 1 --count 600000 \n    --dump build/py.dump --trace build/py.trace
python tools/compare_state.py --a build/cpp.dump --b build/py.dump
python tools/compare_state.py --a build/cpp.trace --b build/py.trace --trace
```

At the time, both reported `state: identical` and `trace: identical (600000
instructions)` with the archive mounted; see the perf-pass caveat in §9 for the
current Python-host drift. `./build/snails_core.exe --cmds 1 --mode 1 --steps 200000000`
finishes with `budget exhausted` and no fault (`callbacks: 0`, empty request
block) - the honest current stopping point.

## 11. Display requests, file handles and the level list (measured)

### 11.1 The command table is at `0x14e000`

`0x101040 ldr r0,[pc,#0x14]` loads `0x0014e000`, `0x101044 ldr r3,[r0,r3,lsl#2]`
indexes it with `*(ctx+0)` and `0x10104c mov pc,r3` calls the handler. The table
(the image bytes at `0x14e000`, read back from the PE):

| cmd | handler | note |
| --- | --- | --- |
| 0 | `0x101dd0` | |
| 1 | `0x101e28` | init (28,087,418 instructions, returns `0x00010002`) |
| 2 | `0x1434b4` | the game loop: **this is the frame/poll path** |
| 3 | `0x1434c4` | returns 3 after 55 instructions |
| 4 | `0x101e54` | |
| 5 | `0x101b54` | |
| 6 | `0x101b9c` | frame; returns 6 after ~233,000 |

`--cmds 1,6,6` never reaches a present; `--cmds 1,2` runs the loop, draws
62,414 non-zero bytes into the framebuffer at `0x00440000`, and keeps polling.
Earlier notes that assumed `0x1439e8`/`0x143a7c` were the entry point were wrong:
those two instructions are *inside* the loop (`0x1439e8 bl 0x101134` with `r0=1`,
`0x143a7c bl 0x101134` with `r0=0`), reached only once the loop body runs.

### 11.2 What the engine actually publishes

There is no engine write to the request block. Measured two ways:

* a write hook over `0x700000..0x700fff` (installed in `Host::boot` via
  `Memory::set_write_hook2`, counted in `Host::request_writes()`) reports
  **0** writes across `--cmds 1,2 --steps 150000000`.
* `gos+0x30` itself is only ever written by the host (`0x200030`: 0 engine
  writes during boot) and stays `0x00700000`; `[0x700000]`/`[0x700004]` read
  `00000000 00000000`.

What the engine does instead, from `0x101074` (mode 2) and `0x1010d4` (mode 1):

```
0x10108c  mov r3,#1
0x101090  ldr r0,[pc,#0x34]     ; gos
0x101098  add r2,sp,#0
0x10109c  str r3,[sp]           ; the single argument word = 1
0x1010a0  mov r1,#0x3C          ; selector 0x3c (0x101100: #0x3D in mode 1)
0x1010a8  mov r3,#4             ; argument size
0x1010b0  mov lr,pc
0x1010b4  mov pc,r11            ; call68k -> the harness
0x1010b8  ...                   ; returns here
```

so every frame commit is a `call68k(selector=0x3C|0x3D, arg=1, size=4)`. The
harness logs it and counts it:

```
   call68k #9 sel=0x3C size=0x4 from 0x1010B8 0x1
   present #1 sel=0x3C arg0=0x1 from 0x1010B8
   call68k #10 sel=0x3D size=0x4 from 0x101118 0x1
   present #2 sel=0x3D arg0=0x1 from 0x101118
```

`--cmds 1,2 --mode 2 --steps 60000000` ends with
`display requests: 96  request-block writes: 0`: 48 commits through `0x1010b8`
and 48 through `0x101118`, sustained far past the point where the old build
idled, with no fault.

The request block is a queue the engine only *consumes*. `0x104034` (called at
the end of every dispatch, `0x101050`) is its only reader:

```
0x104040  ldr r3,[r0,#0x178]    ; display mode
0x104044  cmp r3,#1
0x104048  bne 0x1040a0         ; only mode 1 uses the block
0x10404c  ldr r2,[r0,#0x30]    ; the block
0x104050  ldr r3,[r2]          ; pending?
0x104058  beq 0x1040a0
...
0x10409c  str r2,[r3]          ; clear it (r2 = 0)
```

`gos+0x178` has no engine writer (0 writes to `0x200178` during a full boot), so
it is purely the host's value; with `--mode 1` the body runs (`0x10404c` is
executed) and still returns at `0x104058` because `req[0]` is 0. The mode byte
is therefore a real gate for the *consumer*, and it is not what stops a
*publisher*: the engine has no publisher at all on this title. Its display
service requests are the `0x3C`/`0x3D` call68k above.

### 11.3 The file handle / reference path

```
0x1015b4  ldr r3,[r6]           ; r6 = 0x036a4ce8, [r6] = 0x0020086c (= gos+0x86c)
0x1015bc  ldr r3,[r3,#8]        ; ref = *(gos+0x874), an extender-owned word
0x1015c8  str r3,[sp]           ; third argument of the read wrapper
0x1013cc  ldr r2,[sp,#8]
0x1013d0  str r2,[r0+0x2998]    ; -> gos+0x2998, read by the service
```

Nothing in the engine writes `0x20085c..0x2008a0` (hook: 0 writes during boot),
so the reference is the extender's to supply, exactly like `gos+0x298c`. The host
now writes `kHandleArchive = 1` into `*(gos+0x874)` at boot and numbers each
mounted file `2..N`; the read service (`Host::swi_trampoline`) resolves the
reference: handle 1 is the archive blob, handles `2..` are the records in slot
order (`resources_[h-2]`, bytes at `record+0x24`). The engine reaches the service
through its own call68k helper at `0x101d80..0x101dac`, which arrives with
`r1 = 0x21c`, `arg = 0x33ed84`, `size = 4` -- that selector is handled as well as
the extender-installed `0x534e5201`.

Boot now logs, with every read byte-exact against `build/gamedata/data.zip`:

```
   resource read ref=1 off=0x0 count=4 -> 0x5E0000 (4 bytes): 50 4B 03 04
   resource read ref=1 off=0x4 count=2 -> 0x5E0000 (2 bytes): 0A 00
   resource read ref=1 off=0x6 count=2 -> 0x5E0000 (2 bytes): 00 00
   resource read ref=1 off=0x8 count=2 -> 0x5E0000 (2 bytes): 00 00
   resource read ref=1 off=0xA count=2 -> 0x5E0000 (2 bytes): 78 81
   resource read ref=1 off=0xC count=4 -> 0x5E0000 (4 bytes): 5C 2D 9C DE
   resource read ref=1 off=0x10 count=4 -> 0x5E0000 (4 bytes): 66 11 A0 01
   resource read ref=1 off=0x14 count=2 -> 0x5E0000 (2 bytes): 00 00
```

and `xxd -l 24 build/gamedata/data.zip` prints
`504b 0304 0a00 0000 0000 7881 5c2d 9cde 6611 a001 0000 a001` -- all eight
reads match the asset at their offsets.

### 11.4 The level list at `[0x154930+0x1b8]`

`--level` dumps the object after the commands run
(`--cmds 1,2 --mode 2 --steps 60000000 --level`):

```
level list: [0x154930]=0x036A4CF8  [0x154930+0x1b8]=0x036B50E8 (real pointer)
  object 0x036B50E8: 036B5988 ABABABAB ABABABAB ABABABAB ABABABAB ABABABAB 00000110 036B50E0
  entry table 0x036B5988
  entry[0] 0x036B57A8 name=English size=0x30 data=0x036B57A0
  entry[1] 0x036B57B8 name=teams.en size=0xABABAB00 data=0xABABABAB
  entry[2] 0x036B5B28 name=taunts.e size=0xABAB006E data=0xABABABAB
  entry[3] 0x036B5B48 name=weapons. size=0x746164 data=0xABABABAB
  entry[4] 0x036B5B68 name=*.lev size=0x10 data=0x036B5B60
  entry[5] 0x036B5B78 name=*.mis size=0x20 data=0x036B5B70
```

The pointer is a live heap object, not `0xABABABAB`: its first field is the
entry table, each entry is `{char name[8]; u32 size; u32 data}` with the data
inline just before it, and the entries are the files the extender registered
(`English`, `teams.en`, `taunts.en`, `weapons.dat`) plus the two patterns the VFS
lookup uses (`*.lev`, `*.mis`) rather than a list of concrete level names.
`0x129638` (the `"levels/%s"` formatter that used to dereference `0xABABABAB`)
is not on the reached path; init and the game loop both leave this object as
shown above.

## 12. The frame path: display object, render queue, and what stops frames (measured)

### 12.1 What killed the 48th draw

`--cmds 1,2 --mode 2` used to end after exactly 96 display requests (48 x `sel=0x3C`
from `0x1010B8` and 48 x `sel=0x3D` from `0x101118`) with the CPU spinning on
`0x102808 EAFFFFFE` (`b 0x102808`).  Hooking the fatal entry showed it first
reached `0x102724` from `0x1463C8` with `r0 = 0x4D`, and the trace just before it
was `0x146424 -> 0x146604 -> 0x146608 -> 0x14660C -> 0x102830 -> 0x102838`.

`0x1463C8` is the return address of the unsigned-divide helper: `0x13B7F0
mov lr,pc; 0x13B7F4 mov pc,r3` where `r3` is the helper pointer `0x1463C0`.
At entry the operands were `r0 = 0x00000000` and `r1 = 0x00001E27` (`0x101C00`,
a `rand() & 0x7FFF`, had just returned 0x1E27 into `r11`).  The helper's
`0x146420 rsbs ip,r0,#0` / `0x146424 bhs 0x146604` pair is its `__div0` exit, so a
zero operand jumped to `0x146604 mov r0,#0x4D; mov r1,#0x4D; b 0x10282c`, i.e. the
fatal at `0x102724` with code 0x4D, then the three error prints and `0x102808 b .`.

The zero came from the getter `0x1435CC` (`ldr r0,[pc,#4]; ldr r0,[r0]; mov pc,lr`),
which returns `*(0x154958)`.  That word is BSS (`.data` runs 0x14E000..0x153E00 and
0x154958 is past its 0x5E00 raw bytes), and the only engine write to it is
`0x1433A4 str r2,[r1]` with `r2 = [r0+8]` in the *fallback* path of the video-mode
validator `0x1432A4`.

That validator is what the host was starving:

```
0x1432A4  ldr r2,=0x00157F14      ; the engine's own gos pointer global
0x1432B0  ldr r0,[r2]             ; r0 = gos (0x00200000, stored by 0x101028)
0x1432B4  ldr r3,[r0,#0xF5C]      ; mode record
0x1432B8  ldrsb r1,[r3,#0x13]     ; must be 'L' (0x4C)
0x1432BC  cmp r1,#0x4c
0x1432C0  bne 0x143388            ; mismatch -> fallback
0x1432C4  ldr r3,[r0,#8]          ; must be 480
0x1432CC  cmp r3,#0x1e0
0x1432D0  bne 0x143308
0x143308  ldr r3,[r0,#0xc]        ; must be 480
0x143310  bne 0x143380
```

With `gos+8`, `gos+0xc` and `gos+0xF5C` all zero the validator took `0x143388` /
`0x1433A4` and stored width 0 into the mode struct at `0x154958`; the frame's jitter
math then divided by that zero.  The extender owns those words, so the host now
publishes them (`kGosScreenW` 0x08, `kGosScreenH` 0x0c, `kGosModeRec` 0xf5c and a
`'L'`-tagged record at `gos+0x2A00`, mirrored in `harness/boot.py` as
`DISPLAY_RECORD`).  The success path then writes the whole mode struct
`{480, 480, 0x10, 2}` at `0x154958..0x154964` and rowBytes 0x3C0 at +0x10.

Measured after the fix (`--cmds 1,2 --mode 2 --steps 200000000`):

```
   -> result 0x00010001, steps=15865911
callbacks: 104
framebuffer: 301708 non-zero bytes of 0x4B000
display requests: 96  request-block writes: 0
```

No `0x102724`, no `0x102808`, and the frame function returns on its own.

### 12.2 The entry point, the dispatcher and the request-block consumer

`0x101000` is the real entry (the `0x102854` figure is the OS stub):

```
0x101000  push {r4,r5,r6,lr}
0x101008  ldr r0,=0x00157F00 ; bl 0x102844
0x101018  ldr r0,=0x00157F1C ; str r4,[r0]      ; [0x157F1C] = ctx (r1)
0x101020  ldr r1,[r4,#0x10]
0x101028  str r1,[0x157F14]                     ; gos = [ctx+0x10]
0x101030  str r6,[0x157F18]                     ; call68KFuncP
0x101038  str r5,[0x157F20]
0x10103C  ldr r3,[r4]                           ; command number
0x101044  ldr r3,[0x14E000 + r3*4]              ; handler table
0x10104C  mov pc,r3
0x101050  bl 0x104034                           ; request-block consumer
```

Command table at `0x14E000`: 0 -> 0x101DD0, 1 -> 0x101E28, 2 -> 0x1434B4,
3 -> 0x1434C4, 4 -> 0x101E54, 5 -> 0x101B54, 6 -> 0x101B9C.

* cmd 1 is init: `bl 0x102594`, `bl 0x101BA0`, `bl 0x101E74`, `bl 0x1433D8` (the
  display init that reads `*(0x154958)`), then it sets a running flag and returns 0.
* cmd 2 is the frame: `0x1434B4 -> 0x1443D4`, which calls `0x144400` when
  `[gos+0x178] == 2` and `0x144594` otherwise.

The consumer `0x104034` is gated on the *other* display mode:

```
0x104040  ldr r3,[r0,#0x178]      ; gos+0x178
0x104044  cmp r3,#1
0x104048  bne 0x1040A0            ; only mode 1 gets here
0x10404C  ldr r2,[r0,#0x30]       ; request block (0x700000)
0x104050  ldr r3,[r2]
0x104058  beq 0x1040A0            ; [req] == 0 -> nothing requested
0x10405C  ldr r0,=0x00153E48 ; ldr r0,[r0]   ; device; 0 -> return
0x10406C  ldr r0,[r2,#4]          ; byte-swapped payload
0x10408C  bl 0x114B20             ; submit
0x10409C  str r2,[r3]             ; [req] = 0
```

So in mode 2 the consumer body is unreachable, and in mode 1 it runs but returns at
`0x104058` because `[0x700000]` is 0.  Nothing in the image writes 0x700000 or
0x700004: over every run `request-block writes: 0`, `[0x700000] = [0x700004] = 0`,
and `gos+0x30` stays `0x00700000`.  The writer of that block is the 68k app side,
not the engine, so the criterion cannot be satisfied from inside the engine.

### 12.3 What a "present" is, and the render queue

`sel=0x3C` / `sel=0x3D` are per-object display requests, not frame flips: one frame
of the level posts 48 of each (96 total), issued by the draw driver seen at
`lr=0x119698`.  They come out of a command queue that `0x144400` drains:

```
0x143F84  ldr r2,=0x0015497C ; ldr r0,[r2]   ; head
0x143F8C  cmp r0,#0 ; beq 0x143FBC           ; empty
0x143F94  ldr r1,[r0] ; str r1,[r2]          ; head = *head
0x143F9C  cmp r1,#0 ; ldr r1,=0x00154980 ; str #0,[r1]   ; tail reset
0x14453C  drain loop: 0x143F84 pop, 0x143FDC execute, 0x1021C8 free
```

Enqueue happens at `0x143F68` / `0x143F6C` (tail / head) called from `0x14406C`,
inside the object message poster `0x144078`.  cmd 1 leaves three packets queued
(`0x036C0528 -> 0x036C0568`); running them posts more messages, which enqueue more
packets, and the cascade is exactly the 48 draws of frame 1.

After frame 1 the queue is empty (`head = tail = 0`) and nothing in the image posts
a new draw message.  The scheduler is alive - its list is at `[0x154978]`, a task
(`0x03727648`, interval 33) re-arms and runs every frame, comparing
`[task+0xc] + [task+8]` against `[gos+0x2c]` - but that task posts no draws.
Measured over 300 frames at 33 ms per tick:

```
--cmds 1 --frames 300 --frame-ms 33
frame 1 now=5033 commits=96 (+96) result=0x00010001 steps=15865911
frame 2 now=5066 commits=96 (+0) result=0x00000002 steps=114
frame 3 now=5099 commits=96 (+0) result=0x00000002 steps=891443
...
frame 300 now=14900 commits=96 (+0) result=0x00000002 steps=511286
```

The loop runs (300 real entries into `0x101000`, ~150 M engine instructions, no
fault, no spin) but only frame 1 commits, because the message posting that feeds the
queue is app logic that is not in this image.

### 12.4 What the host supplies, and what it cannot

The engine issues exactly three selectors over the whole run - `0x21C` (resource
read), `0x3C`, `0x3D` (draws).  It never asks the extender for a tick, an event, a
sleep or a notification, so there is no service reply that could keep frames coming.

Host-owned words now supplied:

* display object: `gos+8 = gos+0xc = 480`, `gos+0xF5C -> gos+0x2A00` with
  `[+0x13] = 'L'` (section 12.1);
* the clock the scheduler compares against: `gos+0x2c` (`Host::set_tick`,
  `Engine.set_tick`), advanced per frame by `--frame-ms`.

Input arrives through cmd 3 and the ctx block: `[0x157F1C] = ctx`, so the event is
`[ctx+4]` (bit 0x10000 = pen, 0x20000 = key, 0x8000 selects object message 8
instead of 9, low 16 bits the type) and `[ctx+8]` = `x | y<<16`.  Measured: pen
down/up at (240,160) post messages 5/6 to the object at `*(0x154988)` and still
commit 0 draws, because the object being addressed has no dirty work.

### 12.5 Why no host input can commit another frame (runtime-proven)

This closes section 12.3 with an exhaustive scan of the image and per-frame
counters, rather than an inference from frame 1.

**1. The publish instructions are exactly four, and their callers are known.**
`sel=0x3C`/`sel=0x3D` leave the engine only through `0x101074` / `0x1010D4`:

```
0x1010A0  mov r1,#0x3c          ; 0x101074: the 0x3C request
0x1010B0  mov lr,pc ; mov pc,fp ; fp = *(0x157F18), arg ptr = sp, size 4
0x101100  mov r1,#0x3d          ; 0x1010D4: the 0x3D request
0x101110  mov lr,pc ; mov pc,fp
```

A full disassembly of `0x101000`..`0x14E000` finds every branch to them:

| target | callers |
| --- | --- |
| `0x101074` | `0x101154` (`bl`, inside `0x101134`), `0x119648` (`bleq`) |
| `0x1010D4` | `0x101160` (`bl`, inside `0x101134`), `0x119694` (`bleq`) |
| `0x101134` | `0x1439E8` (with `r0=1`), `0x143A7C` (with `r0=0`) - nothing else |

`0x101134` is the whole decision:

```
0x101140  ldr r3,[r1,#0x178]    ; gos+0x178
0x101144  cmp r3,#2
0x101148  bne 0x101164          ; not mode 2: no request at all
0x10114C  cmp r0,#0
0x101150  beq 0x101160          ; r0 == 0 -> 0x3D
0x101154  bl  0x101074          ; r0 != 0 -> 0x3C
```

So a request needs one of two things: the draw helper that owns `0x1439E8` /
`0x143A7C`, or a sprite primitive ending in `0x11965C`
(`0x10BEE0` `0x10C244` `0x10D428` `0x10E370` `0x10E38C` `0x1150B0` `0x115220`
`0x117374` `0x117650` `0x117754` - all ten branch sites to `0x11965C`, counted with
conditional branches included; `0x11965C` decrements `[0x153EF0]` at `0x11968C` and
takes `bleq 0x1010D4` at `0x119694` when it reaches zero; `[0x153EF0] = 0` after
boot, so the counter never blocks).

The tilemap path cannot reach any of them: `0x119E44`, the only tile blit
(`bl 0x119E44` at `0x11D940` and `0x11DC30`, both inside `0x11D728`), has no
branch to `0x101134`, `0x101074`, `0x1010D4` or `0x11965C`, and the whole tile
pass is reached only from `0x11B9D8`, which posts nothing.

**2. Messages, and the single enqueue.** `0x144004(obj,msg,arg,arg2)` allocates
`0x14` bytes, fills the packet at `0x143FC4` and enqueues it at `0x144068` ->
`bl 0x143F4C`, which is the **only** branch to the enqueue in the whole image.
`0x144078(obj)` calls the object's handler through `ldr fp,[r0,#8]`. The 53 send
sites all live in `0x13A000`-`0x142924` (the game-object code); the engine's own
init (cmd 1) starts the cascade that draws frame 1.

**3. The frame loop is complete and does run every frame.** cmd 2 is
`0x1434B4 bl 0x1443D4`, and `0x1443D4` is:

```
0x1443E0  ldr r3,[r0,#0x178] ; cmp r3,#2 ; bne 0x1443F8   ; mode 2 -> 0x144400
0x14440C  bl 0x14453C                                   ; drain the message queue
0x144420  ldr r7,[r1,#0x2c]                             ; now = gos+0x2c
0x144448  ldr r3,[r4,#0xc] ; add r3,r3,r2 ; cmp r3,r7 ; bhs 0x1444D0  ; deadline
0x144460  ldr r0,[r4] ; mov r1,#0xa ; bl 0x144078       ; post message 10
0x1444C0  str r2,[r4,#0xc]                              ; re-arm: next += interval
```

the task being `0x03727648`, interval 33, so the clock works and message 10 is
posted on every due frame. Its handler `0x13BE7C`
(`0x13BCC0` case 10: `0x13BE48 cmp r1,#0xa ; beq 0x13BE7C`) is

```
0x13BE7C  bl 0x13B984     ; update: [0x1546F4]++ ; [0x154924] = gos+0x2c
0x13BE84  bl 0x13B240     ; <- 0x13B240 is `mov pc,lr`
0x13BEA8  bl 0x11B9D8     ; damage-list render (the tilemap pass)
0x13BEB4  bl 0x13B244     ; <- 0x13B244 is `mov pc,lr`
0x13BEB8  mov r0,#1 ; return
```

**4. Per-frame counters (default 290-file mount, clock advancing).** Hooks on
the enqueue, on the tile blit, on the sprite primitive and on the present:

```
stage    enqueue  tile_blit  sprite_blit  present  post  render(0x11D728)
cmd 1          3         36            0        0     4                 1
frame 1        2         99           48       48     5                 1
frame 2        0          0            0        0     0                 0
frame 3        0         99            0        0     1                 1
frame 4        0         59            0        0     1                 1
```

Frame 1's 48 presents are the queued messages, not the tile pass: the tile
renderer runs on frames 3 and 4 (99 and 59 tile blits) and books 0 requests.

**5. The tile pass itself is not gated by a host word.** Inside `0x11D728`:

```
0x11D740  ldr r3,[r5,#0x238] ; cmp r3,#0 ; beq 0x11E034   ; scene+0x238 = 1
0x11D75C  loop over [r5,#0x230] = 61 entries at [r5,#0x22c] = 0x03725F38
0x11D9B8  cull each against the damage rect: 36 of the 61 survive
0x11D940  bl 0x119E44                                     ; one tile run
```

Measured at runtime: `[scene+0x238] = 0x00000001`, `[scene+0x230] = 61`,
`[scene+0x22c] = 0x03725F38`, damage entry `0x036C1AA8 = {0,0,0x1E0,0x140}`
intersected with the clip rect `0x154910 = {0,0,0x1E0,0x1E0}`. So the gate that
would stop the pass is open; the pass completes and simply has no bracketed
draw to publish.

**6. The input space was swept.** 56 pen positions (`x` in
`40,100,160,220,280,340,400,450`; `y` in `40,80,120,160,200,240,280`), each a
down/up pair through cmd 3 plus a timed frame, and five key variants
(`0x20001`-`0x20004`, `0x28001`): **0 new draws**, total `48 -> 48`; the key
calls return `ctx[0] = 0x00000003`. Nothing in the reachable input space
produces a message that draws.

**Conclusion.** A `sel=0x3C`/`0x3D` requires `0x101134` (or a sprite primitive),
which requires a queued message whose handler draws; messages are only enqueued
by `0x144068` from the game objects in `0x13A000`-`0x142924`, and the only
host-reachable entry into that graph is cmd 3, which was swept exhaustively.
Every host-owned word on the path is either consumed and satisfied
(`gos+0x178 = 2` at `0x101140` and `0x11967C`, `gos+0x2c` advancing at
`0x144420`, `gos+0x8/0xc = 480`, `gos+0xF5C -> 0x2A00`, `gos+0x874 = 1`) or
never read on it. There is therefore **no host-supplied value that can make the
engine post another draw**: the 96 commits of frame 1 are the init cascade, and
the per-frame hook where a frame draw would live (`0x13B240`, `0x13B244`) is a
one-instruction `mov pc,lr` stub in this image.

### 12.6 The commit lines, and the request block under the sustained loop

The two request records as the host logs them (verbose, `--frames 3 --frame-ms 33`):

```
call68k #9  sel=0x3C size=0x4 from 0x1010B8 0x1
call68k #10 sel=0x3D size=0x4 from 0x101118 0x1
pc=0x1010B8 sel=0x3C arg=0x33FDB4 size=4 args=00000001 ...
pc=0x101118 sel=0x3D arg=0x33FDB4 size=4 args=00000001 ...
```

both selectors carry a 4-byte argument at the stack struct `0x0033FDB4` whose
first word is 1. Counters after the run: `display requests: 96`,
`request-block writes: 0`, and the per-frame lines are
`frame 1 commits=96 (+96)`, `frame 2 (+0)`, `frame 3 (+0)`.

Under the same sustained loop, with a write hook over the whole boot plus three
timed frames, the request block and the mode word:

```
gos+0x178 before cmd1 = 0x00000002   after cmd1 = 0x00000002   writes: 0
gos+0x178 writes over cmd 1 + frames 1-3 = 0     (the engine never writes the mode)
frame 1/2/3: [0x700000]=0x00000000 [0x700004]=0x00000000 gos+0x30=0x00700000
writes to 0x700000..0x700010 = 0
```

and the consumer is mode-gated exactly as described in 12.2:

```
0x104040  ldr r3,[r0,#0x178]   ; r0 = *(0x157F14) = gos
0x104044  cmp r3,#1
0x104048  bne 0x1040A0         ; this port runs mode 2, so the body is unreachable
0x10404C  ldr r2,[r0,#0x30]    ; 0x00700000
0x104050  ldr r3,[r2]          ; [0x700000] = 0
0x104054  cmp r3,#0
0x104058  beq 0x1040A0
```

`gos+0x178` is therefore entirely extender-owned (this port sets 2 from `--mode`),
and the request block stays empty in both modes. The dispatcher is `0x101000`
loading entry `n` from the table at `0x14E000` (entry 2 = `0x1434B4`, the frame
command); `0x101134` is the present gate of 12.5, not a dispatcher.

### 12.7 What actually paints the screen, and what a port has to call

The negative result of 12.5 is about *publishing*, not about drawing.  The engine
renders a complete 480x320 screen into the mode-2 surface `*(gos+4)`
(`0x00440000`) and never needs a request block or a `0x3C`/`0x3D` again.  This
section records the runtime evidence, because it is what the Android port runs on.

**1. The screen object and its open command.** The message object created at
`0x036C0548` receives message 1 in the first command-2 tick.  Dispatcher
`0x13B248` (`cmp r1,#9 ; bhi 0x13B434 ; ...`) takes the `1` case at `0x13BDAC`:

```
0x13BDAC  alloc 0x0C -> r4                ; the screen record
0x13BDF0  bl 0x13C244                     ; fill it
0x13BE0C  bl 0x13B590                     ; install it as the current screen
0x13BE10  bl 0x13BF74                     ; <- the only caller of 0x1438D8
0x13BE14  post 0x3EA to self
0x13BE2C  r0=obj r1=1 r2=0x21 bl 0x144090  ; schedule id 1 every 0x21 ms
```

`0x13BF74` allocates the `0x248`-byte surface descriptor, allocates `0x10` bytes
for the clip/palette record, calls `0x11D3E0` (returns the surface), stores it at
`0x154988`, calls `0x11B830` + `0x13B6D8` (damage and palette upload) and then
falls into the flip loop at `0x1438D8`, whose `0x1439E8` / `0x143A7C` are the
only two `bl 0x101134` sites: **48 `sel=0x3C` + 48 `sel=0x3D` = the 96 commits**.
`0x1438D8` is reached from exactly one place in the image (`0x13C06C bl 0x1438D8`,
aligned scan of `0x101000`..`0x14E000` with conditional branches included), and
`0x13BF74` from exactly one place (`0x13BE10`).

**2. `0x144090(obj, id, interval)` is a task, not a message.** It appends
`{obj, id, interval, now}` (`now = gos+0x2c`) to the vector at `0x036C04C8` via
`0x144828` (a `push` on `{data, count, cap}`).  The frame loop `0x144400` walks
that vector and posts **message 10 with `arg = [node+4]`**:

```
0x14443C  ldr r2,[r4,#8]        ; interval (0 means "fire once")
0x144448  ldr r3,[r4,#0xc]      ; due
0x14444C  add r3,r3,r2          ; due + interval
0x144450  cmp r3,r7             ; r7 = gos+0x2c
0x144454  bhs 0x1444D0          ; not yet due
0x144458  ldr r2,[r4,#4]        ; <- the id becomes the argument
0x144460  ldr r0,[r4]
0x144464  mov r1,#0xa           ; <- always message 10
0x144468  bl 0x144078
0x1444AC  ldr r3,[r4,#0xc] ; ldr r1,[r4,#8] ; add r2,r3,r1 ; str r2,[r4,#0xc]
0x1444C4  cmp r3,r7 ; blo 0x144458   ; catch-up repeats while still late
```

so the `0x21`-ms task re-delivers message 10 every 33 ms frame with `arg = 1`, and
its handler (`0x13BE7C`) runs `0x13B984` (`[0x1546F4]++`, `[0x154924] = gos+0x2c`),
the two `mov pc,lr` stubs, and the tile pass `0x11B9D8` -> `0x11D728`.

**3. Measured frames (`tools/probe_fb.py`, default 290-file mount).** The
framebuffer is hashed after boot and after every command-2 frame:

```
boot       nz=  9271  md5=78dd3edf01a81e1f
frame 1    nz=301708  changed=301903  md5=e0b5448e79c04159
frame 2    nz=301708  changed=     0
frame 3    nz=301708  changed=     0     (tile pass runs: 99 blits)
frame 4    nz=301708  changed=     0     (59 blits)
frames 5-12                 changed=     0
```

`build/frame_last.png` is that surface: the title screen ("Snails", Missions /
Deathmatch / Help / Options / About / Exit, "Please register!").  The title,
buttons and background are the engine's own art out of `data.zip`.

**4. Clicks repaint, and never commit.** Pen events go through command 3, whose
handler is `0x1434C4`: `[ctx+4] & 0x10000` selects a pen event, the low byte is
`1` -> `0x14470C` (down), `2` -> `0x1446C0` (up), `4` -> `0x144758`; `x` is the
low half and `y` the high half of `[ctx+8]`.  `call()` writes `ctx+4` itself, so
the event word has to be the command's argument (`call(3, 0x10001)`), not a
pre-written `ctx+4`.  With that, the menu is live:

| input (480x320) | framebuffer | commits |
| --- | --- | --- |
| menu after boot | `e0b5448e79c0`, 301,708 nz | 96 |
| Options (305,247) down/up | `565de204f5f8`, 296,137 nz (304,964 bytes changed) | 96 |
| "Background music" (188,108) | `ca6e795524a6`, 296,090 nz | 96 |
| Done (390,290) | `dd8da39f77ae`, 297,030 nz | 96 |
| Missions (185,247) tap / hold / (200,250) | unchanged | 96 |

`build/shot_menu.png`, `shot_options.png` show the first two; the Options screen
is the checkboxes / turn-time / Done page.  Every click changes pixels and none
of them adds a commit: the screen-open flip of point 1 is the only publisher in
the whole session.

**5. Why Missions and Deathmatch do nothing (corrected).** The title screen's
"Please register!" is artwork, not a gate.  The gate is code:

```
0x13BEF0(button_list, x, y)            ; hit test -> index, -1 if none
0x13BD2C  ldr r0,[0x1546F8]
0x13BD34  cmp r0,#0
0x13BD38  beq 0x13BD44                 ; flag clear: every button works
0x13BD3C  cmp r4,#1
0x13BD40  ble 0x13BEB8                 ; flag set: actions 0 and 1 ignored
```

`0x1546F8` is written by the engine itself, not by the host: `0x13C084` stores 1
when the screen flip `0x1438D8` returns 0, `0x13C0E4` stores 0 when it returns
nonzero ("the screen name changed during the flip").  The flip is a name-based
double-buffer sync (`0x143978` and `0x143AC0` are `strcmp` on the display
record's 8-byte name at `+0x14`), so the flag says "this screen did not change
during the last flip" and the title keeps it at 1.  Clearing it in memory makes
Missions work (section 12.8), which proves the flag is the gate.  This port
clears it after every frame, because the single flip of the run can never
clear it by itself (section 12.8, part 3); that is the one engine word the
port writes.

The button table itself is data: `screens.ini` defines `[MainMenu]` as six
`Region = index, x, y, w, h` lines, and the screen's vector struct is at
`0x036C0568` (`[0x1546E8]`): data `0x036C19E8`, count 6, capacity 9, each record
0x14 bytes `{x, y, w, h, action}`.  Measured:

```
[0] x=128 y=227 w=100 h=25 action=0   Missions
[1] x=128 y=250 w=100 h=23 action=1   Deathmatch
[2] x=128 y=273 w=100 h=27 action=2   Help
[3] x=258 y=225 w=100 h=25 action=3   Options
[4] x=258 y=250 w=100 h=23 action=4   About
[5] x=258 y=273 w=100 h=27 action=5   Exit
```

`tools/probe_buttons.py` reads that table straight out of memory and clicks each
centre.

**6. What this means for the port.** `cmd 6` (`0x101B9C`) is `b 0x101AA8`, the
resource-refresh entry, so a host that calls it instead of `cmd 2` never reaches
the display path at all - the bridge did exactly that and showed a blank surface.
The working loop is: `cmd 1` until it returns; then per tick `gos+0x2c += 33` and
`cmd 2`; and before a tick, if a touch is pending, `queue_pen(x,y)` followed by
`cmd 3` with `0x10001` (down) or `0x10002` (up).  `Host::kCmdMessage` (2) is that
entry; the Android bridge (`android/.../jni_bridge.cpp`) and `GameView` now do it
and blit `*(gos+4)` every tick, which is how the menu above becomes visible.

Tools: `tools/probe_paths.py` (which command reaches the flip), `probe_msgs.py`
(message/timer traffic), `probe_fb.py` (per-frame surface hash + PNG),
`probe_screens.py` (menu navigation + screenshots), `probe_done.py` (press shapes
and commit counts).  Earlier notes that assumed `cmd 6` was the frame entry are
wrong: the table's entry 6 is `0x101B9C`, and the frame/poll command is 2.

### 12.8 From the title screen into a level (measured)

**1. The empty mission list: the engine's `data.zip` handle is a paged memory
file, and the port left it zeroed.** The mission and level lists come from the
engine's own virtual file system, not from `screens.ini` (`[MainMenu]` there is
only the menu template).  `*(0x154990)` is a two-element vector of provider
objects, and `0x14599C(provider, pattern, index, out)` walks `provider+0x1070`
(count) and `provider+0x70` (entry pointers), each entry being
`{char* name, void* data, int size}`.  The engine fills that table by mounting
its own archive: `0x144A1C` -> `0x144BE8`/`0x144BF4` -> `unzOpen` (`0x144F24`,
Info-ZIP 0.15) on the literal `"data.zip"`.

`unzOpen` opens the archive with `0x1018D4` (`fopen`), and that function has two
names built in at `0x157EC0` - `data.zip` and `firefly.exe`.  A hit does not go
through the extender's file table at all: it returns a *paged memory-file record*
in gos at `+0x86C`, which the reader `0x1014A0` interprets as

```
+0x00  page base        +0x08  1          +0x10 + 4*i  page pointers
+0x04  byte count       +0x0C  1          +0x380       zero page
```

i.e. page *i* of the file lives at `page base + i*0x8000` and reads past the end
land in the zero page.  The record was left zeroed here, so the size query
(`0x145340`) returned 0, `unzOpen` bailed at `0x14543C`, `provider+4` stayed null
and every wildcard find returned -1.  That is the measured cause of the empty
list.  The earlier reading - "the engine's own unzip exhausts the heap" - was
wrong: that allocator message (`0x1021C0`) only appears when `data.zip` is
wrongly pre-registered as an *ordinary* file-table entry, which this port no
longer does.

The host now fills the record from the shipped archive
(`Host::install_memory_file`, record at `gos+0x86C`): 95 pages of 32 KiB at
`0x03800000` - above the 6.6 MiB resource arena and above the chunk heap, both
inside the 64 MiB sandbox - the byte count 3,092,060 at `+4`, the page table at
`+0x10` and one zero page at `0x03B80000`.  It is installed at boot inside
`mount_assets`, before the engine's first enumeration, so this is real wiring and
not a probe-breakpoint injection.  With it the engine's own unzip mounts the
archive and the wildcard finds return real data:

```
find 'levels/*.lev'    -> drown, egypt, farm, junk, palace, sewer, snowy, space,
                          tech, thewall  (10 matches)
find 'missions/*.mis'  -> missions/lupeez.mis, missions/moogums.mis, missions/nooginz.mis
```

**2. The old splash stall was the host-built table, not a slow splash.**  The
previous revision installed a host-built directory table (hook at `0x143DBC`)
into the provider.  With that table and no memory file, init never returned and
the splash surface stayed byte-identical for 150 ticks with no app or screen
object: a dead boot, not a long splash.  The control run is the one quoted above
- same harness, same 33 ms tick and the same command sequence, the host-built
table inert because the engine's own provider table now wins - and there init
returns, the title paints, and the whole path below runs.  The host table
(`install_dir_table`/`install_provider_table`) is therefore kept but unused;
nothing in the shipped path depends on it.

**3. The menu gate, and the one engine word the port writes.**  `[0x1546F8]` is
read by the menu's action dispatcher:

```
0x13BD2C  ldr r0,[0x1546F8]
0x13BD34  cmp r0,#0
0x13BD38  beq 0x13BD44        ; clear: every button works
0x13BD3C  cmp r4,#1
0x13BD40  ble 0x13BEB8        ; set: actions 0 (Missions) and 1 (Deathmatch) ignored
```

`0x13C084` stores 1 when the screen flip `0x1438D8` returns 0, and `0x1438D8`
answers by formatting a checksum of the extender's display record (`[gos+0xf5c]`)
and comparing it with the name stored in that record.  The record is extender
state the port fabricates, so the single flip of the run stores 1 and Missions
stays dead no matter what the port does beforehand.  `Host::call` clears the word
after every frame (`layout::kMenuGate`), which restores what the menu's own hit
test already decided.  It is the only engine word the port writes; an earlier
revision of this document claimed a port must never write it, which this
measurement contradicts.

**4. The scripted path, with per-frame commits and surface hashes.**  One run of
one binary - `--cmds 1 --mode 2 --steps 3000000000 --frames 110 --hash`, pen
events through command 3 at the coordinates measured from the button tables,
`clock += 33` per frame:

| frame | input (480x320) | commits | surface hash |
| --- | --- | --- | --- |
| 7 | Missions (178,239) | 100 | `852da7697333984a` |
| 13 | Moogums' Diary (150,72) | 104 | `f04ad1421db1f3de` |
| 19 | Done (420,290) | 108 | `9762c3e4b7716dfc` |
| 27 | Meet the Neighbors (330,178) | 112 | `40d5c6656488495b` |
| 33 | Done (420,290) -> briefing | 116 | `0087949c41e86e9d` |
| 41 | Start (418,292) -> level load | 136 | `9674a6c2c503e727` |
| 43 | level ticks | 136 | `2286d7e24b968432` |
| 50 | | 136 | `9ed3a2881c817a1e` |
| 60 | | 136 | `bc1cdc68d777327c` |
| 70 | | 136 | `56883b99db843e05` |
| 80 | | 136 | `6dd6b15ab7baae54` |
| 90 | | 136 | `e457fcbc816a6459` |
| 100 | | 136 | `a94ec8816632b1b6` |
| 110 | | 136 | `4cbf4f8154f3f55d` |

The surface at frame 19 is "Select Mission" with the four levels the `.mis`
names, frame 33 is the briefing text, and from frame 43 the level itself:
`build/shot_level_play.png` shows the Moogums barn map with its HUD (Menu / Look
/ Move / Aim, the turn timer, the minimap) and both teams' snails with health
bars, all from the shipped data.  Every post-load frame commits and every hash
differs from its neighbours and from the title surface
(`e0b5448e79c04159`, `build/shot_title.png`).

**5. The level load is one synchronous call, so the tick budget must exceed
it.**  Frame 41 ran **487,494,114** instructions inside a single command-2 tick
and returned `0x00010001`, with the level's "...loading..." artwork on screen.
An engine entry is atomic - it cannot be resumed - and a budget below a call's
length loses that call.  Measured with `--steps 8000000` on the same script: init
needed the budget doubled to 256M to return at all (each too-small entry stopped
at the same pc), and afterwards every frame reported `steps=94`, no commit and
the identical surface `4db03b33f737c42b` for 90 frames - the 27,954,586-
instruction Missions click was cut off, so the run never leaves the title.
`STEPS_PER_TICK` in `GameView.kt` is therefore 1,000,000,000 (an upper bound -
ordinary frames use ~1.5M) and `core/main.cpp` doubles `--steps` when init does
not finish.

**6. Help.**  With the archive mounted Help needs no fix of its own: its record
is initialised from `help.def`, the page renders ("OFFICIAL SNAILS SURVIVAL
MANUAL", `build/shot_help.png`) and no fault is raised.  The old failure -
`!! unmapped read size=4 at 0xFB57276A pc=0x11D600`, reached from `0x11D5F4`
with `r4 = 0xFB572752` built out of the `ABABABAB` free-memory poison - was a
consequence of the empty VFS (its text could not be read), not a defect in the
screen class.

### 12.9 Audio: the Palm GOS output driver (measured)

FMOD is initialised during engine init: the system object is at `0x14EBB0`, its
output descriptor at `[system+0x30]` = `0x14F1EC`, the two 0x1000-byte mix
buffers are at `0x03740988` and `0x03741988` (0x800 16-bit frames each) and the
global at `0x153E60` points at the current one.  `[system+0x48]` is `0x800`, the
block size the driver uses.  The "No Sound Driver" string is present in the
image but is never copied into the system object, so FSOUND did select a real
driver.

The selected driver is "Palm GOS Output" (`0x1506dc`); its write entry is
`0x114B20(dest, frames)`:

```
0x114B20  r4 = &system_ptr (0x14EB90); r7 = [system+0x30]
          lock(system+0x74)
          FSOUND_Update([r7+0x28] * frames)      ; 0x1154b4
          memcpy(dest, [0x153E60], frames*2)     ; current mix buffer
          unlock; store the result at [system+0x24]
```

The Palm OS sound stream called this on demand.  The engine's own mode-1
request consumer also reaches it at `0x10408C`, but in mode 2 nothing does.
That is why the port was silent even though the mixer, samples and music were
all initialised: nothing called `0x114B20`, so `FSOUND_Update` never ran and no
block was ever pulled.

Measured contract:

* The 68k extender passes `0x5622` (22050 Hz) to `SndStreamCreate`; the stream
  is 16-bit mono and a block is 0x800 frames (0x1000 bytes).  It creates two
  streams (mode-1 callback `0x52D`, mode-2 callback `0x14FD`); the port uses
  neither.
* One pump advances the mixer by exactly one 0x800-sample block.  Pumping the
  driver once per frame returns successive blocks; a second pump on frame N
  returns the block that frame N+1 would otherwise return.  The port therefore
  pumps one block per command-2 frame; the extender's `SndStreamCreate` was
  OS-paced, so the frame cadence is a host decision, not a recovered property.
  The host skips the pump while the phone's media volume is 0; because the pump
  is the only caller of `FSOUND_Update`, the mixer position freezes rather than
  continuing in wall time.  It may also drop a block when the track is full,
  because writes are non-blocking.

Host implementation: `Host::pump_audio(dest, frames)` saves the CPU state,
calls `0x114B20` with a guest destination at `0x5F0000`, restores the state and
copies the PCM out.  `--audio-probe` prints the per-frame RMS/peak and `--wav`
writes the pumped stream as a 22050 Hz mono WAV.

Desktop measurement (the §12.8 script, 30 frames, menu music playing): every
frame returned 2048 samples, all 30 blocks non-silent, RMS 296.9..2623.0 and
peak 1507..8689; `--wav` writes exactly the pumped blocks (a 30-frame run is a
30-block stream).  A pumped run and a plain run have identical per-frame hashes
and game globals, but the driver call makes the engine issue about 25 redundant
display presents per pump (868 commits vs 100 over the script).  That is wasted
work, not a logic change; the port accepts it because the driver entry is the
measured complete pull path (`FSOUND_Update` at `0x1154B4` is a separate
function, not a public mixer API).  The driver's own call stack is at `0x00610000` (above the VFS
directory table at `0x600000`-`0x60A000`), so the engine's stack below
`0x33F000` is byte-identical with and without audio (verified by full sandbox
diff).

Android measurement (Moto One 5G Ace, 2160x1080, Android 11): the engine is fed
to an `AudioTrack` at 22050 Hz, mono, 16-bit, 8192-frame buffer, one pump per
command-2 frame.  `dumpsys media.audio_flinger` shows the track active with
format `00000001`, SRate 22050.  At the improved 18-24 fps a block per frame is
1.7-2.2x real time, so the track fills and a blocking `write` became the single
largest p95 stall: **177-197 ms** per spike, lifting the title/level p95 frame to
255-262 ms.  The host now polls `STREAM_MUSIC` twice a second and skips the pump
while it is 0 (the phone is muted by request), and uses
`AudioTrack.WRITE_NON_BLOCKING` otherwise.  Measured at volume 1: the track is
active, audio costs 5.9 ms p50 / 8.1 ms p95, 0 underruns in steady state; at
volume 0 the pump pauses and raising the volume resumes it within one second.
The synchronous 487M-instruction level load still owns the render thread and
the track underruns during it, then recovers; audio focus loss pauses the track
and a 1 s `isMusicActive()` poll re-requests focus and resumes the same track
(measured: track 1898 paused at `L/R -inf` and resumed unchanged after the
other app stopped).

### 12.10 Rendering performance on the Moto (measured)

`GameView` logs one `perf` line every 5 s with the p50/p95 of the frame period
and of each stage: engine tick, audio pump, JNI framebuffer copy, pixel
conversion + blit, and full draw.  All numbers below are p50 / p95 in ms
except fps, measured on the phone at 2160x1080 with the media volume at 0
(audio skipped).  The after rows are the median of six 5 s windows over a 30 s
run; the before rows are the equivalent level/title windows from the same
session (the audio spikes dominated p95, so their fps is the p95 rate):

| run | frame | tick | audio | screen (JNI) | draw | fps avg / p95 |
| --- | --- | --- | --- | --- | --- | --- |
| title, before | 54.0 / 259.6 | 26.7 / 37.3 | 10.6 / 197.3 | 1.5 / 3.3 (2.0) | 16.0 / 34.4 | - / 3.9 |
| title, after | 24.1 / 25.6 | 21.0 / 22.5 | 0 / 0 | 1.3 / 1.4 (0.7) | 3.1 / 3.2 | 41.6 / 39.1 |
| level, before | 69.2 / 266.4 | 45.2 / 88.9 | 8.0 / 177.3 | 1.5 / 3.4 (2.0) | 16.0 / 37.0 | - / 3.8 |
| level, after | 32.4 / 36.8 | 29.4 / 33.6 | 0 / 0 | 1.2 / 1.3 (0.7) | 3.0 / 3.1 | 30.7 / 27.3 |

These are six full 5 s windows: 206-213 title frames and 144-162 level frames
(the sampler used to store only the first 128 frames of a window).  Level p95
FPS was 25.6-28.6 across the six windows; this sample had no ~95 ms tick-p95
window.  An earlier 128-frame-capped sample caught one (~95 ms, 10.1 p95 fps),
so a rare stall is still possible and its cause is unidentified (not
screen-buffer GC: removing the per-frame allocations did not remove it).  At
volume 1 the level runs 40.8 / 45.6 ms p50/p95
(21.9 fps) with 5.9 / 8.1 ms of audio, i.e. the non-blocking write removed the
177 ms spikes rather than moving work into the tick.  The three fixes, in order
of measured impact:

1. Audio: skip the pump at volume 0 and never block the render thread on the
   track.  This removed the 177-197 ms p95 spikes (frame p95 262 -> 56 ms)
   before the other changes.
2. Draw: the SurfaceView posts a fixed 480x320 buffer (the view is a centred
   3:2 area and the compositor upscales it) instead of scaling a 480x320 bitmap
   to 2160x1080 in software and clearing that surface every frame.  Draw fell
   15.5 -> 3.1 ms; the JNI `screen()` copy is 1.2 ms (0.7 ms of it inside native
   code), and the Kotlin caller now owns/reuses the RGB565 buffer while the
   native side reuses its own, so there is no 307 KB Java + 307 KB native
   allocation per frame.  An earlier 128-frame-capped sample caught a ~95 ms
   tick-p95 window after this change; the full-window samples did not reproduce
   it, so the screen buffer was not the cause and the stall is unidentified.
3. Interpreter: `-O3` instead of `-O2`, the per-instruction `try/catch` in
   `Cpu::run` hoisted outside the loop (the fault pc is captured before each
   step), and a steady-state loop that compares the one installed PC hook
   directly instead of walking the hook vector.  The desktop 500-frame script
   went 20.04 s -> 13.84 s (30.9%; 13.8-14.1 s across repeated runs) with **every frame hash unchanged** (frames
   41/43/50 still `9674a6c2c503e727` / `2286d7e24b968432` /
   `9ed3a2881c817a1e`).  On the phone the title tick fell 26.7 -> 21.0 ms and
   the level tick 45.2 -> 29.4 ms (p50).  The level tick is now the remaining
   cost, and it is the engine's own code: disassembling the two hottest PCs
   shows a byte `memset` (`0x1462DC`: `strb r2,[r3],#1; subs r1,r1,#1; bne`,
   three ARM instructions per byte) and the software division helper at
   `0x1463C0` (the shift/subtract reciprocal loop ARMv5 uses instead of a
   divide).  Roughly 1.4-1.5M ARM instructions run per level frame; a host fast
   path for either loop would have to recognise engine-specific PC/register
   patterns, so the port leaves them to the interpreter and is engine-bound at
   the sustained numbers above.

One caveat on unmuted audio: one 0x800 block per command-2 frame is more than
real time above ~11 fps.  At the new rate the track fills, and
`WRITE_NON_BLOCKING` drops the surplus blocks (`drops` in the perf line) rather
than stalling the render thread.  The phone is kept at volume 0 for these
measurements, so the drops are not audible; a fixed wall-clock pump cadence
would be the next audio change if music at >11 fps becomes a requirement.

**What is left.**  Deathmatch (the same list path over a different mission file),
save/load and preferences.
