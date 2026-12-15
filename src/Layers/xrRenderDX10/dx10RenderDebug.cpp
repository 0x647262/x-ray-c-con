#include "stdafx.h"
#pragma hdrstop
#include "../xrRender/RenderDebug.h"

#if defined(USE_DX11)

//	ID3D11InfoQueue -> RenderDebug::Census() bridge.
//
//	Only ever attached when -dxvalidate was given AND the device was actually
//	created with D3D11_CREATE_DEVICE_DEBUG (CHW::CreateDevice falls back to a
//	plain device when the debug layer is unavailable, and then there is no queue
//	to ask for). Everything here runs on the render thread.
namespace RenderDebug
{
	static ID3D11InfoQueue* s_queue = nullptr;
	static bool s_debug_layer = false;
	static bool s_filter_pushed = false;

	//	Bound on the work one frame can be asked to do after a message storm.
	static constexpr UINT64 kMaxDrainPerCall = 256;

	static LPCSTR CategoryName(D3D11_MESSAGE_CATEGORY category)
	{
		switch (category)
		{
		case D3D11_MESSAGE_CATEGORY_APPLICATION_DEFINED: return "application";
		case D3D11_MESSAGE_CATEGORY_MISCELLANEOUS: return "misc";
		case D3D11_MESSAGE_CATEGORY_INITIALIZATION: return "init";
		case D3D11_MESSAGE_CATEGORY_CLEANUP: return "cleanup";
		case D3D11_MESSAGE_CATEGORY_COMPILATION: return "compilation";
		case D3D11_MESSAGE_CATEGORY_STATE_CREATION: return "state_creation";
		case D3D11_MESSAGE_CATEGORY_STATE_SETTING: return "state_setting";
		case D3D11_MESSAGE_CATEGORY_STATE_GETTING: return "state_getting";
		case D3D11_MESSAGE_CATEGORY_RESOURCE_MANIPULATION: return "resource";
		case D3D11_MESSAGE_CATEGORY_EXECUTION: return "execution";
		case D3D11_MESSAGE_CATEGORY_SHADER: return "shader";
		default: return "other";
		}
	}

	void AttachInfoQueue(ID3D11Device* device, bool debug_layer_active)
	{
		s_debug_layer = debug_layer_active;
		ReleaseInfoQueue();
		if (!device || !debug_layer_active || !ValidationEnabled())
			return;

		ID3D11InfoQueue* queue = nullptr;
		if (FAILED(device->QueryInterface(__uuidof(ID3D11InfoQueue), (void**)&queue)) || !queue)
		{
			Log(ELogCategory::Validation, ELogSeverity::Warning, ERendererLogVisibility::PreferDedicated,
				"ID3D11InfoQueue unavailable on the debug device: validation messages stay in the debugger output only");
			return;
		}

		//	Corruption, error and warning are what the census is for; info and
		//	message-level chatter (every state set, every live object) is dropped
		//	at storage so it never costs a copy.
		D3D11_MESSAGE_SEVERITY deny[] = { D3D11_MESSAGE_SEVERITY_INFO, D3D11_MESSAGE_SEVERITY_MESSAGE };
		D3D11_INFO_QUEUE_FILTER filter = {};
		filter.DenyList.NumSeverities = _countof(deny);
		filter.DenyList.pSeverityList = deny;
		s_filter_pushed = SUCCEEDED(queue->PushStorageFilter(&filter));

		s_queue = queue;
		Log(ELogCategory::Validation, ELogSeverity::Info, ERendererLogVisibility::PreferDedicated,
			"ID3D11InfoQueue attached: corruption/error/warning drained per frame (timing not representative)");
	}

	void ReattachInfoQueue(ID3D11Device* device)
	{
		AttachInfoQueue(device, s_debug_layer);
	}

	void DrainInfoQueue()
	{
		ID3D11InfoQueue* queue = s_queue;
		if (!queue)
			return;

		static u32 s_last_report_ms = 0;
		if (Throttled(s_last_report_ms, 10000))
			Census().Report(false);

		const UINT64 stored = queue->GetNumStoredMessages();
		if (!stored)
			return;

		static xr_vector<char> s_buffer;
		const UINT64 count = stored < kMaxDrainPerCall ? stored : kMaxDrainPerCall;
		for (UINT64 i = 0; i < count; ++i)
		{
			SIZE_T length = 0;
			if (FAILED(queue->GetMessage(i, nullptr, &length)) || !length)
				continue;
			if (s_buffer.size() < length)
				s_buffer.resize(length);
			D3D11_MESSAGE* message = reinterpret_cast<D3D11_MESSAGE*>(s_buffer.data());
			if (FAILED(queue->GetMessage(i, message, &length)))
				continue;

			Census().Note(static_cast<ValidationCensus::Bucket>(message->Severity),
				static_cast<u32>(message->ID), CategoryName(message->Category), message->pDescription);
		}

		if (stored > count)
			Census().Note(ValidationCensus::Warning, 0xFFFFFFFFu, "census",
				"validation message storm: more than 256 messages in one drain, the rest were discarded");

		queue->ClearStoredMessages();
	}

	void ReleaseInfoQueue()
	{
		if (!s_queue)
			return;
		DrainInfoQueue();
		//	The filter lives on the device's queue, not on this interface pointer:
		//	pop it or every re-attach stacks another one.
		if (s_filter_pushed)
			s_queue->PopStorageFilter();
		s_filter_pushed = false;
		_RELEASE(s_queue);
	}
}

#endif
