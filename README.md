# synd: Syndicate Plus 64bit

A static recompilation of the 1993 DOS game *Syndicate Plus* (Bullfrog's *Syndicate* with the *American Revolt*
data disk) into a native 64-bit program for **Windows (x64)** and **macOS** (one universal app for Apple silicon
and Intel Macs, macOS 11 or later).

The original 32-bit DOS/4GW programs are translated to C function by function (`tools/recomp.py`); a small
portable runtime stands in for DOS, DPMI, the BIOS, the VGA card, the timer, the keyboard, the mouse, the Sound
Blaster and the AdLib (OPL2) chip.  The result is the original game, unchanged, running at its original pace,
with its own sound and music, in a window or full screen.

| The game selection | The intro | Syndicate's main menu |
|---|---|---|
| ![The launcher: Syndicate or American Revolt](screenshots/1-game-selection.png) | ![The intro](screenshots/2-intro.png) | ![The main menu](screenshots/3-main-menu.png) |

**You need your own copy of the original game.**  Nothing of the original game is in this repository: not its
programs or data, and not the C code generated from its programs.  The program reads the original files at run
time and checks that they are the ones it was built from.

## Download

[Releases](https://github.com/Buyukcaglar/synd/releases) has the Windows program (`Syndicate64.exe`, 64-bit
Windows 10 or later) and the macOS app (signed and notarized).  On first start it asks for the folder of your
Syndicate Plus installation (the one with `SYND.EXE`), then remembers it.

## Playing through a launcher

Two launchers can install and start the program for you.  Neither contains or downloads the game: both ask for
the folder of your own Syndicate Plus installation (the one with `SYND.EXE`).

