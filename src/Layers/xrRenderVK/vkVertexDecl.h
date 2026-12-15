// vkVertexDecl.h : the two D3D9 declaration queries R5 reimplements.
//
// Levels store their vertex layout as a D3DVERTEXELEMENT9 array, and the
// loader has to know how long one is and how wide a vertex it describes
// before it can size the buffer. D3DX9 answers both; R5 does not link it, so
// the bodies live in vkResourceManager_Resources.cpp next to the rest of the
// declaration handling.

#pragma once

// element count up to but not including the D3DDECL_END marker
u32 r5_decl_length(const D3DVERTEXELEMENT9* dcl);
// widest element end offset in `stream`, i.e. the vertex stride
u32 r5_decl_vertex_size(const D3DVERTEXELEMENT9* dcl, u32 stream);
