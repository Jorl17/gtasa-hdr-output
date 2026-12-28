# HDR Output

Shows GTA San Andreas in HDR on an HDR screen, together with [SA Proper Shaders](https://www.patreon.com/djjr). Lamps, the sun and other bright things become brighter than a normal screen can show them, and the rest of the picture looks as before.

This is one part of [my custom GTA San Andreas mod set](https://github.com/Jorl17/gtasa-mods), the way in which I play the game.

## What you need

- GTA San Andreas **1.0 US** (`gta_sa.exe`). If you have the Steam or the Rockstar version, downgrade it to 1.0 US first.
- [Mod Loader](https://github.com/thelink2012/modloader) and an [ASI loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader).
- [SA Proper Shaders](https://www.patreon.com/djjr) 12-26 by Junior_Djjr and Jéssica Natália. The upscaler is necessary for the bright highlights.
- Windows 11 with HDR switched on, and an HDR screen.
- [llvm-mingw](https://github.com/mstorsjo/llvm-mingw), to build the add-on. There is no finished file to download yet.

## Install

1. Install everything under "What you need".
2. Download this repository and build the add-on, see [Build and tests](#build-and-tests). You get the file `AppRecipes.HdrOutput.asi`.
3. Close the game. Make a new folder in `modloader`, for example `modloader/HDR Output`, and copy `AppRecipes.HdrOutput.asi` and `AppRecipes.HdrOutput.ini` into it.
4. Start the game. Then open `AppRecipes.HdrOutput.log`, which is in the same folder. A line that starts with `HDR output on` means that the game is shown in HDR. The line `Real HDR: copying Proper Shaders' scene` means that the highlights work too.

To remove the add-on, delete that folder.

I normally install my whole game with [App Recipes](https://github.com/Jorl17/app-recipes), my personal installer. You do not need it here.

## Settings

The settings are in `AppRecipes.HdrOutput.ini`. The keys are Windows virtual-key codes.

- `PeakNits`: the brightness of the brightest highlights. Set it to what your screen can show.
- `PaperWhiteNits`: the brightness of white text and of everything up to white.
- `Mode`: 1 takes the highlights from the scene of [Proper Shaders](https://www.patreon.com/djjr). 0 stretches the finished picture, so everything bright becomes brighter. 2 shows the picture without HDR.
- `ToggleKey`: F9 switches between the three modes while you play.
- `Saturation`: from 0 to 1, moves reds, bright oranges, greens, blues and purples into the wider colours of HDR. F7 (`SaturationKey`) goes through 0, 10, 20, 30 and 50 %.
- `SceneOffset`: which scene belongs to the picture, because the upscaler shows pictures later. A wrong value looks like bright trails behind moving lights. F10 (`AlignKey`) goes through the values, and Shift+F10 goes back. The F10 menu of [SleekConfig](https://github.com/pedrolecio/SleekConfig) uses the same key, so change one of them when you use both.
- `HighlightPower`: only for mode 0. A higher value leaves more of the picture unchanged.
- `Enabled`: 0 turns the add-on off.

With [Settings Menu](https://github.com/Jorl17/gtasa-settings-menu) you can change the mode, the two brightness values and the saturation while you play. [Proper Shaders Filters](https://github.com/Jorl17/gtasa-proper-filters) adds colour filters with "HDR lights" in their name, which make lamps, signs and windows brighter at night.

For tests, you can add a section `[Test]`. `StartNewGame = 1` skips the intro and starts a new game, and `ExitAfterSeconds = 20` writes a report with pictures after 20 seconds and closes the game. `StatusReport = 1` writes the state of the output to the log regularly. It slows the game down, so leave it out while you play.

## How it works

**The problem.** Direct3D 9 cannot show HDR on Windows. [Proper Shaders](https://www.patreon.com/djjr) calculates the scene with 16 bits per colour, so the brightness of lamps and the sun is known, but it is lost when the picture is made for a normal screen.

**Showing the picture.** We take the finished frame from the Direct3D 9 device of the game, share it with Direct3D 11 and show it in the game window with a 16-bit scRGB swap chain. The device of the game is a plain Direct3D 9 device, and `d3d9.dll` lets such a device share textures only when one of its fields has a certain value. We read the place of this field from the code of `d3d9.dll`, test it on a separate device, and set it only while we create our textures. We hook `Present` and `Reset` at the start of their code, because [Proper Shaders](https://www.patreon.com/djjr) calls both directly.

**Highlights.** We copy the 16-bit scene of [Proper Shaders](https://www.patreon.com/djjr) (`HdrSceneTex`). In each frame we work out the curve from scene to picture, as `picture = c * scene^p`, and continue it above white up to `PeakNits`. Up to white, the picture stays as [Proper Shaders](https://www.patreon.com/djjr) made it.

**When something fails,** you see the game through Direct3D 9 as before, and find the reason in the log.

[HDR-for-Proper-Shaders.md](HDR-for-Proper-Shaders.md) explains each step in detail. [PORTING.md](PORTING.md) lists every address and how to find it in another version.

## Build and tests

Put the `bin` folder of [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) in `PATH` and run this in a shell such as [Git Bash](https://git-scm.com/downloads):

    sh build.sh

`build.sh` builds only the add-on.

Both tests need an empty folder and no file of the game. Build them like this:

    i686-w64-mingw32-clang++ -std=c++17 -O1 -static -Wl,--image-base=0x400000,--no-dynamicbase -o test_frames.exe test_frames.cpp -ld3d9 -ld3d11 -ldxgi -lgdi32
    i686-w64-mingw32-clang++ -std=c++17 -O1 -static -o test_mode.exe test_mode.cpp -ld3d9 -ld3d11 -ldxgi -lgdi32

- `test_frames.exe <empty folder>` shows frames with known colours on your graphics card, checks that picture and scene belong together, and measures how long the processor waits.
- `test_mode.exe <empty folder>` checks that the mode is read from the settings and saved by the key.

## Licence

GNU General Public License, version 3, see [LICENSE](LICENSE). GTA San Andreas belongs to Rockstar Games, and the other mods belong to their authors. This project has no connection to them.
