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
// Refused with a status reason, never silently skipped:
//  - compute passes (`cs`): ShaderBus::enable_gpu_lanes is not called, register_pass refuses;
//  - passes that write the scene, albedo, light or heat: R5's scene is rt_scene and its final
//    combine writes the swapchain, so there is no engine target a pass could replace yet.
//
// Stages, and where R5 runs them (r5.cpp):
//  frame     after Target->phase_frame_begin, before the frame's first draw
//  gbuffer   after the rain, before the SSFX SSS passes
//  lighting  after the lights, AO/IL and volumetrics, before the sky and combine
//  scene     after forward draws and volumetrics, before the bloom
//  post      after the distortion, fog and motion blur, before the post-process chain
#pragma once

// Once per frame from CRenderDeviceRenderR5::Begin(), after r5_bus_targets_update: rebuilds
// the per-stage pass lists when the registry moved (compiles the pass shaders) and keeps the
// scene scratch for `s_image` alive while a pass reads it.
void r5_bus_passes_update();

// Drops every pass shader and the scene scratch, so none outlives a reset or the device. The
// next Begin rebuilds them.
void r5_bus_passes_release();

// Runs the enabled passes of one ShaderBus::pass_stage into their targets, then puts the
// render-target binding back as it found it. A stage with no pass costs one empty-vector test.
void r5_bus_phase(u32 stage);
