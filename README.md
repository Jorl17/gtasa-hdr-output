# HDR Output

Real HDR for GTA San Andreas.

An add-on for GTA San Andreas. It is part of [my custom GTA San Andreas mod set](https://github.com/Jorl17/gtasa-mods), the way in which I play the game. That repository lists all the parts.

## What you need

- GTA San Andreas **1.0 US** (`gta_sa.exe`). Other versions have other addresses, and Steam and Rockstar copies must be downgraded first.
- [Mod Loader](https://github.com/thelink2012/modloader) and an [ASI loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader).
- [SA Proper Shaders](https://www.patreon.com/djjr) 12-26 by Junior_Djjr and Jéssica Natália. The highlights need its upscaler.
- Windows 11 with HDR switched on, and an HDR screen.

## Install

1. Install everything under "What you need".
2. Build the add-on, see "Build". There are no ready builds here yet.
3. Close the game and put the `.asi` file and the `.ini` file into a new folder in `modloader`, for example `modloader/HDR Output/`.
4. Start the game. The `.log` file next to the add-on says whether it works. To remove the add-on, delete the files again.

I install my own setup with [App Recipes](https://github.com/Jorl17/app-recipes), my personal tool that puts a whole modded game together from a recipe. You do not need it for this add-on.

## Details

HDR output for GTA San Andreas with SA Proper Shaders. Direct3D 9 cannot show HDR on Windows, so we take the finished
frame from the game's Direct3D 9Ex device (below Proper Shaders), share it with Direct3D 11 and show it in a 16-bit
float scRGB swap chain on the game window.

Highlights (Mode = 1): at the start of SA Proper Shaders' SimulateHDR Composite pass we copy its 16-bit scene
(HdrSceneTex) into a texture shared with Direct3D 11. Each frame we fit Proper Shaders' curve from scene to picture as
picture = c * scene^p, from the midtones and the bright areas below white, and continue it past white: a highlight shows
as bright as that curve says, up to PeakNits. Up to white the picture stays as Proper Shaders made it. Mode = 0 instead
stretches the finished SDR picture.

HDR lights: with an "HDR lights" colour filter style from AppRecipes.ProperShadersFilters.asi, we also raise everything
that is several times brighter than the midtones of the scene, at night only. With every other style the output does
not change.

The game's device is a plain Direct3D 9 device. d3d9.dll lets it share textures only when a field of the device object
holds a set value; we read the field from d3d9.dll's CreateTexture code, confirm it on a throwaway device and set it
only around our own CreateTexture. Present and Reset are hooked in their code, because Proper Shaders calls the
functions it read from the vtable directly.

Test mode ([Test] StartNewGame = 1, ExitAfterSeconds = N): skips the intro videos and cutscenes, starts a new game,
and after N seconds writes a report and pictures of the same frame drawn both ways, then closes the game.

Settings: AppRecipes.HdrOutput.ini next to the ASI. With Enabled = 0, or when a step fails, the game shows its
frames through Direct3D 9 as before, and AppRecipes.HdrOutput.log says why.

Build with llvm-mingw:

    i686-w64-mingw32-clang++ -std=c++17 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -shared -s -static hdr.cpp -o AppRecipes.HdrOutput.asi -ld3d9 -ld3d11 -ldxgi

With `[Test] StatusReport = 1` in the ini, we log the state of the output at frames 1 and 60 and then every 1200 frames. The game waits for the graphics card each time, so leave it at 0 for normal play.

## Settings

`AppRecipes.HdrOutput.ini` has the settings, each with an explanation.

Tests: `test_frames.cpp`, `test_mode.cpp`. The comment at the top of each one says how to run it.

## Licence

GNU General Public License, version 3, see [LICENSE](LICENSE). GTA San Andreas belongs to Rockstar Games, and the other mods to their authors. This project has no connection to them.
