# GAMMA ui_options.script override for the R5 (Vulkan) renderer

NOT installed anywhere. Modpack-side MO2 override; nothing under C:/GAMMA or C:/Anomaly was modified.

## Problem
GAMMA's `ui_options.script` (winner: mod `G.A.M.M.A. UI`, `gamedata/scripts/ui_options.script`)
gates its video options with `for_renderer("renderer_rX", ...)`, which compares the console
`renderer` value to a fixed list of tokens. Most lists end in `"renderer_r4"` and no list knows
`"renderer_r5"`, so on R5 the options below are hidden and `cont_sun_quality()` omits ultra/extreme.

## Renderer strings
- The engine registers the R5 token `"renderer_r5"` (`src/xrEngine/EngineAPI.cpp`, `CreateRendererList`).
- `get_console_cmd(0, "renderer")` returns it via `CCC_r2::Status` (`src/xrEngine/xr_ioc_cmd.cpp`),
  so the script can detect R5 with no engine change.
- The engine already treats R5 as R4-class (`rsR4` set, `r2_advanced_pp`), and the `r2_*`/`r3_*`/
  `r4_enable_tessellation` commands are registered by the shared `xrRender_console.cpp` that R5 builds.

## The patch (2 added lines in `for_renderer`)
```
local curr_rend = get_console_cmd(0, "renderer")
+ if curr_rend == "renderer_r5" then curr_rend = "renderer_r4" end
```
`cont_sun_quality()` and every `precondition= {for_renderer, ...}` entry go through `for_renderer`,
so one remap fixes all of them. `cont_renderer()` and `curr_renderer()` read the raw string and are
untouched (the renderer list still shows `renderer_r5`). Rest of the file is byte-for-byte identical
(CRLF kept, ASCII).

## Options un-hidden (27 options plus 4 line/title separators)
lighting (button), ssample_list, smaa, detail_bump, steep_parallax, enable_tessellation,
grass_shadow, slight_fade, ls_squality, actor_shadow, gloss_factor, sun, sun_quality (+ultra/extreme),
sunshafts_mode, sunshafts_quality, sunshafts_value, sunshafts_min, ssao_mode, ssao,
volumetric_lights, soft_water, soft_particles, dof_enable, mblur_enable, mblur,
dynamic_wet_surfaces, volumetric_smoke.

## Install
The full script is GAMMA's and is not vendored here; `ui_options.script.patch` is the whole change (2 added
lines in `for_renderer`, CRLF context). Copy the winner's `gamedata/scripts/ui_options.script` into a new MO2
mod ordered AFTER `G.A.M.M.A. UI`, run `patch -p1 < ui_options.script.patch` in that mod's folder (or add
the 2 lines by hand), and remove the mod to revert. Re-apply to the new copy after a GAMMA update.
R5 backend support for each un-hidden command (tessellation, MSAA) is a renderer question, not covered here.
