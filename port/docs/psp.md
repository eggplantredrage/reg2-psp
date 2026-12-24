# A PSP port

Status: plays in PPSSPP with the PC game's data. On a PSP-2000 it crashed at the first start, on an unaligned store
(To do 2), now fixed and checked with PPSSPP's interpreter, not yet on the PSP again. In PPSSPP: the frontend, Downtown on foot and driving, sound and music, a
twelve-car explosion chain with four wanted stars, at 30 fps and at 60 (FRAME LIMIT 60), with about 29 MB of heap in
use. On hardware, speed and memory are what remain to measure (To do). Targets the PSP-2000 and
later (64 MB); a PSP-1000's 32 MB is unlikely to be enough.

Port by Kevin LeBlanc (eggplant48), on reG2-3DS's platform layer.

## What helps

- The PSP is 32-bit and little-endian like the PC, so the game's structures keep their sizes and the data files load
  as they are, as on the 3DS.
- pspdev ships SDL3 with a PSP backend: threads, files, audio (`PSP audio driver`) and the buttons as a gamepad
  (`PSP builtin joypad` in SDL's mapping table). The compat layer (`port/compat/`) builds as it is.
- reG2-3DS already made the shared code fit a small handheld: the renderer is one class behind `IRenderer`, the
  3DS-only speedups (map cache, sound on the second core) stay off elsewhere, and the console controls exist.

## Toolchain

- **psp-g++ compiles everything.** The 3DS build has clang compile and GCC link, because the game needs clang's MSVC
  extensions. That is no option here: clang has no MIPS EABI (`-mabi=eabi`: "unknown target ABI"), and pspdev's
  newlib, libstdc++ and SDL3 use it (eight argument registers, where o32 has four). So GCC takes the game:
  - `port/compat/prelude.hpp` defines the MSVC keywords for GCC (`__stdcall`, `__cdecl`, `__declspec(x)`, `__int64`, ...).
  - `-fpermissive` and `-Wno-narrowing` take what clang's `-fms-extensions` took: extra qualifications on member
    declarations, HRESULT constants in `long`s, an rvalue's address.
  - The game's `defined(__clang__)` tests that mean "not VC6" also accept `__GNUC__` (`Source/error.*`,
    `Function.hpp`, `input.cpp`, `InputRecorder_67F8B0.cpp`).
  - `-D_GNU_SOURCE` for newlib's `FNM_CASEFOLD`.
- `-G0`: no small data section (the game's globals would overflow it). `-O2` as on the 3DS.
- **No double precision on the Allegrex's FPU:** each `double` operation is a libgcc call (`__adddf3`, ...). Found in
  PPSSPP's profiler (`PPSSPPHeadless --jit-profile`) when burning cars stopped the game, 6.9 s a frame:
  - the Miles mixer's `double` position (`compat/src/miles.cpp`: `MixSampleAs`, `MixStream`), five calls per frame
    and voice at 44.1 kHz: on the PSP a 32.32 fixed point position, as fine, with the `double` fields converted once
    per call. 30 fps through the explosions after it, the mixer at about 1% of the time.
  - the game's double literals (`1.0 / (z + 8.0)` in each sprite corner's projection, `Source/sprite.cpp`), from the
    decompilation's x87 code: `-fsingle-precision-constant` makes them floats without touching the matched source.
  - `PortInterp`'s `Lerp` (FRAME LIMIT 60, four per sprite): the step's part in float on the PSP.
  What is left (the frame loop, `PortView`, `VidSystem::Flip`, debug displays) runs once per step or frame.
- **`int32_t` is `long` in newlib for MIPS.** `port/renderer/gta2_api.hpp` now defines `u32`/`s32` as `unsigned
  int`/`int`, as `Source/types.hpp` does: with `(u)int32_t` the port functions shared with the game
  (`port_SetViewTurn`, `port_SetHudGroup`, `port_KeepHudGroup`) mangled differently on the two sides and did not link.
  The same reason makes `port/psp/psp_types.hpp` (included before any pspsdk header) supply pspsdk's legacy `u32`/`s32`
  itself, through its `PSP_LEGACY_TYPES_DEFINED` guard.
- `-fshort-wchar` as on the other builds, with the game's own wide string functions (`port/compat/wstr.hpp`).

## Build

With pspdev installed and `PSPDEV` set:

```sh
psp-cmake -S port/psp -B build_psp -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build_psp
```

