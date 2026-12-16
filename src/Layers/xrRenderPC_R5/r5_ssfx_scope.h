// SSS24 / 3DSS scope inputs on R5: the `$user$scene_final`, `$user$upscaled_pos` and
// `$user$upscaled_heat` targets the 3DSS reticle shaders sample (models_scope_reticle*.s:
// s_prev_frame, s_position, s_heat), and the temporal upscaled_pos history pair.
//
// Every function is a cheap no-op when the module is gated off (not ssfx_core, or the 3DSS
// scope shaders are not installed): nothing is created, no VRAM, no per-frame work.
#pragma once

// From CRenderTarget::Create (outside BeginFrame: no clears are recorded here, see prime()).
// scene_fmt is rt_scene's format so the scene copy matches it. False when gated off or a
// target failed to create (everything stays a no-op then).
bool r5_ssfx_scope_create(u32 w, u32 h, D3DFORMAT scene_fmt);

// From CRenderTarget::Destroy, after the textures that bind these targets are released.
void r5_ssfx_scope_destroy();

// Once per frame from CRenderTarget::phase_frame_begin() after BeginFrame, before any draw:
// zero-fills the targets the first time (and again after create/destroy) so no shader ever
// samples them in UNDEFINED layout. Cheap when already primed or gated off.
void r5_ssfx_scope_prime();

// Only while a 3DSS reticle is queued, before the reticle draw (between steps 2 and 3 of
// phase_3DSSReticle): refreshes scene_final (copy of rt_scene), upscaled_pos and
// upscaled_heat (copies of rt_Position / rt_Heat, or the temporal blend of them with last
// frame's when the install ships ssfx_upscale_pos and its pack shader). Closes the open
// render scope and invalidates the staged RT bindings, so the caller must set its render
// targets afterwards.
void r5_ssfx_scope_prepare();