- **[RecompLauncher](https://recomplauncher.com)**: install *Syndicate Plus 64bit* there, pick your game folder
  once and press Play.  It starts `Syndicate64.exe --game-dir <folder>`; its page for the game has the full
  screen setting and opens the saves, which are in `Save` beside the program.
- **[sp00nznet's recomp-launcher](https://github.com/sp00nznet/recomp-launcher)** (Windows): `launcher/` holds
  its description of this program.  In a checkout of this repository `launcher\setup.ps1 -Game "<folder>"`
  downloads the newest Windows release into `play\` and writes `Syndicate Plus (recomp).cmd`, which starts it
  with your game folder.  The releases have no separate installer.

Either way the program checks that the game's programs are the release it was built from, and says so if they
are not.

## The game files

The program needs the Syndicate Plus files as installed by the original (DOS) game, for example from the CD
or a digital release: the folder with `SYND.EXE`, `DOS4GW.EXE`, `DATA`, `SYNDICAT` (Syndicate), `DATADISK`
(American Revolt) and `SYND`.  English, French, Italian, Spanish and German installations all work.  The files
are never changed: everything the game writes goes to a `Save` folder next to the program.

## Building

Both platforms build the same way: first the C code is generated from your copy of the game, then CMake builds
the program.

1. Put the game folder (the one with `SYND.EXE`) at `_references/dos` in this repository.
2. Generate the code (Python 3 and [Capstone](https://www.capstone-engine.org/)):

       pip install capstone
       python3 tools/gen_all.py         # writes gen/ (about 38 MB of C)

3. Build:

   - **Windows**: Visual Studio 2022 or later with the C++ workload, then `build.cmd`.  The result is
     `build/Syndicate64.exe` (and `synd_headless.exe`, the test program).
   - **macOS**: the Xcode command line tools, CMake and optionally Ninja (`brew install cmake ninja`), then
     `./build.sh`.  The result is `build/Syndicate64.app` (universal) and `build/synd_headless`.

When `_references/dos` is present the build puts the game files *inside* the program (CMake option
`SYN_EMBED_GAME`), so your own copy is one self-contained file to keep or carry around.  Such a build contains
the game: keep it to yourself.  Configured with `-DSYN_EMBED_GAME=OFF` (on macOS: `./build.sh
-DSYN_EMBED_GAME=OFF`) CMake builds a program that asks for the game folder instead.

On macOS the app is signed ad hoc by default, which is enough on the Mac that built it.  To give it to others,
sign it with a Developer ID and notarize it:

    ./build.sh -DSYN_EMBED_GAME=OFF -DSYN_CODESIGN_IDENTITY="Developer ID Application: <name> (<team id>)"
    tools/notarize_mac.sh build/Syndicate64.app <notarytool keychain profile>

## Playing

The original launcher comes first: pick *Syndicate* or *American Revolt* with the arrow keys and Enter (the
launcher has no mouse pointer, as on DOS).  Without game files built in, the program looks for the game next to
itself, in `_references/dos` of a source checkout and in the folder chosen last time; otherwise it asks.

Saved games go to `Save/Syndicate` and `Save/American Revolt` next to the program (on macOS: next to
`Syndicate64.app`, never inside it), the settings to `Syndicate64.ini` beside it.  Where that folder cannot be
written to, both go to `%LOCALAPPDATA%\Syndicate64` (Windows) or `~/Library/Application Support/Syndicate64`
(macOS).

| | Windows | macOS |
|---|---|---|
| Full screen (on the display the window is on) | Alt+Enter, or the window menu | Ctrl+Cmd+F, the green button, or View > Full Screen |
| CRT scanlines (off at first, remembered) | Alt+S, or the window menu | Cmd+Shift+S, or View > CRT Scanlines |
| Widescreen missions (on at first, remembered) | Alt+W, or the window menu | Cmd+Shift+W, or View > Widescreen Missions |
| Smooth motion (with widescreen missions; off at first, remembered) | Alt+I, or the window menu | Cmd+Shift+I, or View > Smooth Motion |
| Zoom in a mission (remembered) | mouse wheel, or Ctrl with + and -; Ctrl+0 back | mouse wheel, two fingers or a pinch on a trackpad, Ctrl or Cmd with + and -; Ctrl+0 or Cmd+0 back; also in the View menu |
| Release the captured mouse (and capture it again) | Alt+M | Cmd+Shift+M, or View > Capture Mouse |
| HD cutscenes (with a `Movies` folder; remembered) | Alt+H, or the window menu | Cmd+Shift+H, or View > HD Cutscenes |
| About | the window menu (Alt+Space) | the app menu |
| The game's Alt key | Alt | Option |
| Right button | right click | right click or Ctrl+click |

In full screen the pointer stays on the picture while the game has the focus (free in menus, dialogs and when
you switch to another program).  In a window a click in the picture also captures the pointer there (the title
bar says so) until Alt+M (on the Mac: Cmd+Shift+M) releases it or the window loses the focus.  The game pauses while a dialog is open or the window is minimized.  The
window, the menus and the About box follow the system's dark or light mode.  On a Mac laptop the function keys
need Fn unless they are set to act as standard function keys.

## Widescreen missions

New in 1.1.  A mission fills the window or the screen instead of a 4:3 picture: the city
view gets more columns to the left and to the right (a 16:9 screen shows 704x400 instead of 640x400 game pixels,
21:9 shows 928x400, at most 1152x400; a 16:10 screen is filled exactly by the original 640x400).  Menus,
briefings and cutscenes stay 4:3.  Alt+W or "Widescreen missions" in the window menu switches it (on the Mac:
Cmd+Shift+W or View > Widescreen Missions).

The game's drawing code is not changed for it.  Every frame the game's own functions draw the view again with
the camera moved to the side, and the added columns are taken from those pictures; the program's memory is put
back afterwards, so the game itself runs exactly as without it (`src/game/wide.c`).  You can point and click
anywhere in the wide view.  Known limits: what the game draws on top of the view at fixed screen positions stays
inside the original 512-pixel part; at the edge of a map the columns beyond the game's scroll limit are shown
but cannot be clicked.

New in 1.2: in a mission the mouse wheel, or Ctrl with + and - (on the Mac also Cmd, and a pinch), zooms the city view around the
pointer in small steps (each about 12%): from where the 400 lines of the picture fit the window, up to three
steps closer and out until a game pixel would be smaller than a screen pixel (at most 2560x1200 game pixels of
city, with more lines above and below as well).  Ctrl+0 goes back.  The agents' panel keeps its size, and every
game pixel has the same size on the screen.

## Smooth motion

New in 1.2.  The game shows a new picture about 20 times a second, and its view scrolls in jumps of a whole tile
(32 or 16 game pixels).  With smooth motion the window shows a picture at every refresh of the screen instead:
the view slides evenly over the city, people and vehicles move between their places in two of the game's
frames, and the pointer follows the mouse at once.  For each frame of the game up to four pictures are drawn
(fewer when that takes too long), the last of them the game's own and the others in between, with the game's
own drawing functions and its memory put back afterwards, as for the widescreen view: the game runs exactly as
without it.  The price is a little delay: what you see is up to one frame of the game (about 50 ms) behind.
Things that appear, vanish or jump are shown as they are.  Alt+I or "Smooth motion" in the window menu switches
it (on the Mac: Cmd+Shift+I or View > Smooth Motion); it needs widescreen missions and is off at first.

## HD cutscenes

New in 1.1.  With a folder `Movies` next to `Syndicate64.exe` (or `Syndicate64.app`) the intro, the end-of-game
animations and the menu transitions are shown from video files while the game plays them as always: its sound,
its timing, its keys.  What the game draws over an animation (the intro's text in the game's language, menu
text, the pointer) is drawn over the video.  Animations without a file play as before.

**The ready-made pack**: [Syndicate Plus 64bit HD cutscenes on ModDB](https://www.moddb.com/games/syndicate/addons/syndicate-plus-64bit-hd-cutscenes-4k-ai-upscale) has the 29 animations of both
games, AI upscaled to 2880x2160.

1. Download `Syndicate64-HD-Cutscenes-1.0.zip` there (about 310 MB).
2. Unpack it next to `Syndicate64.exe` (or `Syndicate64.app`), so that there is a folder `Movies` with
   `INTRO.mp4`, `MTITLE.mp4` and the others beside the program.  (Any other place works with
   `--movie-dir <folder>`.)
3. Start the program.  Alt+H or "HD cutscenes" in the window menu (on the Mac: Cmd+Shift+H or View > HD
   Cutscenes) switches between the videos and the original animations; the entry is only there when the folder
   was found.

The pack needs version 1.1 or later of the program and still your own copy of the game: it replaces pictures
only, the game plays its own sound and music.  The videos are decoded with Media Foundation on Windows and
AVFoundation on the Mac, both part of the system.

**Your own upscales** (Python 3, ffmpeg and the game files in `_references/dos`):

1. `python tools/export_cutscenes.py --menus` writes the original animations to `out/cutscenes`
   (`native-lossless`: pixel-exact H.264 RGB; `4x-yuv420`: for tools that cannot read that).
   `docs/native-lossless-export.md` describes the format.
2. Upscale them.  Keep every frame: the same number of frames, or each frame the same number of times.  For the
   intro use `INTRO_frames` (the animation's frames; the game writes the text itself), not `INTRO`.
3. `python tools/import_movies.py FOLDER_WITH_UPSCALES --out Movies` names them `NAME.mp4` and encodes them as
   the player needs them: H.264, 4:3, at most 2160 lines.

## Tests

    python3 tests/run_tests.py           # about 20 s to 1.5 minutes; --quick leaves out the full-length intro
    SYND_ARCH=x86_64 python3 tests/run_tests.py    # macOS: the Intel half of the universal build (Rosetta)

The tests play the games headless on an emulated clock (runs repeat exactly) and check pictures, files and
sound: the launcher in several installations, the main menus of both games in every language, a mission, shooting,
saving and loading, the intro music and length, the built-in files, that two runs end on the same frame, the
widescreen mission view, the zoom, smooth motion and the recognition of the HD cutscenes' frames.
They need the game files in `_references/dos`.

## Layout

| Path | What it holds |
|------|---------------|
| `tools/` | `le.py` (LE/LX loader), `discover.py` (code discovery), `recomp.py` (x86 to C translator), `gen_all.py` (writes `gen/`), `pack_game.py` (the built-in game files), `find_wide.py` (finds the widescreen view's functions in every game program), `export_cutscenes.py` / `import_movies.py` (the HD cutscenes), icon and notarization helpers |
| `src/rt/` | the portable runtime: CPU state, DOS/DPMI/BIOS, VGA, timer, keyboard, mouse, Sound Blaster and OPL2 |
| `src/game/` | which recompiled DOS programs make up the game and how it starts; the widescreen mission view (`wide.c`) and the HD cutscenes (`movies.c`) |
| `src/video/` | the CRT scanline filter, the picture scaler |
| `src/platform/` | the front ends: `win32/`, `macos/`, `posix/` (shared POSIX services), `headless/` (tests) |
| `res/` | icons, the Windows resources, the macOS `Info.plist` |
| `tests/` | the automated tests |

`src/rt/host.h` is the whole boundary between the portable core and a platform.

## Licence

The code of this port is under the MIT licence (`LICENSE`).  *Syndicate*, *Syndicate: American Revolt* and
*Syndicate Plus*, their programs, sound drivers, data and box art belong to their owners; they are not part of
this software.  This project is not affiliated with or endorsed by them.

64bit version by Onur BUYUKCAGLAR, with Anthropic Claude AI assistance.

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="40"></picture></a> <a href="https://recompstore.com/dev/buyukcaglar"><img alt="Verified developer on RecompStore" src="https://recompstore.com/assets/press/verified-dark.svg" height="40"></a> <a href="https://playported.com/ports/2625-syndicate-plus/"><img alt="Listed on PlayPorted" src="https://playported.com/badge.svg" height="40"></a>
