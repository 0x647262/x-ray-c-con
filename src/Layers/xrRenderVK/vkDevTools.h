// vkDevTools.h : bring-up and bisect console variables.
//
// Each one is a live console variable only when R5_DEV_TOOLS is defined. A
// build without it sees a constant at the shipping value, so call sites need no
// #ifdef and the compiler drops the disabled branches. The definitions and the
// console registrations sit under the same define (xrRender_console.cpp, r5.cpp,
// r5_bus_mask.cpp).

#pragma once

#ifdef R5_DEV_TOOLS
#define R5_DEV_VAR(name, shipping) extern int name
#else
#define R5_DEV_VAR(name, shipping) constexpr int name = shipping
#endif

R5_DEV_VAR(r__vkdebug_gbuffer, 0);        // buffer visualiser mode, 0 = the lit scene
R5_DEV_VAR(r__vkdebug_elision, 1);        // 0 = record every draw fully (no per-command-buffer state memo)
R5_DEV_VAR(r__vkdebug_smap, 1);           // 0 = skip the sun shadow pass
R5_DEV_VAR(r__vkdebug_rainpasses, 3);     // 0 = rain passes off, 1 = E1, 2 = E1+E2, 3 = all
R5_DEV_VAR(r__vkdebug_ssfx_mask, 0);      // bit SKIPS a stage: 1 ssr, 2 il, 4 blur, 8 dof, 16 sss_ext, 32 gasmask
R5_DEV_VAR(r__vk_sunshafts_debug, 0);     // 1 = show the blurred sun-shaft texture opaque
R5_DEV_VAR(r__vk_pressure_skip, 1);       // 0 = bypass the load-time mip degradation gate
R5_DEV_VAR(r__vk_mt_smap_cull, 1);        // 0 = run the shadow static culls serially on the render thread
R5_DEV_VAR(r__vk_point_face_cull, 1);     // 0 = render every face of a shadowed point light
R5_DEV_VAR(r__vk_shadow_mdi, 1);          // 0 = per-draw static shadow replay instead of grouped
R5_DEV_VAR(r__vk_shadow_mdi_indirect, 1); // 0 = grouped replay uses the direct-draw loop only
R5_DEV_VAR(r__vk_smap_dyn_apply, 1);      // 0 = full apply_object + apply_lmaterial for dynamic shadow casters
R5_DEV_VAR(r__vk_bus_mask_dev, 0);        // shader bus mask override, see r5_bus_mask.h
R5_DEV_VAR(r__vk_bus_mask_dbg, 0);        // shader bus mask debug draw, see r5_bus_mask.h

#undef R5_DEV_VAR
