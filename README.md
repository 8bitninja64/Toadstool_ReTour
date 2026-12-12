# Toadstool ReTour

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

Work-in-progress native PC port of **Mario Golf: Toadstool Tour** (GameCube: USA, GFTE01, and Europe, GFTP01) by static
recompilation. You supply your own disc image; the game code is recompiled from it on your PC.
This repository contains no game code or data.

**Status:** playable but not finished. The intro movies, title screen, saving, menus and rounds of golf
run natively (Windows; Linux reaches gameplay too). Gameplay runs at full speed (60 fps) on a
mid-range laptop; not yet tested on slower machines.
See [docs/PROGRESS.md](docs/PROGRESS.md) and [docs/BLOCKERS.md](docs/BLOCKERS.md).

## Installing on Windows
1. Download `ToadstoolReTour-windows-x64.zip` from the [Releases](../../releases) page and unzip it anywhere you
   can write to (not Program Files).
2. Open **ToadstoolReTour.exe** and choose your Mario Golf: Toadstool Tour disc image, USA or Europe (`.iso`, `.rvz`,
   `.gcm`, `.wia`, `.ciso` or `.gcz`).
3. Confirm the one-time preparation: the game code is compiled from your disc (a few minutes; a console window
   shows the progress), then the game starts. Later starts go straight to the game.

**Nothing else to install:** no Python, Visual Studio or Windows SDK. The release carries its own compiler and
Python (in `tools`, checked against their published SHA-256), works offline and needs no administrator rights.
Keep the `tools` folder: an update that changes the game code compiles it again. The disc image is read in place
and remembered. The compiled game code (`mgtt_game.dll`), saves and settings live in `%APPDATA%\Toadstool ReTour`;
never share the `mgtt_game.dll` built from your disc. Windows 10/11 64-bit.

## Installing on Linux and Steam Deck
1. Download `ToadstoolReTour-linux-x64.tar.xz` from the [Releases](../../releases) page and unpack it anywhere
   you can write to.
2. Run `ToadstoolReTour` and pick your disc image (a file chooser through `zenity` or `kdialog`, or pass it:
   `./ToadstoolReTour --disc "path/to/disc.iso"`).
3. A window asks to compile the game code from your disc and shows the progress. Everything it needs comes
   with the game (its own compiler), apart from `python3`, which SteamOS and desktop distributions include.

Needs x86-64 Linux with glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora, Arch, SteamOS) and Vulkan. On a
Steam Deck in Game Mode, add `ToadstoolReTour` as a non-Steam game (no Proton). Data lives in
`~/.local/share/Toadstool ReTour`.

**Updates:** the game looks for a new release when it starts (one request to GitHub; turn it off in F1 > Update).
F1 > Update downloads it, checks its SHA-256 against GitHub's, installs it in place and restarts; settings, saves
and the compiled game code stay. Unzipping a newer release over the old one works too.

[RecompLauncher](https://recomplauncher.com) installs, sets up and starts the game (`recomplauncher.json`, in every
release): pick your disc image there, and its setup step compiles the game code without a window
(`ToadstoolReTour --prepare --disc <image>`). Started from the launcher, the game keeps everything (settings, saves,
caches, the compiled game code) in the launcher's data folder for it (`recompdata` in the game's folder) and leaves
updates to the launcher; F1 > Update says so.

## Discs and languages
- **USA** (GFTE01): English. **Europe** (GFTP01): English, French, German, Spanish and Italian.
- The languages are the European disc's own: the USA disc has English text only. Press **X on the title screen** to
  choose one; your save remembers it. A new save starts in your system's language (`language` in `settings.ini`
  changes that).
- Each disc keeps its own saves and compiled code: the first start with the other disc compiles that one once.
  F1 > Disc switches between them. The European version runs at 60 Hz here, as fast as the USA one.
- The port's own menus (F1 and Recomp Options) are in English.

