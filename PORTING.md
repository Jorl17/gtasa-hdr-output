# Porting the HDR output to another version

The add-on depends on three things that can change: `d3d9.dll`, `ProperShaders.asi` and `gta_sa.exe`. This file lists
every place in `hdr.cpp` that is tied to one of them, how to find it again in a new version, and how to check it. When
a check fails, the add-on says so in `AppRecipes.HdrOutput.log` and falls back to the stretched mode or to the plain
picture, so a new version never crashes because of a wrong address.

## Tools

- `llvm-objdump` from [llvm-mingw](https://github.com/mstorsjo/llvm-mingw), for disassembly: `llvm-objdump -d --start-address=0x... --stop-address=0x... file`.
- Ghidra headless with the scripts in `tools/ghidra`. `DumpHdr.java` decompiles every function of `ProperShaders.asi`
  that uses the SimulateHDR strings, the HDR post chain strings and `Direct3DCreate9Ex`. Run it with
  `analyzeHeadless <project dir> <name> -import ProperShaders.asi -scriptPath tools/ghidra -postScript DumpHdr.java -deleteProject`.
- The test mode of the add-on (`[Test] StartNewGame = 1`, `ExitAfterSeconds = 20`), which logs every texture name
  [Proper Shaders](https://www.patreon.com/djjr) binds, with its size and format, and saves pictures of one frame in both modes.

`ProperShaders.asi` loads at a different base each time; all addresses below are for its image base `0x10000000`, and
the add-on works with offsets from the base (RVA).

## 1. d3d9.dll: texture sharing for the game's plain device (nothing to port)

The add-on finds this by itself at run time: the first relative `call` in `CreateTexture` (vtable slot 23) leads to a
helper, and in the helper the instruction `83 BE <offset> <value>` (`cmp dword [esi + offset], value`) gives the device
field and the value that allow a shared handle. It then confirms on a throwaway plain device that setting the field
turns sharing on and putting it back turns it off. In `d3d9.dll` 10.0.26100.9818 the field is `[device + 0x2B38]` and
the value 4. If a Windows update changes the helper so that the pattern is not found, the log says "Could not find how
d3d9.dll turns texture sharing on for plain devices"; then disassemble the helper and look for the check that returns
`D3DERR_INVALIDCALL` (`0x8876086C`) when the shared handle argument is not null.

`Present` and `Reset` are hooked in their code through the hot-patch prologue `8B FF 55 8B EC`; Windows' own DLLs keep
it.

## 2. ProperShaders.asi: the function that binds a texture by name (needed)

`kSetTextureRva = 0xFEA80`, first bytes `kSetTextureCode = 55 8B EC 53 56 57`.

This is a `thiscall` function (effect in ECX; name and texture on the stack; `ret 8`) that [Proper Shaders](https://www.patreon.com/djjr) calls for
every texture parameter of its effects. The add-on watches it for the name `HdrSceneTex` and keeps that texture.

To find it in a new version:

1. Find the address of a texture parameter name used by SimulateHDR, for example `BloomTex` or `HdrSceneTex`, in the
   file (search the bytes, then turn the file offset into an address with the section table).
2. Search the disassembly for `pushl $<that address>`. The next `calll` is the function.
3. Check that it ends with `retl $0x8` and starts with six bytes of whole instructions without relative addresses
   (`push ebp; mov ebp, esp; push ebx; push esi; push edi` here). Put its RVA and those bytes into `hdr.cpp`.

If the scene texture got another name, the test mode shows it: in the log, look for a texture of the screen's size in
format 113 (`A16B16G16R16F`) that is bound before the Composite pass, and put its name into `set_texture_hook`.

## 3. ProperShaders.asi: the start of the Composite pass (test runs only)

`kCompositeRva = 0xB2714`, bytes `kCompositeCode = FF B5 6C FF FF FF` (`push [ebp-0x94]`).

With `SceneCopyAtPresent = 1`, the default, the scene is copied when the frame is shown, and this place is only used
by the test mode to mark which textures the Composite pass binds. To find it:

1. Find the address of the string `SimulateHDR.Composite`. It is passed in ECX to a function that returns an ID, which
   is stored in a global (`movl %eax, <global>`).
2. Find where that global is read (`movl <global>, %esi`). Right after it begins the Composite pass: an optional call
   to the profiler, then `push [ebp-...]` with the output target and a call through `+0x94` of the device vtable
   (`SetRenderTarget`). Hook that `push`.

## 4. gta_sa.exe 1.0 US (only for the test mode and the help box)

| Use | Address | Checked bytes |
|---|---|---|
| `CHud::SetHelpMessage`, for the F9 and F10 messages | `0x588BE0` | `A0 C0 AE BA 00 84 C0` |
| `gGameState` | `0xC8D4C0` | read only; 9 is playing |
| `FrontEndMenuManager`, `m_bMenuActive` at `+0x5C` | `0xBA6748` | |
| `CGame::bMissionPackGame` | `0xB72910` | |
| `CMenuManager::DoSettingsBeforeStartingAGame` | `0x573330` | first 16 bytes in `kDoSettingsStart` |
| `CCutsceneMgr::ms_running` | `0xB5F851` | |
| `CCutsceneMgr::SkipCutscene` | `0x5B1700` | first 14 bytes in `kSkipCutsceneStart` |

These come from the reverse-engineered source of the game (gta-reversed, `RH_ScopedInstall` lines and `StaticRef`
addresses) and plugin-sdk's offset checks. They are the same for every copy of the 1.0 US executable.

## 5. After porting

1. Build, and start the game with the test mode of the ini file (`[Test] StartNewGame = 1` and `ExitAfterSeconds = 20`): the log must show "Real HDR: copying [Proper Shaders](https://www.patreon.com/djjr)' scene"
   and a report with a curve exponent between about 1 and 4, and the saved pictures of both modes must differ.
2. With the upscaler on, check `SceneOffset` by eye with F10 while moving the camera past a bright light: a wrong
   value shows highlights trailing behind the light. It was 2 with [Proper Shaders](https://www.patreon.com/djjr) 12-26.
