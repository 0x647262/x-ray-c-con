// dx10HW.cpp: implementation of the DX10 specialisation of CHW.
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#pragma hdrstop

#pragma warning(disable:4995)
#include <d3dx9.h>
#ifdef USE_DX11
# include <d3d11_4.h>
# include <dxgi1_5.h>
#endif
#pragma warning(default:4995)
#include <dxgi1_4.h>	//	-dxdebug memory telemetry: IDXGIAdapter3::QueryVideoMemoryInfo.
						//	dxgi1_5.h above already pulls this in under USE_DX11; USE_DX10 needs it explicitly.
#include "../xrRender/HW.h"
#include "../xrRender/RenderDebug.h"
#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/renderdoc_integration.h"
#include "../../Include/xrAPI/xrAPI.h"
#include "../xrRender/xrRender_console.h"

#include "StateManager\dx10SamplerStateCache.h"
#include "StateManager\dx10StateCache.h"

#ifndef _EDITOR
void fill_vid_mode_list(CHW* _hw);
void free_vid_mode_list();

void fill_render_mode_list();
void free_render_mode_list();
#else
void	fill_vid_mode_list			(CHW* _hw)	{}
void	free_vid_mode_list			()			{}
void	fill_render_mode_list		()			{}
void	free_render_mode_list		()			{}
#endif

CHW HW;


//	-dxdebug memory telemetry (dx10SH_Texture.cpp's throttled tick calls this
//	via the forward declaration below - same convention vkResidency.cpp uses
//	for cross-file free functions). File-scope, not a CHW member: HW.h is
//	shared with every DX-era renderer generation, and a new member there
//	changes sizeof(CHW) for all of them. QueryInterface climbs
//	IDXGIAdapter -> ... -> IDXGIAdapter3 identically whether m_pAdapter is
//	declared IDXGIAdapter* (USE_DX10) or IDXGIAdapter1* (USE_DX11) - it lives
//	on IUnknown, so no generation branch is needed here. Released in
//	DestroyD3D alongside m_pAdapter so a device reset re-acquires against the
//	fresh adapter instead of querying a stale one.
static IDXGIAdapter3* s_dxdebug_adapter3 = nullptr;

//	Returns false - caller reports "n/a", never a fabricated zero - when the
//	adapter does not expose IDXGIAdapter3 (pre-Windows-10 driver model) or
//	the query itself fails. Only ever called from the ~1 Hz throttled tick,
//	never per-draw, so re-attempting QueryInterface on a prior failure costs
//	nothing measurable.
//
//	POPULATION, for whoever next compares this number against VK's "VK
//	memory: device-local" (vkDraw.cpp/vkHW.cpp): usage_bytes here is
//	DXGI_QUERY_VIDEO_MEMORY_INFO::CurrentUsage for
//	DXGI_MEMORY_SEGMENT_GROUP_LOCAL/_NON_LOCAL. Microsoft's own field text
//	is only "the application's current video memory usage" - it does NOT
//	say whether that counts every allocation the app has ever made
//	(sticky, like a Vulkan vkAllocateMemory commitment) or only what is
//	presently placed in that segment (a residency snapshot the OS is free
//	to move). The adjoining Budget/CurrentReservation remarks describe a
//	fair-share OS TRIM policy across processes ("the application may incur
//	stuttering... due to background activity by the OS", "applications
//	should attempt to ensure their usage can be trimmed") - evidence that
//	CurrentUsage CAN move independent of this process's own alloc/free
//	calls, which VK's app-driven explicit-allocation model has no
//	counterpart for. That is NOT the same as a documented guarantee that
//	CurrentUsage measures physical residency - Microsoft never says that
//	in so many words. Do not upgrade "can be trimmed by the OS" to
//	"measures residency": treat DX's device-local figure and VK's as
//	NOT SHOWN comparable - different APIs, different (and only partially
//	documented) accounting contracts - never summed or ratio'd against
//	each other without that caveat attached.
bool dx10_dxdebug_query_video_memory(DXGI_MEMORY_SEGMENT_GROUP group, u64& usage_bytes, u64& budget_bytes)
{
    if (!s_dxdebug_adapter3)
    {
        if (!HW.m_pAdapter || FAILED(HW.m_pAdapter->QueryInterface(IID_PPV_ARGS(&s_dxdebug_adapter3))))
        {
            s_dxdebug_adapter3 = nullptr;
            return false;
        }
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(s_dxdebug_adapter3->QueryVideoMemoryInfo(0, group, &info)))
        return false;

    usage_bytes = info.CurrentUsage;
    budget_bytes = info.Budget;
    return true;
}
//	DX10: Don't neeed this?
/*
#ifdef DEBUG
IDirect3DStateBlock9*	dwDebugSB = 0;
#endif
*/

CHW::CHW() :
    //	hD3D(NULL),
	//pD3D(NULL),
	m_pAdapter(0),
	m_pOutput(nullptr),
	pDevice(NULL),
#if defined(USE_DX11)
	m_move_window(true),
	pAnnotation(nullptr)
#else
    m_move_window(true)
#endif
//pBaseRT(NULL),
//pBaseZB(NULL)
{
    Device.seqAppActivate.Add(this);
    Device.seqAppDeactivate.Add(this);
}

CHW::~CHW()
{
    Device.seqAppActivate.Remove(this);
    Device.seqAppDeactivate.Remove(this);
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

void CHW::AcquireDefaultOutput()
{
    VERIFY(m_pAdapter);
    R_CHK(m_pAdapter->EnumOutputs(0, &m_pOutput));
}

IDXGIOutput* CHW::FindOutputOnCurrentAdapter(HMONITOR hMon)
{
    if (!m_pAdapter || !hMon)
        return nullptr;

    UINT oi = 0;
    IDXGIOutput* pOut = nullptr;
    while (m_pAdapter->EnumOutputs(oi, &pOut) != DXGI_ERROR_NOT_FOUND)
    {
        DXGI_OUTPUT_DESC desc;
        if (SUCCEEDED(pOut->GetDesc(&desc)) && desc.Monitor == hMon)
        {
            return pOut;
        }
        _RELEASE(pOut);
        ++oi;
    }
    return nullptr;
}

#if defined(USE_DX11)
void CHW::SelectAdapterAndOutput(HMONITOR hTargetMonitor)
{
    m_pAdapter = nullptr;
    m_pOutput  = nullptr;

    // Iterate adapters x outputs; pick the pair whose output owns hTargetMonitor.
    for (UINT ai = 0;; ++ai)
    {
        IDXGIAdapter1* adapter = nullptr;
        if (m_pFactory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND)
            break;

        for (UINT oi = 0;; ++oi)
        {
            IDXGIOutput* output = nullptr;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND)
                break;

            DXGI_OUTPUT_DESC desc;
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == hTargetMonitor)
            {
                m_pAdapter = adapter;
                m_pOutput  = output;
                return;
            }
            output->Release();
        }
        adapter->Release();
    }

    Msg("!HW: selected monitor not found on any adapter, falling back to default");
    R_CHK(m_pFactory->EnumAdapters1(0, &m_pAdapter));
    AcquireDefaultOutput();
}
#endif

