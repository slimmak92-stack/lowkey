# DualPass + HBAO+ AO + SMAA

Standalone .asi for GTA SA 1.0 US. Only three features are left:

1. **Dual pass** - SkyGfx 4.2b's PS2 dual-pass transparency (default objects, peds, vehicles, buildings, grass). `[DualPass]` in the ini.
2. **Ambient occlusion** - native port of NVIDIA HBAO+ 3.1, no ReShade. `[AO]` in the ini. Needs game antialiasing OFF. F9 cycles AO on / AO-only view / off. Log: `dualpass_ssao.log`.
3. **SMAA 1x** - 3 passes after the AO, before the HUD. `[Post]` in the ini. F10 toggles it. Log: `dualpass_post.log`.

## SMAA files (required for SMAA)
Add three files from https://github.com/iryoku/smaa to `src/` before building: `SMAA.hlsl`, `AreaTex.h`, `SearchTex.h` (the last two are in `Textures/`). Without them the mod still builds, but SMAA does nothing.

## Build on GitHub
Upload this folder to a repo (keep `.github/workflows/main.yml`), run the "main" workflow, download the `dualpass` artifact (dualpass.asi + dualpass.ini).

## Sharpen
`sharpen = 1` in `[Post]` adds contrast adaptive sharpening (AMD FidelityFX CAS style) after SMAA, with `sharpness = 0-100`. It needs no extra files and works even with `smaa = 0`. F10 toggles the whole post pass so you can compare.

Don't run this together with skygfx.dll - they patch the same spots.

## FPS stabilizer (`minFps`)
When FPS stays under `minFps`, AO steps down to quality 0 (fast HBAO) and then switches off; it returns when there is headroom. With quality 0 there is nothing cheaper, so it goes straight to off. Default is 50 - set it about 10 below your normal FPS, or 0 to disable.

## In-game menu (Dear ImGui)
Press **Insert** (`[Menu] toggleKey`) in game: sliders for every AO / post / dual-pass setting, applied live. **Save to ini** writes them back (a `dualpass.ini.bak` copy of the original is made once). While the menu is open the game is paused (`pauseGame = 1`) so the mouse does not turn the camera. Log: `dualpass_menu.log`.

Add these files from https://github.com/ocornut/imgui to `src/imgui/` before building (flat, no sub-folders):
`imgui.cpp imgui.h imgui_draw.cpp imgui_tables.cpp imgui_widgets.cpp imgui_internal.h imconfig.h imstb_rectpack.h imstb_textedit.h imstb_truetype.h`
and from its `backends/` folder: `imgui_impl_dx9.cpp imgui_impl_dx9.h imgui_impl_win32.cpp imgui_impl_win32.h`.
Without them the mod still builds, there is just no menu.

AO floor, fade band and the upsample depth tolerance are now runtime values (`aoFloor`, `fadeBand`, `compDepth` in `[AO]`) instead of shader macros.

