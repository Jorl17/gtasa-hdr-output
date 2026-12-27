# Real HDR output for SA Proper Shaders

This note explains an add-on that shows GTA San Andreas with [SA Proper Shaders](https://www.patreon.com/djjr) 12-26 on an HDR screen, with highlights
taken from [Proper Shaders](https://www.patreon.com/djjr)' own 16-bit scene. It is written for the author of [Proper Shaders](https://www.patreon.com/djjr): it says how each part
works, where it touches [Proper Shaders](https://www.patreon.com/djjr), what we learned along the way, and what [Proper Shaders](https://www.patreon.com/djjr) could offer so that no
add-on needs these hooks. The source is in `hdr.cpp` next to this file.

## What the add-on does

- It takes the finished frame of the game, below [Proper Shaders](https://www.patreon.com/djjr), and shows it in a 16-bit float swap chain in scRGB
  (linear light, Rec. 709 primaries, 1.0 = 80 nits) through Direct3D 11. Direct3D 9 itself cannot show HDR on Windows.
- Up to white, the picture stays exactly as [Proper Shaders](https://www.patreon.com/djjr) made it, with SimulateHDR, the colour filters, the upscaler
  and the HUD. Only what is really brighter than SDR can show rises above paper white, up to a set peak.
- The brightness above white comes from [Proper Shaders](https://www.patreon.com/djjr)' 16-bit scene (`HdrSceneTex`), before SimulateHDR tone maps it.
- F9 switches between this, a simple "stretched" mode (inverse tone mapping of the SDR picture, as RTX HDR does) and
  off. F10 changes which scene goes with which picture (see "Frame alignment").

## 1. Showing the frame in HDR

We hook `Present` of the real Direct3D 9 device. In place of Direct3D 9's Present, we copy the back buffer with
`StretchRect` into a texture shared with Direct3D 11, wait for the copy with an event query, and draw it into the
scRGB swap chain on the game window.

Two details matter here:

- We hook `Present` and `Reset` at the start of their code (through the hot-patch prologue `mov edi, edi; push ebp;
  mov ebp, esp`), not in the vtable. [Proper Shaders](https://www.patreon.com/djjr) keeps the functions it read from the vtable and calls them directly
  while a game runs, so a vtable hook saw the menu frames and none of the game frames.
- While [Proper Shaders](https://www.patreon.com/djjr)' upscaler bridge runs, its Direct3D 9Ex devices also exist. We take frames from whichever device
  presents to the game window, with one shared texture per device.

Once a flip-model swap chain has been on a window, Direct3D 9's own frames no longer reach the screen in that window.
So the "off" state keeps our swap chain and shows the SDR picture unchanged, instead of handing the window back.

## 2. Sharing a texture from the game's plain Direct3D 9 device

The game's device is a plain Direct3D 9 device, and `d3d9.dll` lets only Direct3D 9Ex devices create or open shared
textures. In `d3d9.dll`, `CreateTexture` (vtable slot 23) calls a helper that checks a field of the device object before
it accepts a shared handle. In `d3d9.dll` 10.0.26100.9818 the helper begins its check with
`cmp dword [esi + 0x2B38], 4`, where `esi` is the device.

We read the offset and the value from those instructions at run time: the first relative `call` in `CreateTexture`
leads to the helper, and in the helper the bytes `83 BE <offset> <value>` give both. We then confirm on a throwaway plain
device that setting the field turns sharing on and that putting the old value back turns it off. On the game's device
we set the field only around our own `CreateTexture` calls and put it back right after.

[Proper Shaders](https://www.patreon.com/djjr)' upscaler bridge does something similar ("Ex field ... proven on throwaway devices"). It turns sharing on
only for its own calls, so a second add-on cannot rely on it being on.

## 3. Getting the 16-bit scene from Proper Shaders

We need the scene before SimulateHDR's tone mapping, and the moment when it is complete. [Proper Shaders](https://www.patreon.com/djjr) 12-26 offers
neither through its API, so we hook two places in `ProperShaders.asi` 12-26 (image base `0x10000000`):

| Address | What it is | What we do |
|---|---|---|
| `0x100FEA80` | The function that binds a texture to an effect parameter by name (thiscall: effect, name, texture; `ret 8`) | When the name is `HdrSceneTex`, we remember the texture (A16B16G16R16F, the size of the screen). |
| `0x100B2714` | In SimulateHDR, the start of the Composite pass, at `push [ebp-0x94]` before its `SetRenderTarget` | In test runs we mark the pass here. The copy of the scene can be made here too. |

We check the bytes at both places before we hook them, and with any other version the add-on leaves [Proper Shaders](https://www.patreon.com/djjr)
alone and falls back to the stretched mode.

The scene is copied with `StretchRect` into a second shared texture (A16B16G16R16F) when the frame is shown, and kept in
a ring of the last seven scenes on the Direct3D 11 side (see "Frame alignment").

## 4. From the scene to HDR highlights

A single ratio between the picture and the scene did not work. With Gamma 1.4, the colour table and the bloom, [Proper
Shaders](https://www.patreon.com/djjr)' curve makes bright areas brighter per unit of scene than the midtones: in one test frame the picture was 0.35
times the scene in the midtones and 1.6 times the scene just below white. So we fit the curve itself.

Each frame, a pass at 256 x 128 writes, for every sample, the log brightness of the picture and of the scene in two
groups: midtones (picture between 0.02 and 0.35 in linear light) and bright areas below white (0.6 to 0.95). The mip
chain of those targets reduces them to averages. From the two pairs of averages we fit

    picture = c * scene^p

(in the test frames, p was about 2.4), and continue that curve past white. For a bright pixel, the extra brightness
is `wanted / picture - 1`, where `wanted` is the fitted curve at the pixel's scene brightness. It approaches the peak
along a soft shoulder, `room * extra / (extra + room)`, so bright areas keep their detail instead of turning flat at
the peak. The extra applies from 60 % of white upwards, rising smoothly to 95 %, and scales the pixel's colour as it is,
so hues stay as [Proper Shaders](https://www.patreon.com/djjr) made them.

One pitfall cost us time: the sampler for the 1 x 1 averages needs `MaxLOD` above 0. With a zero-initialised sampler
desc, `MaxLOD` is 0 and every read lands on mip 0.

## 5. Frame alignment with the upscaler

With [Proper Shaders](https://www.patreon.com/djjr)' upscaler on (DLAA, [DLSS](https://www.nvidia.com/en-us/geforce/technologies/dlss/) or FSR), the picture shown is behind the scene. With the scene of the same
frame, highlights trailed behind moving lights: a car's headlight glow stayed where the light had been. With the
upscaler off, the trail was gone. The player found by eye that the scene two frames older matches the picture shown,
so that is the default (`SceneOffset = 2`), and F10 changes it while playing. If the bridge's delay depends on load,
a fixed value will not always fit; then the add-on would need to find the matching scene itself, or [Proper Shaders](https://www.patreon.com/djjr)
would need to say which frame a picture belongs to.

## 6. What it costs

- About 66 MB of video memory for each stored 4K scene, seven of them, plus the shared textures.
- Each frame: one copy of the back buffer, one copy of the scene, a 256 x 128 measuring pass with its mip chain, and one
  full-screen draw.
- Each frame, the CPU waits for the Direct3D 9 copies to finish before Direct3D 11 reads them.

## What Proper Shaders could offer

All of this would be simpler and safer inside [Proper Shaders](https://www.patreon.com/djjr), which already has the 16-bit scene and a DX12 process:

1. **An HDR output mode.** [Proper Shaders](https://www.patreon.com/djjr) could tone map the scene into scRGB or PQ itself, with a paper white and a
   peak brightness, and present through its DX12 server or a DXGI swap chain. That removes the inverse fitting above.
2. **Or, in the API:** a function that returns the HDR scene texture and its frame number, a callback when SimulateHDR
   starts (before tone mapping) and ends, and, for the upscaler, which scene frame a presented picture belongs to.
3. **A shared handle** for the HDR scene texture, so another process or device can read it without the `d3d9.dll`
   field.

## For the native Direct3D 12 version

In a renderer that presents through its own DXGI swap chain, most of this note is not needed: the swap chain can be
created as R16G16B16A16_FLOAT with `DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709` (scRGB) or R10G10B10A2 with
`DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020` (HDR10), and the tone mapper can map the scene to nits directly. What we
learned that still applies there:

- **Paper white and peak as settings.** Up to paper white the picture should match the SDR look; only highlights above
  it should use the extra range. A paper white around 200 nits and a peak of the screen's maximum worked well here.
- **A soft shoulder towards the peak.** Bright areas clipped flat at the peak looked worse than a gradual approach.
- **Highlights relative to the SDR curve.** The SDR curve with Gamma 1.4 and the colour table spreads highlights, so
  an HDR curve that only continues it past white keeps the familiar look.
- **The HUD at paper white,** drawn after tone mapping, so white text does not shine.
- **Frame pacing with the upscaler:** any HDR data must come from the same frame as the picture that is presented.

## Files

- `hdr.cpp`: the add-on.
- `AppRecipes.HdrOutput.ini`: its settings, each explained.
- Build with [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (32-bit):

      i686-w64-mingw32-clang++ -std=c++17 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -shared -s -static hdr.cpp -o AppRecipes.HdrOutput.asi -ld3d9 -ld3d11 -ldxgi

- A test mode (`[Test] StartNewGame = 1`, `ExitAfterSeconds = N`) skips the intro videos and cutscenes, starts a new
  game, and after N seconds saves pictures of one frame drawn in both modes, then closes the game.