void CHW::CreateD3D()
{
    /*	Partially implemented dynamic load
    LPCSTR		_name			= "d3d10.dll";

    hD3D            			= LoadLibrary(_name);

    //	If library can't be loaded computer don't support DirectX 10 at all
    if (!hD3D)					return;
    //	check if adapter support Direc3D 10 interface

    typedef HRESULT _CreateDXGIFactory( REFIID riid,	void **ppFactory);

	_CreateDXGIFactory  *CreateFactory = (_CreateDXGIFactory*)GetProcAddress(hD3D,"CreateDXGIFactory");
	R_ASSERT(CreateFactory);

    IDXGIFactory * pFactory;
    R_CHK( CreateFactory(__uuidof(IDXGIFactory), (void**)(&pFactory)) );
    pFactory->EnumAdapters(0, &m_pAdapter);
    pFactory->Release();
    */

#if defined(USE_DX11)
    R_CHK(CreateDXGIFactory2(0, IID_PPV_ARGS(&m_pFactory)));
#elif defined(USE_DX10)
    IDXGIFactory* pFactory;
    R_CHK(CreateDXGIFactory(__uuidof(IDXGIFactory), (void**)(&pFactory)));
#endif

    m_pAdapter    = 0;
    m_pOutput     = nullptr;
    m_bUsePerfhud = false;

#ifndef MASTER_GOLD
    // Look for 'NVIDIA NVPerfHUD' adapter
    // If it is present, override default settings
    UINT i = 0;
#if defined(USE_DX11)
    while (m_pFactory->EnumAdapters1(i, &m_pAdapter) != DXGI_ERROR_NOT_FOUND)
#elif defined(USE_DX10)
    while (pFactory->EnumAdapters(i, &m_pAdapter) != DXGI_ERROR_NOT_FOUND)
#endif
    {
        DXGI_ADAPTER_DESC desc;
        m_pAdapter->GetDesc(&desc);
		if(!wcscmp(desc.Description,L"NVIDIA PerfHUD"))
		{
            m_bUsePerfhud = true;
            AcquireDefaultOutput();
            break;
		}
		else
		{
            m_pAdapter->Release();
            m_pAdapter = 0;
        }
        ++i;
    }
#endif	//	MASTER_GOLD

    if (!m_pAdapter) {
#if defined(USE_DX11)
        SelectAdapterAndOutput(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY));
#elif defined(USE_DX10)
        const HMONITOR hTarget = MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY);
        bool found = false;
        for (UINT ai = 0; !found; ++ai)
        {
            IDXGIAdapter* adapter = nullptr;
            if (pFactory->EnumAdapters(ai, &adapter) == DXGI_ERROR_NOT_FOUND)
                break;

            for (UINT oi = 0; !found; ++oi)
            {
                IDXGIOutput* output = nullptr;
                if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND)
                    break;

                DXGI_OUTPUT_DESC desc;
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == hTarget)
                {
                    m_pAdapter = adapter;
                    m_pOutput  = output;
                    found = true;
                    break;
                }
                output->Release();
            }
            if (!found)
                adapter->Release();
        }

        if (!found)
        {
            Msg("!HW: selected monitor not found on any adapter, falling back to default (DX10)");
            R_CHK(pFactory->EnumAdapters(0, &m_pAdapter));
            AcquireDefaultOutput();
        }
#endif
    }

#if defined(USE_DX11)
    // when using FLIP_* present modes, to disable DWM vsync we have to use DXGI_PRESENT_ALLOW_TEARING with ->Present()
    // when vsync is off (PresentInterval = 0) and only when in window mode
    // store whether we can use the flag for later use (swapchain creation, buffer resize, present call)

    // TODO: On some PC configurations (versions of Windows, graphics drivers, currently unknown what exactly) this isn't
    // sufficient to disable the DWM vsync when the game is launched in a windowed mode, however if the user switches from
    // borderless/windowed -> exclusive fullscreen -> borderless/windowed then it seems to work correctly.
    // Worth investigating why this is occurring
    //
    // Configuration where this occurs:
    // - Windows 10 Enterprise LTSC, 21H2, 19044.4894
    // - NVIDIA driver version 560.94
    {
        HRESULT hr;

        IDXGIFactory5* factory5 = nullptr;
        hr = m_pFactory->QueryInterface(&factory5);

        if (SUCCEEDED(hr) && factory5) {
            BOOL supports_vrr = FALSE;
            hr = factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &supports_vrr, sizeof(supports_vrr));

            m_SupportsVRR = (SUCCEEDED(hr) && supports_vrr);

            factory5->Release();
        } else {
            m_SupportsVRR = false;
        }
    }
#endif

#ifdef USE_DX10
    pFactory->Release();
#endif

    /*
	R_ASSERT2	           	 	(hD3D,"Can't find 'd3d10.dll'\nPlease install latest version of DirectX before running this program");
	typedef IDirect3D9 * WINAPI _Direct3DCreate9(UINT SDKVersion);
	_Direct3DCreate9* createD3D	= (_Direct3DCreate9*)GetProcAddress(hD3D,"Direct3DCreate9");	R_ASSERT(createD3D);
	this->pD3D 					= createD3D( D3D_SDK_VERSION );
	R_ASSERT2					(this->pD3D,"Please install DirectX 9.0c");
    */
}

void CHW::DestroyD3D()
{
    //_RELEASE					(this->pD3D);

    _SHOW_REF("refCount:m_pOutput", m_pOutput);
    _RELEASE(m_pOutput);

    _SHOW_REF("refCount:m_pAdapter", m_pAdapter);
    _RELEASE(m_pAdapter);

    //	-dxdebug memory telemetry: release alongside m_pAdapter so a device
    //	reset re-acquires IDXGIAdapter3 from the fresh adapter, never a
    //	stale one from before this reset.
    _RELEASE(s_dxdebug_adapter3);

#if defined(USE_DX11)
    _SHOW_REF("refCount:m_pFactory", m_pFactory);
    _RELEASE(m_pFactory);
#endif

    //	FreeLibrary(hD3D);
}

extern u32 g_screenmode;

