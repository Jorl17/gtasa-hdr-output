# AppRecipes.HdrOutput.asi

HDR output for GTA San Andreas with SA Proper Shaders. Direct3D 9 cannot show HDR on Windows, so we take the finished
frame from the game's Direct3D 9Ex device (below Proper Shaders), share it with Direct3D 11 and show it in a 16-bit
float scRGB swap chain on the game window.

Stage 1 (now): the frame is SDR and the shader expands it: midtones at PaperWhiteNits, highlights up to PeakNits.
Stage 2 (planned): Proper Shaders' 16-bit scene before its SimulateHDR tone mapping, mapped to the screen's real
brightness, with the HUD drawn separately at paper white.

Settings: AppRecipes.HdrOutput.ini next to the ASI. With Enabled = 0, or when a step fails, the game shows its
frames through Direct3D 9 as before, and AppRecipes.HdrOutput.log says why.

Build with llvm-mingw:

    i686-w64-mingw32-clang++ -std=c++17 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -shared -s -static hdr.cpp -o AppRecipes.HdrOutput.asi -ld3d9 -ld3d11 -ldxgi
