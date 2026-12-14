# Windows games on NexusOS

NexusOS runs Windows games through Wine 10.0. Old, 2D, indie and light 3D games are the target: the system runs in a
virtual machine (QEMU), where 3D is rendered on the CPU by default. With `--vulkan` (below) Vulkan and Direct3D 9 to
12 run on your PC's graphics card, which is what heavy 3D games need; they are still slower than on Windows itself.
Games with a kernel anti-cheat driver (VALORANT, Roblox, ...) cannot run at all.

## Start NexusOS with `--gpu` for 3D games
`build.bat desktop` renders everything on the processor. **`build.bat desktop --gpu`** lets OpenGL - and with it
DirectDraw and Direct3D 7 to 11, which Wine translates to OpenGL - run on your PC's graphics card. Vulkan and
Direct3D 12 stay on the processor in both modes (QEMU for Windows cannot pass Vulkan to the graphics card).

## Start NexusOS with `--vulkan` for heavy 3D games
**`build.bat desktop --vulkan`** is `--gpu` plus Vulkan on the graphics card: Vulkan games, Direct3D 12 games (Wine
translates Direct3D 12 to Vulkan) and Direct3D 8 to 11 through DXVK all render on your graphics card.

It needs three things, once:
1. **Another QEMU.** QEMU's own Windows builds cannot do this; the WINQ-EMU fork of QEMU 11 can ("Venus" for Windows
   hosts, alpha software). It is built from its source with `arch\x86_64\venus_qemu\build_venus_qemu.sh` (MSYS2,
   about 40 minutes; `arch\x86_64\venus_qemu\README.md`), and NexusOS is told where it is:
   `python arch\x86_64\nexus_paths.py set NEXUS_QEMU_VENUS D:\somewhere\qemu\qemu-system-x86_64.exe`.
   Without it `--vulkan` stops with one line that says so; the other modes do not use it. NexusOS's window opens
   about ten seconds later in this mode than in the others.
2. **The Vulkan driver on the system disk**: the `venus` part of `arch\x86_64\gamegfx_install.py install` (a disk
   set up before 2026-12-10 gets it by running that again).
3. **DXVK for Direct3D 8 to 11**, in NexusOS's Terminal: `winegfx dxvk` (all Windows programs; `winegfx wined3d`
   takes it back, `winegfx app GAME.exe dxvk` is for one program). `winegfx` alone shows the state - with `--vulkan`
   it says `Vulkan: venus (host GPU ...)`. Vulkan and Direct3D 12 games need nothing.

