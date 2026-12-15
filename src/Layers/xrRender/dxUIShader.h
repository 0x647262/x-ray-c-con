#ifndef	dxUIShader_included
#define	dxUIShader_included
#pragma once

#include "..\..\Include\xrRender\UIShader.h"

extern xr_unordered_flat_map<xr_string, ref_shader> g_UIShadersCache;

class dxUIShader : public IUIShader
{
	friend class dxUIRender;
	friend class dxDebugRender;
	friend class dxWallMarkArray;
	friend class CRender;
	// API-04 (r5_debug_render.cpp): R5's own IDebugRender implementation is a
	// new class, not dxDebugRender - same access dxDebugRender already has
	// above, extended by name. Unconditional (no #ifdef), so DX9/DX10/DX11
	// compiled output is byte-for-byte unchanged; only a Vulkan-only TU ever
	// names R5DebugRender.
	friend class R5DebugRender;
public:
	virtual ~dxUIShader() { ; }
	virtual void Copy(IUIShader& _in);
    virtual void create(LPCSTR sh, LPCSTR tex = nullptr, bool no_cache = false);
	virtual bool inited() { return hShader; }
    //virtual void destroy();
private:
	ref_shader hShader;
};

#endif	//	dxUIShader_included
