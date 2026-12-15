// r5_resmgr_stubs.cpp : definitions R5 must supply itself, because the files
// that provide them for the other renderers are not part of the R5 project.
//
// CBackend debug-draw geometry: the shared implementation's D3D11 arm reaches
// for HW.pBaseRT and RImplementation, neither of which exists for R5. Empty
// bodies are the contract here - debug draw simply does not exist on this
// renderer, exactly as it does not on D3D9.

#include "stdafx.h"
#include "../xrRender/ResourceManager.h"

void CBackend::InitDebugDraw()
{
}

void CBackend::DestroyDebugDraw()
{
}

// Permanent parity shim, not a placeholder: the shared console layer externs
// this symbol to register "r2_sun_far", so R5 must define it even though R5
// builds its own sun transform and never reads the value. Nothing reads it on
// any renderer generation - its only consumer derives zMin/zMax and feeds them
// to `u_DBT_enable`, which is commented out tree-wide. R5's console command
// still accepts writes so saved configs and replays round-trip identically to
// R4; it logs once instead of pretending to have an effect no renderer path
// has.
float OLES_SUN_LIMIT_27_01_07 = 100.f;