Measured with the Unigine Heaven benchmark (Direct3D 11 through DXVK, RTX 5070, 4 virtual CPUs, 4 GB): 71 frames a
second at 1280x720 with low quality, 62 at 1280x720 with ultra quality and extreme tessellation, and 54 at 1600x900
with high quality and tessellation. The graphics card was at a fifth to a quarter of its load in all three: the
limit is the way of a frame through the virtual machine (it is copied to NexusOS's desktop by the processor), not
the card. `--gpu` alone gave 29-36 with Direct3D 9 at the low setting.

## What was tried (QEMU on Windows, 4 virtual CPUs, 2 GB; frames a second)

| game | what it uses | `build.bat desktop` | `build.bat desktop --gpu` (RTX 5070) |
|---|---|---|---|
| Cave Story (freeware original) | DirectDraw, 32-bit | 50 (its rate), window and fullscreen | 50 |
| Chocolate Doom + Freedoom | SDL2 / Direct3D 9, 32-bit | 35 (its rate) | 35 |
| SuperTux 0.6.3 | SDL2, OpenGL, MSI installer | 40 at 1280x720 | 62 |
| OpenTTD 14.1 | OpenGL / GDI | 56 | 60 |
| AssaultCube 1.3 | OpenGL first-person shooter, NSIS installer | 37-40 | 65 |
| GZDoom 4.14 + Freedoom | OpenGL | 34 with its "OpenGL ES" renderer only (see below) | 86 with its default renderer, 108 with "OpenGL ES" |
| Unigine Heaven 4.0 (heavy 3D benchmark) | Direct3D 9 | not usable | 29-36 at 1280x720, low quality |
| LOVE 11.5, Godot 4.3 (OpenGL renderer) | engines | start and draw correctly | |

The test that produced this is `tests/test_wine_games.py`; the full table with numbers is in
`docs/DEVELOPMENT_NOTES.md` ("Windows games: real games").

## Memory
`build.bat desktop` gives NexusOS 4096 MB on a PC with 16 GB or more that has the room right now, else 2048 MB (it
says so in one line). Large Windows programs need the 4096: every Windows process keeps its own copy of the DLLs it
loads. `build.bat desktop --memory 6144` (or the setting `NEXUS_MEMORY_MB`) chooses another size.

## The games disk
The system disk is small (8 GB, FAT32: no file of 4 GB or more). Games get their own disk: one file on your PC that
grows as you install games.

```
build.bat games-disk create            (64 GB at most; the file starts at a few MB)   [python arch\x86_64\build.py games-disk create --size 64G]
build.bat games-disk info | check
```
Where the file is: the setting `NEXUS_GAMES_DISK` (`python arch\x86_64\nexus_paths.py set NEXUS_GAMES_DISK D:\somewhere\games64.img`).
When the file exists, `build.bat desktop` attaches it, NexusOS mounts it at `/games`, and every Windows program you
start from the desktop lives there: "C:\Program Files" of Windows programs is `/games/wine/drive_c/Program Files`.
Without the file everything works as before, on the system disk.

## Getting a game into NexusOS
- **From your PC** (NexusOS not running): `build.bat games add C:\Downloads\setup.exe` or a whole folder
  (`build.bat games add D:\Games\CaveStory`). It appears in Files under `/games/incoming`. `build.bat games list`,
  `build.bat games remove NAME`, `build.bat games get NAME C:\somewhere` (copy a file or folder back, e.g. save games).
- **Inside NexusOS**: download with the browser and double-click the installer in Files.

Then double-click the `setup.exe` / `.msi`, or the game's `.exe` if it needs no installation. Installed games appear
in Launchpad and Spotlight like other Windows programs.

## Playing
- **Mouse in first-person games**: when a game captures the mouse, NexusOS shows a notice. Click once inside the QEMU
  window: the mouse is then held by the window and you can turn freely. **Ctrl+Alt+G** gives the mouse back.
  When the game shows its menu or ends, the normal pointer returns by itself.
- **Keys**: a fullscreen game or one that holds the mouse gets all keys, also the Windows key, F4, Ctrl+Space and
  Alt+F4. NexusOS keeps Alt+Tab and every Windows-key combination: **Windows+D** shows the desktop (the way out of a
  game that hangs).
- **Fullscreen**: games that switch the display to 640x480, 800x600 ... are scaled to the screen with black bars.
  Alt+Enter works where the game supports it.
- **Controllers**: Xbox 360 / Xbox One pads work as XInput controllers, other pads through DirectInput. A controller
  has to be passed to the virtual machine as a USB device.
- **Sound** works through the normal sound card; several programs can play at once.

## Steam
The Windows Steam client runs up to its sign-in window, and that window is complete: account name, password, QR code.
- **Install** it like any Windows program: SteamSetup.exe from store.steampowered.com, double-click it in Files. If
  the installer offers to start Steam at the end, do not let it - close what it started.
- **Start** it from Launchpad or Spotlight ("Steam"), or double-click its `steam.exe` in Files - and start it as the
  **first** Windows program: NexusOS says so when another one is still running. Started this way it gets what it
  needs (Wine's X11 driver and two options). Started another way - from the installer's last page, or with a plain
  `wine steam.exe` in Terminal - its window stays black.
- The first start takes two to three minutes until the sign-in window is there, and NexusOS needs its 4096 MB
  (`build.bat desktop` gives that on a PC with 16 GB or more).
- Games started from Steam - and every other Windows program started while Steam runs - go through the same X11
  driver. 3D works there (OpenGL, and Direct3D through Wine's wined3d), but it is drawn by the processor even with
  `build.bat desktop --gpu`: AssaultCube 40-42 frames a second instead of 65 with the graphics card. For the fastest
  3D quit Steam and start the game from Launchpad, Files or its own installer's entry. Vulkan is different: with
  `build.bat desktop --vulkan` it runs on the graphics card through this X11 driver too, and so do Direct3D 8-11
  with DXVK and Direct3D 12 (the Heaven benchmark, Direct3D 11, started with the X11 driver: 57 frames a
  second at 1280x720, against 71 with the Wayland driver).
- Signing in is yours to do: type your account in the window (or use the QR code with the Steam app). Not tried here,
  because it needs an account: the store, the library, downloading, starting a game from Steam.

## If a game is slow or shows nothing
- `build.bat desktop --gpu` renders OpenGL on your PC's graphics card (virgl). Direct3D 7-11 games use it too
  (Wine translates Direct3D to OpenGL). Vulkan and Direct3D 12 stay on the CPU - except with `--vulkan` (above),
  the mode for heavy 3D: then switch Direct3D 8-11 to DXVK with `winegfx dxvk`.
- A game with a choice of renderer, without `--vulkan`: prefer "OpenGL" / "OpenGL ES" / "Direct3D 9" over "Vulkan"
  and "Direct3D 12". With `--vulkan` it is the other way round: "Vulkan", "Direct3D 11" or "Direct3D 12".
  GZDoom without `--gpu`: start it with `+vid_preferbackend 2` (or Options > Display > "Preferred rendering API:
  OpenGL ES"); its default OpenGL 4.5 renderer works only with `--gpu`.
- Direct3D through DXVK instead of Wine's own (without `--vulkan` rarely faster, because Vulkan is on the CPU then):
  `winegfx app GAME.exe dxvk` in Terminal; `winegfx app GAME.exe default` takes it back; `winegfx` shows the state.
- A game that fails: start it from Terminal to see what it says (`wine "C:\Program Files\Game\game.exe"`), or set
  `NEXUS_WINE_LOG=/games/wine.log` to keep the output of programs started from the desktop.

## Limits
- No kernel anti-cheat, no DRM drivers.
- **Games started from Steam** run through Wine's X11 driver (see "Steam" above): OpenGL and Wine's own Direct3D
  on the processor only, also with `--gpu`. Vulkan, DXVK and Direct3D 12 use the graphics card there with
  `--vulkan` - measured with a benchmark started with that driver, not with a game started from Steam itself.
- **DXVK and a hidden game**: a fullscreen Direct3D game on DXVK that is hidden (Windows+D, Alt+Tab) stands still
  until it is in front again and then goes on; with Wine's own Direct3D such a game is told that it lost the
  device, as on Windows.
- Heavy 3D needs `--vulkan` (Vulkan, Direct3D 9-12) or `--gpu` (OpenGL, Direct3D 9-11); even then it is slower than
  on Windows itself: the game runs in a virtual machine, its drawing is translated, and every frame is copied to the
  desktop by the processor (that copy, not the graphics card, set the 71 and 54 frames a second above).
- Without `--vulkan`, Vulkan is CPU-rendered (QEMU's own Windows builds have no GPU Vulkan): DXVK and Direct3D 12
  games are too slow there.
- `--vulkan` rests on alpha software (the WINQ-EMU QEMU fork); it was tried with the BIOS boot only (not `--uefi`),
  on one PC (NVIDIA RTX 5070), with test programs for Vulkan and Direct3D 8-12 and the Unigine Heaven benchmark - no
  commercial game yet.
- The first start of a game can take longer: the CPU renderer compiles the game's shaders once.
- Tested in QEMU only; no physical PC.