void CHW::CreateDevice(HWND hwnd, bool move_window)
{
#if defined(USE_DX10) || defined(USE_DX11)
    m_hWnd = hwnd;
#endif
    m_move_window = move_window;
    CreateD3D();

    /* Partially implemented dynamic load
    typedef HRESULT _D3DxxCreateDeviceAndSwapChain(
        IDXGIAdapter *pAdapter,
        D3Dxx_DRIVER_TYPE DriverType,
        HMODULE Software,
        UINT Flags,
        UINT SDKVersion,
        DXGI_SWAP_CHAIN_DESC *pSwapChainDesc,
        IDXGISwapChain **ppSwapChain,
        ID3DxxDevice **ppDevice
        );



    _D3DxxCreateDeviceAndSwapChain *CreateDeviceAndSwapChain =
        (_D3DxxCreateDeviceAndSwapChain*)
        GetProcAddress(hD3D,"D3DxxCreateDeviceAndSwapChain");
    R_ASSERT(CreateDeviceAndSwapChain);
    */

    // TODO: DX10: Create appropriate initialization

    // General - select adapter and device
    BOOL bWindowed = (g_screenmode != 2);

    m_DriverType = Caps.bForceGPU_REF ? D3D_DRIVER_TYPE_REFERENCE : D3D_DRIVER_TYPE_HARDWARE;

    if (m_bUsePerfhud)
        m_DriverType = D3D_DRIVER_TYPE_REFERENCE;

    //	For DirectX 10 adapter is already created in create D3D.
    /*
    //. #ifdef DEBUG
    // Look for 'NVIDIA NVPerfHUD' adapter
    // If it is present, override default settings
    for (UINT Adapter=0;Adapter<pD3D->GetAdapterCount();Adapter++)	{
        D3DADAPTER_IDENTIFIER9 Identifier;
        HRESULT Res=pD3D->GetAdapterIdentifier(Adapter,0,&Identifier);
        if (SUCCEEDED(Res) && (xr_strcmp(Identifier.Description,"NVIDIA PerfHUD")==0))
        {
            DevAdapter	=Adapter;
            DevT		=D3DDEVTYPE_REF;
            break;
        }
    }
    //. #endif
    */

    // Display the name of video board
    DXGI_ADAPTER_DESC Desc;
    R_CHK(m_pAdapter->GetDesc(&Desc));
    //	Warning: Desc.Description is wide string
    Msg("* GPU [vendor:%X]-[device:%X]: %S", Desc.VendorId, Desc.DeviceId, Desc.Description);
    /*
    // Display the name of video board
    D3DADAPTER_IDENTIFIER9	adapterID;
    R_CHK	(pD3D->GetAdapterIdentifier(DevAdapter,0,&adapterID));
	Msg		("* GPU [vendor:%X]-[device:%X]: %s",adapterID.VendorId,adapterID.DeviceId,adapterID.Description);

    u16	drv_Product		= HIWORD(adapterID.DriverVersion.HighPart);
    u16	drv_Version		= LOWORD(adapterID.DriverVersion.HighPart);
    u16	drv_SubVersion	= HIWORD(adapterID.DriverVersion.LowPart);
    u16	drv_Build		= LOWORD(adapterID.DriverVersion.LowPart);
	Msg		("* GPU driver: %d.%d.%d.%d",u32(drv_Product),u32(drv_Version),u32(drv_SubVersion), u32(drv_Build));
    */

    /*
    Caps.id_vendor	= adapterID.VendorId;
    Caps.id_device	= adapterID.DeviceId;
    */

    Caps.id_vendor = Desc.VendorId;
    Caps.id_device = Desc.DeviceId;

    /*
    // Retreive windowed mode
    D3DDISPLAYMODE mWindowed;
    R_CHK(pD3D->GetAdapterDisplayMode(DevAdapter, &mWindowed));

    */
    // Select back-buffer & depth-stencil format
    D3DFORMAT& fTarget = Caps.fTarget;
	D3DFORMAT& fDepth = Caps.fDepth;

    //	HACK: DX10: Embed hard target format.
    fTarget = D3DFMT_X8R8G8B8; //	No match in DX10. D3DFMT_A8B8G8R8->DXGI_FORMAT_R8G8B8A8_UNORM
	fDepth = selectDepthStencil(fTarget);
    /*
    if (bWindowed)
    {
        fTarget = mWindowed.Format;
        R_CHK(pD3D->CheckDeviceType	(DevAdapter,DevT,fTarget,fTarget,TRUE));
        fDepth  = selectDepthStencil(fTarget);
    } else {
        switch (psCurrentBPP) {
        case 32:
            fTarget = D3DFMT_X8R8G8B8;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_A8R8G8B8;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_R8G8B8;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_UNKNOWN;
            break;
        case 16:
        default:
            fTarget = D3DFMT_R5G6B5;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_X1R5G5B5;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_X4R4G4B4;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_UNKNOWN;
            break;
        }
        fDepth  = selectDepthStencil(fTarget);
    }


    if ((D3DFMT_UNKNOWN==fTarget) || (D3DFMT_UNKNOWN==fTarget))	{
		Msg					("Failed to initialize graphics hardware.\nPlease try to restart the game.");
		xrLogger::FlushLog();
		MessageBox			(NULL,"Failed to initialize graphics hardware.\nPlease try to restart the game.","Error!",MB_OK|MB_ICONERROR);
		TerminateProcess	(GetCurrentProcess(),0);
    }

    */

    // Set up the presentation parameters

#if defined(USE_DX11)
    DXGI_SWAP_CHAIN_DESC1& sd = m_ChainDesc;
    ZeroMemory(&sd, sizeof(sd));

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC& sd_fullscreen = m_ChainDescFullscreen;
    ZeroMemory(&sd_fullscreen, sizeof(sd_fullscreen));
#elif defined(USE_DX10)
    DXGI_SWAP_CHAIN_DESC& sd = m_ChainDesc;
    ZeroMemory(&sd, sizeof(sd));
#endif

#if defined(USE_DX11)
    selectResolution(sd.Width, sd.Height, bWindowed);
    sd_fullscreen.Windowed = bWindowed;
#elif defined(USE_DX10)
    selectResolution(sd.BufferDesc.Width, sd.BufferDesc.Height, bWindowed);
#endif

    // Back buffer
    //.	P.BackBufferWidth		= dwWidth;
    //. P.BackBufferHeight		= dwHeight;
    //	TODO: DX10: implement dynamic format selection
    //sd.BufferDesc.Format		= fTarget;

#if defined(USE_DX11)
    sd.AlphaMode   = DXGI_ALPHA_MODE_IGNORE;
    sd.Format      = ps_r4_hdr10_on ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
#elif defined(USE_DX10)
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
#endif
    sd.BufferCount = 2;

    // Multisample
	sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;

    // Windoze
	//P.SwapEffect			= bWindowed?D3DSWAPEFFECT_COPY:D3DSWAPEFFECT_DISCARD;
	//P.hDeviceWindow			= m_hWnd;
	//P.Windowed				= bWindowed;

#if defined(USE_DX11)
    // Required for HDR, provides better performance in windowed/borderless mode
    // https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
#elif defined(USE_DX10)
    if (sd.BufferCount > 1)
        sd.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL;
    else
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    sd.OutputWindow = hwnd;
    sd.Windowed = bWindowed;
#endif

    // Depth/stencil
    // DX10 don't need this?
	//P.EnableAutoDepthStencil= TRUE;
	//P.AutoDepthStencilFormat= fDepth;
	//P.Flags					= 0;	//. D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL;

    // Refresh rate
	//P.PresentationInterval	= D3DPRESENT_INTERVAL_IMMEDIATE;
	//if( !bWindowed )		P.FullScreen_RefreshRateInHz	= selectRefresh	(P.BackBufferWidth, P.BackBufferHeight,fTarget);
	//else					P.FullScreen_RefreshRateInHz	= D3DPRESENT_RATE_DEFAULT;

	if (bWindowed) {
        // TODO: fix this, shouldn't just default to 60hz
#if defined(USE_DX11)
        sd_fullscreen.RefreshRate.Numerator   = 60;
        sd_fullscreen.RefreshRate.Denominator = 1;
#elif defined(USE_DX10)
        sd.BufferDesc.RefreshRate.Numerator = 60;
		sd.BufferDesc.RefreshRate.Denominator = 1;
#endif
    } else {
#if defined(USE_DX11)
		sd_fullscreen.RefreshRate = selectRefresh(sd.Width, sd.Height, sd.Format);
#elif defined(USE_DX10)
        sd.BufferDesc.RefreshRate = selectRefresh(sd.BufferDesc.Width, sd.BufferDesc.Height, sd.BufferDesc.Format);
#endif
    }

    //	Additional set up
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.Flags       = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;

#if defined(USE_DX11)
    if (m_SupportsVRR) {
        sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
#endif

    UINT createDeviceFlags = 0;
#ifdef DEBUG
	//createDeviceFlags |= D3Dxx_CREATE_DEVICE_DEBUG;
#endif
    HRESULT R = S_OK; // DX11: every creation failure is already R_CHK'd
    // Create the device
    //	DX10 don't need it?
	//u32 GPU		= selectGPU();
#ifdef USE_DX11
    D3D_FEATURE_LEVEL pFeatureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        // D3D_FEATURE_LEVEL_10_1,
        // D3D_FEATURE_LEVEL_10_0,
    };

    UINT create_device_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    // -dxvalidate (and its legacy spelling -dxgi_dbg, which sets the same pair of flags):
    // enables d3d11 debug layer validation and output
    // viewable in VS debugger `Output > Debug` view or using a tool like Sysinternals DebugView
    const bool want_debug_layer =
        Core.ParamsData.test(ECoreParams::dxvalidate) || Core.ParamsData.test(ECoreParams::dxgi_dbg);
    if (want_debug_layer) {
        create_device_flags |= D3D11_CREATE_DEVICE_DEBUG;
    }

    // create device
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    HRESULT create_hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        create_device_flags,
        pFeatureLevels,
        ARRAYSIZE(pFeatureLevels),
        D3D11_SDK_VERSION,
        &device,
        &FeatureLevel,
        &context);

    bool debug_layer_active = want_debug_layer;
    if (FAILED(create_hr) && want_debug_layer) {
        // The debug layer is an optional Windows feature ("Graphics Tools"); without it
        // creation fails with DXGI_ERROR_SDK_COMPONENT_MISSING. A validation request must
        // never be what stops the game from starting: retry as a plain device.
        Msg("~ D3D11 debug layer unavailable (hr=0x%08x%s), continuing without API validation",
            u32(create_hr),
            create_hr == DXGI_ERROR_SDK_COMPONENT_MISSING ? ", Graphics Tools not installed" : "");
        create_device_flags &= ~UINT(D3D11_CREATE_DEVICE_DEBUG);
        debug_layer_active = false;
        device = nullptr;
        context = nullptr;
        create_hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            create_device_flags,
            pFeatureLevels,
            ARRAYSIZE(pFeatureLevels),
            D3D11_SDK_VERSION,
            &device,
            &FeatureLevel,
            &context);
    }
    R_CHK(create_hr);

    R_CHK(device->QueryInterface(&pDevice));
    R_CHK(context->QueryInterface(&pContext));

    _RELEASE(device);
    _RELEASE(context);

    // -dxvalidate: route the debug layer's messages into the validation census.
    // No-op unless validation was requested AND the debug device really exists.
    RenderDebug::AttachInfoQueue(pDevice, debug_layer_active);
    if (RenderDebug::ValidationEnabled())
        Debug.AddCrashHandler(&RenderDebug::OnCrash); // final census even if the process dies

    // create swapchain
    R_CHK(m_pFactory->CreateSwapChainForHwnd(pDevice, m_hWnd, &sd, &sd_fullscreen, NULL, &m_pSwapChain));

    // setup colorspace
    // HDR10 (U10 output) -> DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
    // SDR   (U8 output)  -> DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
    // TODO: SDR 10-bit?
    IDXGISwapChain3* swapchain3;
    R_CHK(m_pSwapChain->QueryInterface(&swapchain3));

    //	Requested vs granted, kept apart: ps_r4_hdr10_on is what the user asked
    //	for, hdr10_granted is what the swapchain accepted. The caps record below
    //	prints both, because a session that asked for HDR10 and silently got SDR
    //	is indistinguishable from one that never asked if only the request is logged.
    bool hdr10_granted = false;
    if (ps_r4_hdr10_on) {
        UINT color_space_supported = 0;
        R_CHK(swapchain3->CheckColorSpaceSupport(
            DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020,
            &color_space_supported));

        if (color_space_supported & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) {
            R_CHK(swapchain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
            hdr10_granted = true;
        } else {
            Log("HDR10 color space unsupported, failed to enable HDR10 output");
            R_CHK(swapchain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
        }
    } else {
        R_CHK(swapchain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
    }

    _RELEASE(swapchain3);

    R_CHK(pContext->QueryInterface(__uuidof(ID3DUserDefinedAnnotation), (void**)&pAnnotation));

    renderdoc_set_active_window(pDevice, m_hWnd);

#else
	R = D3DX10CreateDeviceAndSwapChain(m_pAdapter,
        m_DriverType,
        NULL,
        createDeviceFlags,
        &sd,
        &m_pSwapChain,
        &pDevice);

	pContext = pDevice;
    FeatureLevel = D3D_FEATURE_LEVEL_10_0;
	if (!FAILED(R))
	{
        D3DX10GetFeatureLevel1(pDevice, &pDevice1);
        FeatureLevel = D3D_FEATURE_LEVEL_10_1;
    }
    pContext1 = pDevice1;
#endif

    //	Paired once-per-process session/context record for the two DirectX
    //	generations that share this TU: xrRender_R3 compiles it with USE_DX10,
    //	xrRender_R4 with USE_DX11, so RENDER selects the arms below and the
    //	record body always names the generation it came from. The R5 halves are
    //	VkLogWriteDeviceContext (xrRenderVK/vkLog.cpp) and VK_HW::CreateSwapchain
    //	(xrRenderVK/vkHW.cpp); the leading renderer/api/gpu/vendor/device/driver
    //	run shares field order, units and meaning across all three, so one grep
    //	lines a DX10, a DX11 and a Vulkan log up side by side.
    //
    //	Emitted HERE rather than next to the sink open in xrEngine/x_ray.cpp
    //	because adapter, feature level and driver version do not exist until the
    //	device does, and after the USE_DX10/USE_DX11 arms merge but before the
    //	CreateDevice failure check below, so a session that dies in that check
    //	still leaves its hardware identity in the log. Once per process, no
    //	throttle needed: CreateDevice runs once.
    if (Core.ParamsData.test(ECoreParams::dxdebug))
    {
        //	The user-mode display driver version, DXGI's only driver field and
        //	the same four-part number the D3D9 path prints from
        //	D3DADAPTER_IDENTIFIER9::DriverVersion (xrRender/HW.cpp). DXGI answers
        //	CheckInterfaceSupport only for the Direct3D 10 device interface and
        //	is documented to refuse the Direct3D 11 one, so each generation asks
        //	for the interface it can actually name and the record prints
        //	"unavailable" rather than zeros when the adapter still refuses.
#if RENDER==R_R4
        const GUID& umd_interface = __uuidof(IDXGIDevice);
#elif RENDER==R_R3
        const GUID& umd_interface = __uuidof(ID3D10Device);
#endif
        string64 driver_version;
        LARGE_INTEGER umd{};
        if (SUCCEEDED(m_pAdapter->CheckInterfaceSupport(umd_interface, &umd)))
            xr_sprintf(driver_version, sizeof(driver_version), "%u.%u.%u.%u",
                u32(HIWORD(umd.HighPart)), u32(LOWORD(umd.HighPart)),
                u32(HIWORD(umd.LowPart)), u32(LOWORD(umd.LowPart)));
        else
            xr_strcpy(driver_version, sizeof(driver_version), "unavailable");

        //	FeatureLevel packs the generation into the same two nibbles on both
        //	arms - 0xb000 reads as FL11_0, 0xa000/0xa100 as FL10_0/FL10_1 - so
        //	one expression serves each. Desc.Description is wide; %S widens it
        //	the way the GPU line in CreateD3D does.
#if RENDER==R_R4
        DxLog(ELogCategory::Control, ELogSeverity::Info,
            ERendererLogVisibility::DedicatedOnly,
            "R4 context: renderer=\"r4\" api=\"D3D11 FL%u_%u\" gpu=\"%S\" vendor=%04X device=%04X"
            " driver=\"%s\" dxdebug=%d dxgi_dbg=%d",
            u32((FeatureLevel >> 12) & 0xF), u32((FeatureLevel >> 8) & 0xF),
            Desc.Description, u32(Desc.VendorId), u32(Desc.DeviceId), driver_version,
            1,
            Core.ParamsData.test(ECoreParams::dxgi_dbg) ? 1 : 0);
#elif RENDER==R_R3
        //	No dxgi_dbg field: this record predates D3D10_CREATE_DEVICE_DEBUG being
        //	derived from -dxvalidate / -dxgi_dbg above, and a debug-layer fallback is
        //	reported by its own warning, not by this line.
        DxLog(ELogCategory::Control, ELogSeverity::Info,
            ERendererLogVisibility::DedicatedOnly,
            "R3 context: renderer=\"r3\" api=\"D3D10 FL%u_%u\" gpu=\"%S\" vendor=%04X device=%04X"
            " driver=\"%s\" dxdebug=%d",
            u32((FeatureLevel >> 12) & 0xF), u32((FeatureLevel >> 8) & 0xF),
            Desc.Description, u32(Desc.VendorId), u32(Desc.DeviceId), driver_version,
            1);
#endif

        //	Capability DECISIONS, not raw support. "This adapter can do X" is
        //	not what a vendor-path investigation needs; what it needs is what
        //	this session actually ended up using on that adapter. Paired with
        //	R5's "VK caps:" record (xrRenderVK/vkHW.cpp, CreateSwapchain) - the
        //	leading run is the same decisions in the same order, and each
        //	renderer's own untranslatable choices follow behind a named tail.
#if RENDER==R_R4
        DxLog(ELogCategory::Control, ELogSeverity::Info,
            ERendererLogVisibility::DedicatedOnly,
            "R4 caps: vram_mb %u | hdr requested %s granted %s | vsync %s | tearing %s"
            " | dx swapchain_format %u dxgi_old %s",
            u32(Desc.DedicatedVideoMemory >> 20),
            ps_r4_hdr10_on ? "yes" : "no",
            hdr10_granted ? "yes" : "no",
            psDeviceFlags.test(rsVSync) ? "on" : "off",
            //	DXGI_PRESENT_ALLOW_TEARING is usable: the same question R5's
            //	IMMEDIATE present mode answers - can this session present
            //	without waiting for vblank.
            m_SupportsVRR ? "allowed" : "unavailable",
            u32(sd.Format),
            Core.ParamsData.test(ECoreParams::dxgi_old) ? "on" : "off");
#elif RENDER==R_R3
        //	hdr and tearing are ABSENT here, not reported as "no"/"unavailable".
        //	The D3DX10 swap chain has no SetColorSpace1 to grant HDR10 with and
        //	never asks for DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING, so this generation
        //	makes neither decision; printing a field for a decision that is not
        //	taken invents a policy. vsync is real on R3: dxRenderDeviceRender.cpp
        //	turns rsVSync into the DXGI present interval on every DX10/DX11 path.
        DxLog(ELogCategory::Control, ELogSeverity::Info,
            ERendererLogVisibility::DedicatedOnly,
            "R3 caps: vram_mb %u | vsync %s | dx swapchain_format %u dxgi_old %s",
            u32(Desc.DedicatedVideoMemory >> 20),
            psDeviceFlags.test(rsVSync) ? "on" : "off",
            u32(sd.BufferDesc.Format),
            Core.ParamsData.test(ECoreParams::dxgi_old) ? "on" : "off");
#endif
    }

    /*
    if (FAILED(R))	{
        R	= HW.pD3D->CreateDevice(	DevAdapter,
            DevT,
            m_hWnd,
            GPU | D3DCREATE_MULTITHREADED,	//. ? locks at present
            &P,
            &pDevice );
    }
    */
	//if (D3DERR_DEVICELOST==R)	{
	if (FAILED(R))
	{
        // Fatal error! Cannot create rendering device AT STARTUP !!!
        Msg("Failed to initialize graphics hardware.\n"
            "Please try to restart the game.\n"
		    "CreateDevice returned 0x%08x", R
		);
        xrLogger::FlushLog();
		MessageBox(NULL, "Failed to initialize graphics hardware.\nPlease try to restart the game.", "Error!",
            MB_OK | MB_ICONERROR);
        TerminateProcess(GetCurrentProcess(), 0);
    };
    R_CHK(R);

    _SHOW_REF("* CREATE: DeviceREF:", HW.pDevice);
    /*
    switch (GPU)
    {
    case D3DCREATE_SOFTWARE_VERTEXPROCESSING:
        Log	("* Vertex Processor: SOFTWARE");
        break;
    case D3DCREATE_MIXED_VERTEXPROCESSING:
        Log	("* Vertex Processor: MIXED");
        break;
    case D3DCREATE_HARDWARE_VERTEXPROCESSING:
        Log	("* Vertex Processor: HARDWARE");
        break;
    case D3DCREATE_HARDWARE_VERTEXPROCESSING|D3DCREATE_PUREDEVICE:
        Log	("* Vertex Processor: PURE HARDWARE");
        break;
    }
    */

    // Capture misc data
    //	DX10: Don't neeed this?
	//#ifdef DEBUG
    //	R_CHK	(pDevice->CreateStateBlock			(D3DSBT_ALL,&dwDebugSB));
	//#endif
    //	Create render target and depth-stencil views here

    // NOTE: this seems required to get the default render target to match the swap chain resolution
    // probably the sequence ResizeTarget, ResizeBuffers, and UpdateViews is important
    
    // u32	memory									= pDevice->GetAvailableTextureMem	();
    if (Core.ParamsData.test(ECoreParams::dxgi_old)) {
        Msg("* %s enabled", "dxgi-old");
        UpdateViews();
        size_t memory = Desc.DedicatedVideoMemory;
        Msg("*     Texture memory: %d M", memory / (1024 * 1024));

#ifndef _EDITOR
        updateWindowProps(hwnd);
        fill_vid_mode_list(this);
#endif
    } else {
        size_t memory = Desc.DedicatedVideoMemory;
        Msg("*     Texture memory: %d M", memory / (1024 * 1024));
        Reset(hwnd);
        fill_vid_mode_list(this);
    }
    

    // #ifndef _EDITOR
    //    updateWindowProps(hwnd); // Reset() does this as well
    //    fill_vid_mode_list(this);
    // #endif
}

void CHW::DestroyDevice()
{
    //	Destroy state managers
    StateManager.Reset();
    RSManager.ClearStateArray();
    DSSManager.ClearStateArray();
    BSManager.ClearStateArray();
    SSManager.ClearStateArray();

    _SHOW_REF("refCount:pBaseZB", pBaseZB);
    _RELEASE(pBaseZB);

    _SHOW_REF("refCount:pBaseRT", pBaseRT);
    _RELEASE(pBaseRT);
	//#ifdef DEBUG
    //	_SHOW_REF				("refCount:dwDebugSB",dwDebugSB);
    //	_RELEASE				(dwDebugSB);
	//#endif

    //	Must switch to windowed mode to release swap chain
#if defined(USE_DX11)
    BOOL is_windowed = m_ChainDescFullscreen.Windowed;
#elif defined(USE_DX10)
    BOOL is_windowed = m_ChainDesc.Windowed;
#endif

    if (!is_windowed) {
        m_pSwapChain->SetFullscreenState(FALSE, NULL);

        if (Core.ParamsData.test(ECoreParams::dxgi_old)) {
#ifdef USE_DX11
            const auto& cd = m_ChainDesc;
            CHK_DX(m_pSwapChain->ResizeBuffers(
                cd.BufferCount,
                cd.Width,
                cd.Height,
                cd.Format,
                DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH));

            UpdateViews();
#endif
		}
    }
    _SHOW_REF("refCount:m_pSwapChain", m_pSwapChain);
    _RELEASE(m_pSwapChain);

#ifdef USE_DX11
    // Last drain + final census while the device still exists; the queue interface
    // must be gone before the device is.
    if (RenderDebug::ValidationEnabled()) {
        RenderDebug::ReleaseInfoQueue();
        RenderDebug::Census().Report(true);
        Debug.RemoveCrashHandler(&RenderDebug::OnCrash); // added in CreateDevice; must not outlive the device
    }
    _RELEASE(pContext);
#endif

#ifndef USE_DX11
    _RELEASE(HW.pDevice1);
#endif
    _SHOW_REF("DeviceREF:", HW.pDevice);
    _RELEASE(HW.pDevice);

#if defined(USE_DX11)
    _RELEASE(pAnnotation);
#endif

    DestroyD3D();

#ifndef _EDITOR
    free_vid_mode_list();
#endif
}

//////////////////////////////////////////////////////////////////////
// Resetting device
//////////////////////////////////////////////////////////////////////
void CHW::Reset(HWND hwnd)
{
#if defined(USE_DX11)
    DXGI_SWAP_CHAIN_DESC1&           cd    = m_ChainDesc;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC& cd_fs = m_ChainDescFullscreen;
#elif defined(USE_DX10)
    DXGI_SWAP_CHAIN_DESC& cd = m_ChainDesc;
#endif

    BOOL bWindowed = (g_screenmode != 2);

#if defined(USE_DX11)
    // Drain and drop the queue interface for the duration of the swapchain resize;
    // it is re-attached (same device, same debug layer) once the new buffers exist.
    RenderDebug::ReleaseInfoQueue();
    cd_fs.Windowed = bWindowed;
#elif defined(USE_DX10)
    cd.Windowed = bWindowed;
#endif

    if (!bWindowed)
    {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd);
    }

    m_pSwapChain->SetFullscreenState(!bWindowed, bWindowed ? NULL : m_pOutput);

#if defined(USE_DX11)
    selectResolution(cd.Width, cd.Height, bWindowed);
#elif defined(USE_DX10)
    DXGI_MODE_DESC& desc = m_ChainDesc.BufferDesc;
    selectResolution(desc.Width, desc.Height, bWindowed);
#endif

	if (bWindowed)
	{
#if defined(USE_DX11)
        // TODO: fix
		cd_fs.RefreshRate.Numerator = 60;
        cd_fs.RefreshRate.Denominator = 1;
#elif defined(USE_DX10)
		desc.RefreshRate.Numerator = 60;
		desc.RefreshRate.Denominator = 1;
#endif
	}
	else {
#if defined(USE_DX11)
        cd_fs.RefreshRate = selectRefresh(cd.Width, cd.Height, cd.Format);
#elif defined(USE_DX10)
        desc.RefreshRate = selectRefresh(desc.Width, desc.Height, desc.Format);
#endif
    }

#if defined(USE_DX11)
    DXGI_MODE_DESC mode;
    ZeroMemory(&mode, sizeof(mode));

    mode.Width       = cd.Width;
    mode.Height      = cd.Height;
    mode.Format      = cd.Format;
    mode.RefreshRate = cd_fs.RefreshRate;
    CHK_DX(m_pSwapChain->ResizeTarget(&mode));
#elif defined(USE_DX10)
    CHK_DX(m_pSwapChain->ResizeTarget(&desc));
#endif


#ifdef DEBUG
    //	_RELEASE			(dwDebugSB);
#endif
    _SHOW_REF("refCount:pBaseZB", pBaseZB);
    _SHOW_REF("refCount:pBaseRT", pBaseRT);

    _RELEASE(pBaseZB);
    _RELEASE(pBaseRT);

#if defined(USE_DX11)
    UINT flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    if (m_SupportsVRR) {
        flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    CHK_DX(m_pSwapChain->ResizeBuffers(
        cd.BufferCount,
        cd.Width,
        cd.Height,
        cd.Format,
        flags));
#elif defined(USE_DX10)
	CHK_DX(m_pSwapChain->ResizeBuffers(
		cd.BufferCount,
		desc.Width,
		desc.Height,
		desc.Format,
		DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH));
#endif

    UpdateViews();

#if defined(USE_DX11)
    RenderDebug::ReattachInfoQueue(pDevice);
    RenderDebug::DrainInfoQueue();
#endif

    /*
        // Windoze
        DevPP.SwapEffect			= bWindowed?D3DSWAPEFFECT_COPY:D3DSWAPEFFECT_DISCARD;
        DevPP.Windowed				= bWindowed;
        DevPP.PresentationInterval	= D3DPRESENT_INTERVAL_IMMEDIATE;
		if( !bWindowed )		DevPP.FullScreen_RefreshRateInHz	= selectRefresh	(DevPP.BackBufferWidth,DevPP.BackBufferHeight,Caps.fTarget);
		else					DevPP.FullScreen_RefreshRateInHz	= D3DPRESENT_RATE_DEFAULT;
	#endif

        while	(TRUE)	{
            HRESULT _hr							= HW.pDevice->Reset	(&DevPP);
            if (SUCCEEDED(_hr))					break;
			Msg		("! ERROR: [%dx%d]: %s",DevPP.BackBufferWidth,DevPP.BackBufferHeight,Debug.error2string(_hr));
			Sleep	(100);
        }
        R_CHK				(pDevice->GetRenderTarget			(0,&pBaseRT));
        R_CHK				(pDevice->GetDepthStencilSurface	(&pBaseZB));
    */


	//#ifdef DEBUG
    //	R_CHK				(pDevice->CreateStateBlock			(D3DSBT_ALL,&dwDebugSB));
	//#endif

    updateWindowProps(hwnd);


    /*
#ifdef DEBUG
_RELEASE			(dwDebugSB);
#endif
_RELEASE			(pBaseZB);
_RELEASE			(pBaseRT);

BOOL	bWindowed		= !psDeviceFlags.is	(rsFullscreen);
#else
BOOL	bWindowed		= TRUE;
#endif

selectResolution		(DevPP.BackBufferWidth, DevPP.BackBufferHeight, bWindowed);
// Windoze
DevPP.SwapEffect			= bWindowed?D3DSWAPEFFECT_COPY:D3DSWAPEFFECT_DISCARD;
DevPP.Windowed				= bWindowed;
DevPP.PresentationInterval	= D3DPRESENT_INTERVAL_IMMEDIATE;
if( !bWindowed )		DevPP.FullScreen_RefreshRateInHz	= selectRefresh	(DevPP.BackBufferWidth,DevPP.BackBufferHeight,Caps.fTarget);
else					DevPP.FullScreen_RefreshRateInHz	= D3DPRESENT_RATE_DEFAULT;
#endif

while	(TRUE)	{
    HRESULT _hr							= HW.pDevice->Reset	(&DevPP);
    if (SUCCEEDED(_hr))					break;
	Msg		("! ERROR: [%dx%d]: %s",DevPP.BackBufferWidth,DevPP.BackBufferHeight,Debug.error2string(_hr));
	Sleep	(100);
}
R_CHK				(pDevice->GetRenderTarget			(0,&pBaseRT));
R_CHK				(pDevice->GetDepthStencilSurface	(&pBaseZB));
#ifdef DEBUG
R_CHK				(pDevice->CreateStateBlock			(D3DSBT_ALL,&dwDebugSB));
#endif
#ifndef _EDITOR
updateWindowProps	(hwnd);
#endif
*/
}

D3DFORMAT CHW::selectDepthStencil(D3DFORMAT fTarget)
{
    // R3 hack
#pragma todo("R3 need to specify depth format")
    return D3DFMT_D24S8;
}

extern void GetMonitorResolution(u32& horizontal, u32& vertical);
extern void GetMonitorPosition(int& x, int& y);

void CHW::selectResolution(u32& dwWidth, u32& dwHeight, BOOL bWindowed)
{
    fill_vid_mode_list(this);

    if (psCurrentVidMode[0] == 0 || psCurrentVidMode[1] == 0)
        GetMonitorResolution(psCurrentVidMode[0], psCurrentVidMode[1]);

	if (g_screenmode == 0)
	{
		RECT clientRect;
		GetClientRect(Device.m_hWnd, &clientRect);
		dwWidth = clientRect.right;
		dwHeight = clientRect.bottom;
	}
	else if (g_screenmode == 1)
	{
		dwWidth = psCurrentVidMode[0];
		dwHeight = psCurrentVidMode[1];
	}
	else
    {
        string64 buff;
        xr_sprintf(buff, sizeof(buff), "%dx%d", psCurrentVidMode[0], psCurrentVidMode[1]);

		if (_ParseItem(buff, vid_mode_token) == u32(-1)) //not found
        {
			//select safe
            xr_sprintf(buff, sizeof(buff), "vid_mode %s", vid_mode_token[0].name);
            Console->Execute(buff);
        }

		dwWidth = psCurrentVidMode[0];
        dwHeight = psCurrentVidMode[1];
    }
}

//	TODO: DX10: check if we need these
/*
u32	CHW::selectPresentInterval	()
{
    D3DCAPS9	caps;
    pD3D->GetDeviceCaps(DevAdapter,DevT,&caps);

    if (!psDeviceFlags.test(rsVSync))
    {
        if (caps.PresentationIntervals & D3DPRESENT_INTERVAL_IMMEDIATE)
            return D3DPRESENT_INTERVAL_IMMEDIATE;
        if (caps.PresentationIntervals & D3DPRESENT_INTERVAL_ONE)
            return D3DPRESENT_INTERVAL_ONE;
    }
    return D3DPRESENT_INTERVAL_DEFAULT;
}

u32 CHW::selectGPU ()
{
    if (Caps.bForceGPU_SW) return D3DCREATE_SOFTWARE_VERTEXPROCESSING;

    D3DCAPS9	caps;
    pD3D->GetDeviceCaps(DevAdapter,DevT,&caps);

    if(caps.DevCaps&D3DDEVCAPS_HWTRANSFORMANDLIGHT)
    {
        if (Caps.bForceGPU_NonPure)	return D3DCREATE_HARDWARE_VERTEXPROCESSING;
        else {
			if (caps.DevCaps&D3DDEVCAPS_PUREDEVICE) return D3DCREATE_HARDWARE_VERTEXPROCESSING|D3DCREATE_PUREDEVICE;
			else return D3DCREATE_HARDWARE_VERTEXPROCESSING;
        }
        // return D3DCREATE_MIXED_VERTEXPROCESSING;
    } else return D3DCREATE_SOFTWARE_VERTEXPROCESSING;
}
*/
DXGI_RATIONAL CHW::selectRefresh(u32 dwWidth, u32 dwHeight, DXGI_FORMAT fmt)
{
    DXGI_RATIONAL res;

	res.Numerator = 60;
    res.Denominator = 1;

    float CurrentFreq = 60.0f;

	if (psDeviceFlags.is(rsRefresh60hz) || Core.ParamsData.test(ECoreParams::_60hz))
	{
        refresh_rate = 1.f / 60.f;
        return res;
    }

    xr_vector<DXGI_MODE_DESC> modes;

    VERIFY(m_pOutput);

	UINT num = 0;
    DXGI_FORMAT format = fmt;
	UINT flags = 0;

    // Get the number of display modes available
    m_pOutput->GetDisplayModeList(format, flags, &num, 0);

    // Get the list of display modes
    modes.resize(num);
    m_pOutput->GetDisplayModeList(format, flags, &num, &modes.front());

	for (u32 i = 0; i < num; ++i)
	{
        DXGI_MODE_DESC& desc = modes[i];

		if ((desc.Width == dwWidth)
			&& (desc.Height == dwHeight)
			)
		{
            VERIFY(desc.RefreshRate.Denominator);
			float TempFreq = float(desc.RefreshRate.Numerator) / float(desc.RefreshRate.Denominator);
			if (TempFreq > CurrentFreq)
			{
                CurrentFreq = TempFreq;
				res = desc.RefreshRate;
            }
        }
    }

    refresh_rate = 1.f / CurrentFreq;

    return res;
}

extern bool use_reshade;
extern bool init_reshade();
extern void unregister_reshade();

void CHW::OnAppActivate()
{
#if defined(USE_DX11)
    BOOL is_windowed = m_ChainDescFullscreen.Windowed;
#elif defined(USE_DX10)
    BOOL is_windowed = m_ChainDesc.Windowed;
#endif

	if (m_pSwapChain && !is_windowed)
	{
        ShowWindow(m_hWnd, SW_RESTORE);
        m_pSwapChain->SetFullscreenState(TRUE, m_pOutput);

#ifdef USE_DX11
        if (!Core.ParamsData.test(ECoreParams::dxgi_old)) {
            _SHOW_REF("refCount:pBaseZB", pBaseZB);
            _RELEASE(pBaseZB);

            _SHOW_REF("refCount:pBaseRT", pBaseRT);
            _RELEASE(pBaseRT);
        }

        const auto& cd = m_ChainDesc;

        UINT flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        if (m_SupportsVRR) {
            flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }

        m_pSwapChain->ResizeBuffers(
            cd.BufferCount,
            cd.Width,
            cd.Height,
            cd.Format,
            flags);

        UpdateViews();
#endif

		if (use_reshade)
            init_reshade();
    }
}

void CHW::OnAppDeactivate()
{
#if defined(USE_DX11)
    BOOL is_windowed = m_ChainDescFullscreen.Windowed;
#elif defined(USE_DX10)
    BOOL is_windowed = m_ChainDesc.Windowed;
#endif

	if (m_pSwapChain && !is_windowed)
	{
		if (use_reshade)
            unregister_reshade();
		
        m_pSwapChain->SetFullscreenState(FALSE, NULL);

#ifdef USE_DX11
        if (!Core.ParamsData.test(ECoreParams::dxgi_old)) {
            _SHOW_REF("refCount:pBaseZB", pBaseZB);
            _RELEASE(pBaseZB);

            _SHOW_REF("refCount:pBaseRT", pBaseRT);
            _RELEASE(pBaseRT);
        }

        const auto& cd = m_ChainDesc;

        UINT flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        if (m_SupportsVRR) {
            flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }

        m_pSwapChain->ResizeBuffers(
            cd.BufferCount,
            cd.Width,
            cd.Height,
            cd.Format,
            flags);

        UpdateViews();
#endif

        ShowWindow(m_hWnd, SW_MINIMIZE);
    }
}


BOOL CHW::support(D3DFORMAT fmt, DWORD type, DWORD usage)
{
    //	TODO: DX10: implement stub for this code.
    VERIFY(!"Implement CHW::support");
    /*
	HRESULT hr		= pD3D->CheckDeviceFormat(DevAdapter,DevT,Caps.fTarget,usage,(D3DRESOURCETYPE)type,fmt);
	if (FAILED(hr))	return FALSE;
	else			return TRUE;
    */
    return TRUE;
}

void CHW::updateWindowProps(HWND m_hWnd)
{
    BOOL bWindowed = (g_screenmode != 2);

    // Set window properties depending on what mode were in.
	if (bWindowed)
	{
		if (m_move_window)
		{
            u32 dwWindowStyle = 0;
		    if (g_screenmode == 1)
		    {
		        dwWindowStyle |= WS_POPUP;
		    }
		    else
		    {
		        dwWindowStyle |= WS_BORDER | WS_OVERLAPPEDWINDOW;
		        if (!Core.ParamsData.test(ECoreParams::no_dialog_header))
		            dwWindowStyle |= WS_DLGFRAME | WS_SYSMENU | WS_MINIMIZEBOX;
		    }

            SetWindowLong(m_hWnd, GWL_STYLE, dwWindowStyle);
            // When moving from fullscreen to windowed mode, it is important to
            // adjust the window size after recreating the device rather than
            // beforehand to ensure that you get the window size you want.  For
            // example, when switching from 640x480 fullscreen to windowed with
            // a 1000x600 window on a 1024x768 desktop, it is impossible to set
            // the window size to 1000x600 until after the display mode has
            // changed to 1024x768, because windows cannot be larger than the
            // desktop.

		    u32 monW, monH;
		    GetMonitorResolution(monW, monH);
		    int monX, monY;
		    GetMonitorPosition(monX, monY);

		    if (psCurrentVidMode[0] == 0 || psCurrentVidMode[1] == 0)
		        GetMonitorResolution(psCurrentVidMode[0], psCurrentVidMode[1]);
		    LONG res_width = g_screenmode == 0 ? psCurrentVidMode[0] : monW;
		    LONG res_height = g_screenmode == 0 ? psCurrentVidMode[1] : monH;

		    RECT m_rcWindowBounds;
			RECT DesktopRect;

			GetClientRect(GetDesktopWindow(), &DesktopRect);

			SetRect(&m_rcWindowBounds,
                (LONG(monW) - res_width) / 2,
                (LONG(monH) - res_height) / 2,
                (monW + res_width) / 2,
                (monH + res_height) / 2);

			SetWindowPos(m_hWnd,
                HWND_NOTOPMOST,
                monX + m_rcWindowBounds.left,
                monY + m_rcWindowBounds.top,
                (m_rcWindowBounds.right - m_rcWindowBounds.left),
                (m_rcWindowBounds.bottom - m_rcWindowBounds.top),
                SWP_SHOWWINDOW | SWP_NOCOPYBITS | SWP_DRAWFRAME);
        }
	}
	else
	{
        SetWindowLong(m_hWnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    }

    ShowCursor(FALSE);
    SetForegroundWindow(m_hWnd);
    RECT winRect;
    GetClientRect(m_hWnd, &winRect);
    MapWindowPoints(m_hWnd, nullptr, reinterpret_cast<LPPOINT>(&winRect), 2);
    ClipCursor(&winRect);
}


struct _uniq_mode
    {
	_uniq_mode(LPCSTR v): _val(v)
	{
    }

	LPCSTR _val;
	bool operator()(LPCSTR _other) { return !stricmp(_val, _other); }
};

#ifndef _EDITOR

/*
void free_render_mode_list()
{
for( int i=0; vid_quality_token[i].name; i++ )
{
xr_free					(vid_quality_token[i].name);
}
xr_free						(vid_quality_token);
vid_quality_token			= NULL;
}
*/
/*
void	fill_render_mode_list()
{
if(vid_quality_token != NULL)		return;

D3DCAPS9					caps;
CHW							_HW;
_HW.CreateD3D				();
_HW.pD3D->GetDeviceCaps		(D3DADAPTER_DEFAULT,D3DDEVTYPE_HAL,&caps);
_HW.DestroyD3D				();
u16		ps_ver_major		= u16 ( u32(u32(caps.PixelShaderVersion)&u32(0xf << 8ul))>>8 );

xr_vector<LPCSTR>			_tmp;
u32 i						= 0;
for(; i<5; ++i)
{
bool bBreakLoop = false;
switch (i)
{
case 3:		//"renderer_r2.5"
if (ps_ver_major < 3)
bBreakLoop = true;
break;
case 4:		//"renderer_r_dx10"
bBreakLoop = true;
break;
default:	;
}

if (bBreakLoop) break;

_tmp.push_back				(NULL);
LPCSTR val					= NULL;
switch (i)
{
case 0: val ="renderer_r1";			break;
case 1: val ="renderer_r2a";		break;
case 2: val ="renderer_r2";			break;
case 3: val ="renderer_r2.5";		break;
case 4: val ="renderer_r_dx10";		break; //  -)
}
_tmp.back()					= xr_strdup(val);
}
u32 _cnt								= _tmp.size()+1;
vid_quality_token						= xr_alloc<xr_token>(_cnt);

vid_quality_token[_cnt-1].id			= -1;
vid_quality_token[_cnt-1].name			= NULL;

#ifdef DEBUG
Msg("Available render modes[%d]:",_tmp.size());
#endif // DEBUG
for(u32 i=0; i<_tmp.size();++i)
{
vid_quality_token[i].id				= i;
vid_quality_token[i].name			= _tmp[i];
#ifdef DEBUG
Msg							("[%s]",_tmp[i]);
#endif // DEBUG
}
}
*/
void free_vid_mode_list()
{
	for (int i = 0; vid_mode_token[i].name; i++)
	{
        xr_free(vid_mode_token[i].name);
    }
    xr_free(vid_mode_token);
    vid_mode_token = NULL;
}

void fill_vid_mode_list(CHW* _hw)
{
	if (vid_mode_token != NULL) return;
	xr_vector<LPCSTR> _tmp;
    xr_vector<DXGI_MODE_DESC> modes;

    VERIFY(_hw->m_pOutput);

	UINT num = 0;
	DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
	UINT flags = 0;

    // Get the number of display modes available
	_hw->m_pOutput->GetDisplayModeList(format, flags, &num, 0);

    // Get the list of display modes
	modes.resize(num);
	_hw->m_pOutput->GetDisplayModeList(format, flags, &num, &modes.front());

	for (u32 i = 0; i < num; ++i)
	{
        DXGI_MODE_DESC& desc = modes[i];
		string32 str;

        if (desc.Width < 800)
            continue;

            xr_sprintf(str, sizeof(str), "%dx%d", desc.Width, desc.Height);

        if (_tmp.end() != std::find_if(_tmp.begin(), _tmp.end(), _uniq_mode(str)))
            continue;

        _tmp.push_back(NULL);
        _tmp.back() = xr_strdup(str);
    }


    //	_tmp.push_back				(NULL);
    //	_tmp.back()					= xr_strdup("1024x768");

    u32 _cnt = _tmp.size() + 1;

    vid_mode_token = xr_alloc<xr_token>(_cnt);

	vid_mode_token[_cnt - 1].id = -1;
    vid_mode_token[_cnt - 1].name = NULL;

#ifdef DEBUG
	Msg("Available video modes[%d]:",_tmp.size());
#endif // DEBUG
	for (u32 i = 0; i < _tmp.size(); ++i)
	{
		vid_mode_token[i].id = i;
        vid_mode_token[i].name = _tmp[i];
#ifdef DEBUG
		Msg							("[%s]",_tmp[i]);
#endif // DEBUG
    }

    /*	Old code
    if(vid_mode_token != NULL)		return;
    xr_vector<LPCSTR>	_tmp;
    u32 cnt = _hw->pD3D->GetAdapterModeCount	(_hw->DevAdapter, _hw->Caps.fTarget);

    u32 i;
    for(i=0; i<cnt;++i)
    {
        D3DDISPLAYMODE	Mode;
        string32		str;

        _hw->pD3D->EnumAdapterModes(_hw->DevAdapter, _hw->Caps.fTarget, i, &Mode);
        if(Mode.Width < 800)		continue;

        xr_sprintf						(str,sizeof(str),"%dx%d", Mode.Width, Mode.Height);

        if(_tmp.end() != std::find_if(_tmp.begin(), _tmp.end(), _uniq_mode(str)))
            continue;

        _tmp.push_back				(NULL);
        _tmp.back()					= xr_strdup(str);
    }

    u32 _cnt						= _tmp.size()+1;

    vid_mode_token					= xr_alloc<xr_token>(_cnt);

    vid_mode_token[_cnt-1].id			= -1;
    vid_mode_token[_cnt-1].name		= NULL;

#ifdef DEBUG
    Msg("Available video modes[%d]:",_tmp.size());
#endif // DEBUG
    for(i=0; i<_tmp.size();++i)
    {
        vid_mode_token[i].id		= i;
        vid_mode_token[i].name		= _tmp[i];
#ifdef DEBUG
        Msg							("[%s]",_tmp[i]);
#endif // DEBUG
    }
    */
}

void CHW::UpdateViews()
{
#if defined(USE_DX11)
    DXGI_SWAP_CHAIN_DESC1& sd = m_ChainDesc;
#elif defined(USE_DX10)
    DXGI_SWAP_CHAIN_DESC& sd = m_ChainDesc;
#endif
	HRESULT R;

    // Create a render target view
	//R_CHK	(pDevice->GetRenderTarget			(0,&pBaseRT));
    ID3DTexture2D* pBuffer;
	R = m_pSwapChain->GetBuffer(0, __uuidof( ID3DTexture2D), (LPVOID*)&pBuffer);
    R_CHK(R);

    R = pDevice->CreateRenderTargetView(pBuffer, NULL, &pBaseRT);
    pBuffer->Release();
    R_CHK(R);

    //	Create Depth/stencil buffer
    //	HACK: DX10: hard depth buffer format
	//R_CHK	(pDevice->GetDepthStencilSurface	(&pBaseZB));
	ID3DTexture2D* pDepthStencil = NULL;

    D3D_TEXTURE2D_DESC descDepth;
#if defined(USE_DX11)
	descDepth.Width  = sd.Width;
	descDepth.Height = sd.Height;
#elif defined(USE_DX10)
    descDepth.Width  = sd.BufferDesc.Width;
	descDepth.Height = sd.BufferDesc.Height;
#endif
	descDepth.MipLevels          = 1;
	descDepth.ArraySize          = 1;
	descDepth.Format             = DXGI_FORMAT_D24_UNORM_S8_UINT;
	descDepth.SampleDesc.Count   = 1;
    descDepth.SampleDesc.Quality = 0;
	descDepth.Usage              = D3D_USAGE_DEFAULT;
	descDepth.BindFlags          = D3D_BIND_DEPTH_STENCIL;
	descDepth.CPUAccessFlags     = 0;
    descDepth.MiscFlags          = 0;

	R = pDevice->CreateTexture2D(
            &descDepth,      // Texture desc
            NULL,            // Initial data
            &pDepthStencil); // [out] Texture

    R_CHK(R);

    //	Create Depth/stencil view
    R = pDevice->CreateDepthStencilView(pDepthStencil, NULL, &pBaseZB);
    R_CHK(R);

    pDepthStencil->Release();
}
#endif