## Playing
- **F1** (or Esc, Z+Start on a GameCube pad, Back/View on a PC pad): settings menu, pauses the game.
- The mouse cursor hides itself over the game window 2 seconds after the mouse was last used.
- **Recomp Options** in the game itself: press X on the Options screen (main menu > Options) or on the pause menu
  in a match. Display, graphics, picture, game, cheat and audio settings in the game's own windows; changes apply
  at once and are saved (rows that need a restart say so). Button mapping and updates are in F1.
  Display (widescreen and field of view, ultrawide menu limit, resolution and supersampling, anti-aliasing, anisotropic filtering and mip bias,
  sharpening, colour and colour-blind filters, texture packs, experimental frame interpolation for 120/240 Hz displays), Game (skip intro, fast-forward, Discord status), Cheats (unlock everything, perfect Auto impact, infinite power
  shots and mulligans, no wind, fairway lies, hold Z to sink the ball, one-stroke holes, 999 coins), Audio, Controls (keyboard rebinding, gamepad remapping, button prompts), Disc, Update.
  The menu's button hints follow the controller you used last (Xbox, PlayStation, Nintendo, GameCube or keyboard).
- **Discord** (off by default): F1 > Game > Discord shows "In the menus" / "On the course" in your Discord status. It
  talks only to the Discord app on your computer and needs your own application ID from discord.com/developers
  (the application's name is what Discord shows; none ships with the game).
- **F12**: screenshot of the game image at its rendered resolution, saved to the Screenshots folder in the
  user data folder (next to settings.ini).
- **F9**: hide or show the in-match HUD (photo mode; remembered until you press F9 again). F1 > Display also places
  the HUD at the screen edges and sets its size.
- Every new display option starts at the original look, except three pure quality options that are on by default
  and can be turned off in F1 > Display: the game's camera widened for widescreen (no pop-in at the sides),
  anisotropic filtering on all 3D textures, and smooth foliage edges (with MSAA on). Shadows are also drawn
  correctly with the centered widescreen HUD.
- With widescreen on, the window shows the part of the picture a TV showed (F1 > Display > "Hide TV overscan
  edges", on by default): the game sends only 448 of its 480 lines to the TV, so the black band under the menus and
  leaderboard and the leftovers at the bottom of the fly-by transition stay out of sight, as they did on a TV.
- **Texture packs** (Dolphin format, `.dds`/`.png` named `tex1_...`): put them anywhere under the `mods` folder
  next to `ToadstoolReTour.exe` (created at the first start; also with RecompLauncher). **F1 > Display > Open mods
  folder** or **Recomp Options > Graphics > Open Mods Folder** opens it. Updates leave it alone. They load at start
  (F1 > Display > Load texture packs, on by default). Dolphin layouts work as they are: `mods\GFTE01\...`,
  `mods\GFT\...`. Packs already in the older `Textures` folder in the user data folder still load. Recommended: NickPancakes' hand-made 4x UI pack (sharper menu and HUD
  text, made for this US version), from its
  [Dolphin forum thread](https://forums.dolphin-emu.org/Thread-mario-golf-toadstool-tour-gcn-4x-ui-texture-pack):
  open the downloaded zip and copy its `textures\GFT` folder to `mods\GFT`. The pack also redraws the "Lefty"
  icon, and its author notes it removes the Mario and Toad pictures from the in-match HUD: delete its
  `GFT\ui\hud\mario` and `GFT\ui\hud\lie` folders to keep the originals. Packs are made and shared by their authors; none ships with the game.
- After updating to a version that adds game hooks, the first start compiles the game code from your disc again
  (a few minutes, as on the very first start).
- **Tab** (or right stick click): fast-forward while held (2-8x, or toggle; F1 > Game).
- **Alt+Enter / F11**: fullscreen.
- Modern features done and planned: [docs/MODERN_FEATURES.md](docs/MODERN_FEATURES.md).

## Building (Windows, development)
Requirements: Visual Studio 2022 Build Tools (clang-cl), CMake, Ninja, Python 3, your own disc image.

```
DolphinTool extract -i "Mario Golf - Toadstool Tour (USA).rvz" -o orig
copy orig\sys\main.dol orig\main.dol
powershell -ExecutionPolicy Bypass -File tools/build.ps1 -Target mgtt
build\windows-clang\ToadstoolReTour.exe --disc "Mario Golf - Toadstool Tour (USA).rvz"
```

## Credits and licences
Runtime and recompiler forked from the author's NFL Blitz 2003 port (MIT). Graphics through
[Aurora](https://github.com/encounter/aurora) (MIT) on Dawn/WebGPU and SDL3. SDK function names come from
signature matching against the public Melee, Metroid Prime and Twilight Princess decompilations.
Not affiliated with Nintendo or Camelot.
