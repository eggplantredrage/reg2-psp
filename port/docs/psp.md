# A PSP port

Status: plays in PPSSPP with the PC game's data. On a PSP-2000 it crashed at the first start, on an unaligned store
(To do 2), now fixed and checked with PPSSPP's interpreter, not yet on the PSP again. In PPSSPP: the frontend, Downtown on foot and driving, sound and music, a
twelve-car explosion chain with four wanted stars, at 30 fps and at 60 (FRAME LIMIT 60), with about 29 MB of heap in
use. On hardware, speed and memory are what remain to measure (To do). Runs on every model: the PSP-2000 and later
(64 MB) as the PC game, the PSP-1000 (32 MB) in the 32 MB memory mode (Memory, below).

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

## Multiplayer

GTA2's network game (`NetPlay`: DirectPlay 3, the players' inputs in lockstep) on the port's own DirectPlay, with a
lobby in place of the Windows dialog. MULTIPLAYER in the start menu (a frontend page in the game's menu style, a frame at a time: `PortLobby::FrontendStep`; the game then boots as PLAY boots a map and the results lead back to the start menu), SELECT held while the game starts, or `GTA2_NET=1`;
the connection comes first:

- **Ad hoc**: PSP to PSP, no router (PDP datagrams in an ad hoc group named GTA2).
- **Wi-Fi**: PSPs and PCs on one network (UDP on port 47624; games found by broadcast). The PSP uses the first
  connection in Settings > Network Settings, or `GTA2_PSP_WIFI_PROFILE`.
- **Offline**: you against bots, no network at all.

Then host or join; the host picks the map, game type (frags, points, tag), limit, time, police and speed, and
starts once as many players are in as the map is for (the map follows the number who joined). Up to 6 players.

| File | |
|---|---|
| `compat/src/dplay_port.cpp` | The DirectPlay 3 subset GTA2 uses. The host holds the session: it numbers players and groups, applies every change and sends it to all, so each machine keeps the same copy (what `EnumGroups` and `GetGroupData` read). Messages go through the host. Every message but the discovery arrives once and in order (numbered, acked, sent again after 200 ms). Little-endian and written byte by byte, the same on a PC and a PSP. |
| `compat/src/dplay_net.cpp` | The datagram transports: UDP (BSD sockets; on the PSP after `sceNetApctlConnect`), PSP ad hoc PDP, and none (offline). |
| `src/net_lobby.cpp` | The lobby: what NetUi's dialog did (Join, Create, the settings, Start) through the same `NetPlay` calls. Drawn on the PSP's debug screen before the GE starts (`psp/net_lobby_psp.cpp`), in the terminal on a PC (`src/net_lobby_console.cpp`). |
| `src/net_bots.cpp` | The offline game's bots: players the host adds to its session (`port_DirectPlayAddBot`); each tick `Net_Receive_Players_Inputs` takes their buttons from here instead of waiting for them. They turn, walk, shoot when lined up, go round what blocks them (jumping now and then), take cars when far, fire car guns. Skill: easy, normal, hard. `GTA2_BOT_LOG=1` logs what they do. |

Cross-play with a PC: the Linux build has the same DirectPlay; start it with `-N` from a terminal and pick the
local network there. Both ends must be on the same LAN (broadcast), or `GTA2_NET_HOST=<address of the host>` on the
one that joins. The PC build of this was only syntax-checked here, not run.

Test variables: `GTA2_NET_CONNECTION` (0, 1, 2: the connection without asking), `GTA2_NET_AUTO=host|join` (no
buttons; the host starts when `GTA2_NET_PLAYERS` are in), `GTA2_NET_NAME`, `GTA2_NET_BOTS`, `GTA2_NET_BOT_SKILL`,
`GTA2_NET_TIME`, `GTA2_NET_MAP` (the offline game's map by its index; the run logs the list), `GTA2_NET_DROP` (percent
of UDP datagrams lost, to test the resends), `GTA2_NET_PORT`.

Two emulated PSPs: `PPSSPPHeadless --instance=1 --adhoc-server` and `--instance=2`, each with its own
`--memstick`, sharing `--sync-file` (4096 zero bytes) with `--sync-count=2`.

## Memory: the PSP-1000

A PSP-2000 or later gives the game about 54 MB of heap (`MEMSIZE=1` in the EBOOT); the city takes about 30 MB. A
PSP-1000 gives about 15 MB. The game decides at start-up which mode it runs in, for the whole run:
`port_LowMemory()` (`port/src/settings.cpp`). MEMORY MODE on the SCREEN page: AUTO (the default) takes the machine's,
told by the top of the user memory partition (`port_HardwareMemoryMb`: a block allocated from the top ends at
0x0A000000 with 32 MB, 0x0C000000 with 64; the model itself is told only to kernel code); 32 MB forces the small mode
on a later model (to try it); 64 MB is not offered on a PSP-1000. A change takes effect at the next start, and the
menu says so (RESTART). `GTA2_MEMORY=32|64` overrides it in tests.

The 32 MB mode, against the 64 MB one (the city's heap: about 30 MB down to 13.7 MB):

| | 64 MB | 32 MB |
|---|---|---|
| Sound banks (the level's 6 MB, the pause menu's) | 16-bit | IMA ADPCM in 64-sample blocks that decode alone (`miles.cpp`), a quarter of the size, played from any offset; the game addresses a stand-in range it never reads. The police radio's words are 8-bit sounds in the 16-bit bank (entries 69 to about 136, 5500 Hz, many at odd offsets), played on an 8-bit handle: that run, found from the odd entries and their rate, is kept as it is (about 155 KB); no read goes past the bank |
| Tiles | 64x64 | 32x32, every other texel (`gtx_0x106C::load_tiles`, `gPortTileShift`); the PSP shows a tile at about 36 pixels |
| Sprite textures | registered for every sprite in every remap (about 90,000, 7 MB) | registered when first drawn (`TextureCache.cpp`) |
| Texture budget | 12 MB | 2 MB, the least recently used evicted, in a 2.25 MB block of its own taken at start-up (`TexArena`): textures freed and allocated in the heap cut it into pieces until, after a few minutes, the minimap's rebuild found no room and crashed. A texture loaded once (the minimap's) goes to the heap when the block is full. Steady at 14.5 MB of heap over six minutes of teleports and explosions, no upload failed |
| Minimap rebuild (both modes: the ground read once a city, a territory crossed redraws only borders and tint) | its own buffers each time | in the renderer's conversion buffer (`GuRenderer::Scratch`), converted in place |
| GE display list | 1 MB | 256 KB (a busy street takes under 40 KB) |
| CPU surface (1 MB) | kept | allocated while the game draws on it, freed after 3 s unused |
| Pause menu | the frontend's style and fonts, loaded with the city | the city's fonts |

Both modes: palettes keep their 565 table and a pointer to the style's colours only (the texels are worked out at
each conversion, over a megabyte less), the heap leaves 1 MB outside it, not 2 (over 2 MB of 2 stayed free in a city).

