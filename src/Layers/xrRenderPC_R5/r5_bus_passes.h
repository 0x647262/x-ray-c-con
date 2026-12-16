// Shader bus pixel passes on R5 (ShaderBus::register_pass with `ps`): full-screen passes a
// script runs at one of five points of the frame into its own targets. Counterpart of
// dev-mt's rendertarget_phase_bus.cpp (CBlender_bus_pass, bus_passes_update,
// CRenderTarget::phase_bus), cut to what R5 can run today.
//
// Supported: pixel passes that write the owner's bus targets (up to 4 outputs, blend
// none/add/alpha, rect, runs, pingpong, svp, pass_time), inputs by texture name,
// `Texture2D bus_<id>` / `bus_<id>_prev` reads, mip chains on outputs, and `s_image` (the
// scene before the pass) at the `scene` and `post` stages.
//
// Also supported: single-output engine-target writers, each only at the stage the registry
// takes it at (shader_bus.cpp bus_pass_refusal):
//   "albedo" at gbuffer   -> rt_Color, alpha (the gloss) kept
//   "light"  at lighting  -> rt_Accumulator, blend add or alpha, alpha (the specular) kept on alpha
//   "heat"   at scene     -> rt_Heat
//   "scene"  at scene     -> rt_scene (the combined scene before the bloom)
//   "scene"  at post      -> rt_pp (the image the actor post-process presents)
// A writer cannot repeat (pingpong) and cannot take the target it writes as an input
// (`$user$albedo`, `$user$accum`, `$user$heat`, `$user$generic0`, `$user$pp`); `s_image` is the
// copy of the scene before the pass and is fine.
//
// Refused with a status reason, never silently skipped:
//  - compute passes (`cs`): ShaderBus::enable_gpu_lanes is not called, register_pass refuses.
//
// Stages, and where R5 runs them (r5.cpp):
//  frame     after Target->phase_frame_begin, before the frame's first draw
//  gbuffer   after the rain, before the SSFX SSS passes
//  lighting  after the volumetric blur, before the SSAO/AO/IL passes and the combine
//  scene     after forward draws and volumetrics, before the bloom
//  post      after the final combine and the lens flares, before the actor post-process
//            (R4's slot). The image is rt_pp: a frame with a post pass that reads s_image or
//            writes "scene" routes the final combine through rt_pp (CRenderTarget::pp_begin).
#pragma once

// Once per frame from CRenderDeviceRenderR5::Begin(), after r5_bus_targets_update: rebuilds
// the per-stage pass lists when the registry moved (compiles the pass shaders) and keeps the
// scene scratch for `s_image` alive while a pass reads it.
void r5_bus_passes_update();

// Drops every pass shader and the scene scratch, so none outlives a reset or the device. The
// next Begin rebuilds them.
void r5_bus_passes_release();

// True when an enabled post-stage pass needs the post image (reads s_image or writes "scene"),
// so the final combine must write rt_pp this frame. Valid after r5_bus_passes_update.
bool r5_bus_post_needs_image();

// Runs the enabled passes of one ShaderBus::pass_stage into their targets, then puts the
// render-target binding back as it found it. A stage with no pass costs one empty-vector test.
void r5_bus_phase(u32 stage);
