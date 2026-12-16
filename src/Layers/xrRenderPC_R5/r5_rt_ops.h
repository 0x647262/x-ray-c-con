// Render-target transfer helpers shared by the SSFX modules and the shader bus on R5.
// They carry no dependency on Shader Bus state, so core modules can use them directly.
#pragma once

class CRT;

// Ends the open rendering scope and marks the staged render targets changed, so a transfer
// (copy, clear, mip generation) can be recorded on FrameLoopVK.current().cmd. FALSE when no
// frame is being recorded, then nothing was touched. The caller restores its bindings afterwards.
BOOL r5_rt_close_scope();

// Regenerates the mip chain of a mip-chained target after a write to level 0.
// Closes the scope like r5_rt_close_scope; a no-op for a single-level target.
void r5_rt_mips(CRT* rt);