`GTA2_PSP_ALLOCLOG=<bytes>` logs every allocation of that size and more with its caller (against `build_psp/gta2.map`),
tracks the live blocks of 1 KB and more (`GTA2_PSP_ALLOCMIN` for smaller), and lists who holds memory at each new peak
(every `GTA2_PSP_ALLOCSTEP` bytes, 1 MB by default), with the `GTA2_LOOP_STATS` reports, and at a failed allocation.
PPSSPP runs as a PSP-1000 with `--appendconfig` of an ini holding `[SystemParam]` `PSPModel = 0`.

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
| Ad hoc, two PSPs | lobby found the game, both loaded Downtown 2P, clocks in step, the same DRAWN! scoreboard at the time limit |
| Offline, three bots | 4-player Downtown; the bots find their way out and close in on the nearest player |
| PSP-1000 (32 MB mode) | frontend, Downtown 13.6 to 13.7 MB of heap of 15.2, the pause menu, teleports across the city, six cars blown up; offline bot games in all three cities' multiplayer maps; a two-PSP-1000 ad hoc game to its DRAWN! scoreboard; sound (`GTA2_AUDIO_DRIVER=disk`) |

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
   - `NetPlay.cpp` wrote and read packet fields unaligned the same way: those go through `memcpy` off x86, and
     `ReceiveGameMessage` hands the payload on from an aligned copy. A two-PSP ad hoc game under the interpreter
     with buttons pressed on both ran clean.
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