`build_psp/EBOOT.PBP` is the result. Options: `-DGTA2_PSP_LTO=ON` (link time optimisation), `-DGTA2_PSP_TITLE=...`
(the XMB's title). An `ICON0.PNG` (144x80) and `PIC1.PNG` (480x272) in `port/psp/xmb/` go into the EBOOT if present
(no game art).

## Install

```
ms0:/PSP/GAME/reG2/EBOOT.PBP
ms0:/PSP/GAME/reG2/data/        the PC version's data folder (fstyle.sty, e.gxt, the cities' .gmp, .sty, .scr, audio)
```

`ef0:` (PSP Go's internal memory) works too. On Linux, `port/tools/extract_gta2.sh` pulls `data` from the free
installer. Without the data, a screen lists where it looked. The game writes `gta2_log.txt` there (stderr and SDL's
log, unbuffered so it survives a crash) and reads `gta2_env.txt` (`KEY=VALUE` lines) for the port's options:

| Variable | Effect |
|---|---|
| `GTA2_PSP_TEXMB=12` | The game's textures' budget in MB; the least recently drawn are evicted past it. |
| `GTA2_PSP_VSYNC=0` | Swaps without waiting for the vertical blank. |
| `GTA2_PSP_CIRCLE_SELECT=1` | Circle selects in menus and cross goes back, the Japanese way. |
| `GTA2_LOOP_STATS=1` | Steps and frames per second, and their times, in the log; and every 5 seconds the heap in use, its peak, the textures' memory, evictions and the system's free memory. |
| `GTA2_PSP_TRACE=1` | The start-up trace (each GE set-up step, each draw of the first frames, the audio device's opening) kept on past the third frame. It is always on until then, so a crash at start shows its last step. |
| `GTA2_PSP_MINIMAP=0` | No minimap. |
| `GTA2_PSP_TESTPATTERN=1` | A test card over each frame (vertex colours, the three texture formats, alpha test, blending, perspective, scissor): checks the GE path without the game's data. |

## Layout: shared and PSP-only

| Part | PSP build |
|---|---|
| `Source/`, `test.cpp` (the game) | shared |
| `port/src/`, `port/compat/`, `port/renderer/` (but the OpenGL files) | shared |
| `port/renderer/gl_*`, `sdl_gl_context.cpp` | replaced by `port/psp/gu_*` |
| `port/setup/` | replaced by `port/psp/platform_psp.cpp` |

Seams in shared files, each next to the 3DS's:

- `renderer/vid_system.hpp`: `BackendRenderer` is `GuRenderer`.
- `compat/src/main.cpp`: newlib's constructors take no arguments, as on the 3DS.
- `compat/src/window.cpp`: the event pump left out after the frame loop's actions, as on the 3DS.
- `src/settings.cpp`: the frame limit 30 or 60, as on the 3DS.
- `renderer/gbh_api.cpp`: images kept at half size (`kImageShift`): the screen shows the frontend at 0.57, and it
  keeps the frontend's 640x480 images under the GE's 512 texel limit.
- `src/platform.cpp`: the PC's feature table left out; the PSP's is in `platform_psp.cpp`.
- `compat/src/miles.cpp`: the mixer's position in fixed point (Toolchain, double precision).
- `src/interpolation.cpp`: `Lerp` in float.

## The renderer

`port/psp/gu_renderer.cpp`, from the 3DS one's behaviour, classic look only:

- The game draws at 846x480 (`GameSize` for a 480x272 screen); the projection scales by 272/480.
- **Perspective:** vertices go to the GE as `(x w, y w, w)` with `w = 1/rhw`, and the projection takes the third
  component as w. The GE divides back, so positions match D3D's pre-transformed vertices exactly at any depth, and the
  buildings' walls are textured perspective correct (through mode would have warped them).
- **Textures:** 16-bit (565 opaque, 5551 binary alpha, 4444 otherwise), padded to powers of two (edge texels
  repeated), swizzled, in main RAM. Above 512 texels they are halved. The game's textures (`SetEvictable`) are kept
  within `GTA2_PSP_TEXMB`, least recently drawn evicted first; `Evicted` asks the game to upload them again from the
  next frame on, so a texture that does not fit is not retried every draw.
- **Lighting:** none in the renderer (`MaxShaderLights` -1): `gbh_api.cpp` lights the vertices on the CPU.
- **Frames:** one 1 MB display list (`GU_DIRECT`), synced at the end of each frame; memory the GE may still read (a
  replaced or freed texture) is freed after that sync. Draws are batched while texture, state and scissor stay.
- **The CPU surface** (the frontend's 16-bit drawing, up to 846 wide) is converted to 5551 into a 1024-texel-wide
  buffer and drawn in 256-wide strips, each a texture window into it.
- Two RGB565 framebuffers in VRAM, dithered; no depth buffer (the game draws back to front). About 1.4 MB of VRAM is
  left for a texture cache.

## The minimap

`port/psp/minimap_psp.cpp`: north up, in the bottom left corner over the world; while a brief shows (a character's
portrait and lines, there too) it steps up above it and back down after (`minimap_hud_psp.cpp` reads the brief's top);
hidden in the frontend and while the pause menu is open. What it shows comes from
`port/3ds/minimap_game.cpp` and the city signature from `port/3ds/hud_theme.cpp`, shared with the 3DS:

- the ground: each block's lid colour, lighter when taller, built once per city into a 256x256 texture (one texel a
  block), about 35 blocks across;
- the territories' borders in their gang's colour, the one the player is in tinted (built again when it changes);
- mission phones as their pip, the info phone and the other gangs' territories as the gang's icon (the game's own HUD
  sprites), save points as a cross; off the window, on its edge towards them;
- the player's arrow, turned with the player;
- frame J of `port/docs/minimap` (drawn from code, no game pixel) at 150 logical pixels (85 on the screen), its glass
  over the map, its gang lamp in the territory's colour and its other lamp red where that gang hates the player.

## Controls

The 3DS's console controls (`compat/src/pad.cpp`), on SDL's positions of the PSP's buttons: cross is south, circle
east, square west, triangle north. They use only the stick, d-pad, L, R and the face buttons, so the PSP has them all
(ZR's alternative fire has no button). CONTROLS CLASSIC, MODERN and CLASSIC D-PAD as on the 3DS; no TWIN STICK (one
stick). START and SELECT as on the 3DS.

## Tested in PPSSPP

`PPSSPPHeadless --memstick=<dir>` with the PC data in `<dir>/PSP/GAME/reG2/data`, `GTA2_INPUT=100:pad.a,160:pad.a`
(into Downtown), `GTA2_TEST_CAR`, `GTA2_TEST_BOOM=330:12:1.5` and `GTA2_TEST_WANTED=330:4`, `--frame-stats`,
`--dump-audio`, `--screenshot-at`:

| | |
|---|---|
| Frontend | drawn right (backgrounds, logo, menu text), 4:3 in the middle of the screen, music |
| Downtown | 846x480 scaled to the screen, walls in perspective, lights, peds, HUD; 30.3 steps and 30 frames a second |
| Driving | a car spawned, driven with R, the camera following |
| Twelve cars burning and blowing up, 4 stars | 30 fps (60 with FRAME LIMIT 60) after the mixer fix; 6.9 s a frame before |
| Memory | 28.8 to 29.3 MB of heap in use in the city, textures 1.4 to 1.9 MB, nothing evicted |
| Sound | the PSP audio driver, frontend music and game sounds (`--dump-audio`) |

PPSSPP's CPU timing is not the hardware's: the frame rates say there is no pathological slowdown left, not that a
PSP keeps them.

## To do, by likelihood of trouble

1. **Speed on hardware.** `GTA2_LOOP_STATS=1` gives the step and draw times; FRAME LIMIT 30 (the original's) is the
   default. The 3DS (268 MHz) needed its PGO and a map cache for its 30 fps; the PSP's 333 MHz MIPS with its texture
   reads from main RAM is the open question.
2. **Unaligned loads and stores.** MIPS raises an address error where the ARM11 (with clang's defaults) and x86 take an
   unaligned word: on the PSP a black screen, then it switches off. PPSSPP's JIT lets them through, but its
   interpreter does not: `PPSSPPHeadless --cpu=interpreter` stops on one with `SIGSEGV at <odd address> ... PC <pc>`
   (the PC against `build_psp/gta2.map`, or a `RelWithDebInfo` build and `psp-addr2line`). Run it on a fresh install
   (an empty `player/`, no `gta2_registry.ini`), as the first start takes other paths.
   - Found and fixed: `PlyDat::SavePlySlotDat` (the first start writes the save slots) stored the 9-byte records'
     words with `*reinterpret_cast<u32*>`; off x86 they go through `memcpy`.
   - Checked and aligned: the high score file's records (multiples of 4 bytes), `car_info` and the zones (bytes),
     the sprite deltas (read byte by byte off x86), the `#pragma pack(1)` structures (GCC's unaligned accesses).
   - Left: `NetPlay.cpp` writes packet fields unaligned the same way; multiplayer has no PSP network code anyway.
   - Interpreter run, fresh install, clean: the first start, the frontend, Downtown, twelve cars blown up with four
     stars, a car spawned (45 emulated seconds). Not yet: a mission, the pause menu, back to the frontend.
3. **Memory.** 29 MB of heap in the city leaves about 15 MB on a PSP-2000. Going back to the frontend after a game was
   the 3DS's tight spot (fragmented heap); not yet tried here.
4. **Off-screen geometry.** The GE's coordinates wrap beyond its 4096 pixel range: a triangle far off screen would
   show where it should not. GTA2 draws close to the view, so none seen; a CPU cull would settle it.
5. **Mipmaps** (the 3DS has them) for the world at 0.57: without, distant tiles shimmer a little.
6. VRAM texture cache for the most drawn textures (the city's tiles).
7. 3D sound: no OpenAL here, so the 2D mix only, as the PC without OpenAL Soft (pspdev has an OpenAL build to try).
8. Static destructors: newlib's `atexit` list held 32 on the 3DS, so it builds with `-fno-c++-static-destructors`,
   which GCC lacks. HOME exits through `sceKernelExitGame`, so they do not run there.
