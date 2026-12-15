#include "stdafx.h"
#include "xrParams.h"

#include <magic_enum/magic_enum.hpp>
#include <cctype>

XRCORE_API bool g_vkdebug_deprecated_used = false;

void xrParams::LoadParams()
{
	xr_string CommandLine = Core.Params;
	auto CommandList = CommandLine.Split(' ');

	for (auto& Command : CommandList)
	{
		if (!Command.StartWith("-"))
			continue;

		// Flags are case-insensitive (commandline.txt is hand written).
		for (char& c : Command)
			c = (char)std::tolower((unsigned char)c);

		// Strip every leading dash so "-flag" and "--flag" both match.
		Command.erase(0, Command.find_first_not_of('-'));
		if (Command.empty())
			continue;

		// Special handle for some commands
		if (Command == "60hz") Command = "_60hz";
		else if (Command == "dxgi-old") Command = "dxgi_old";
		else if (Command == "gpu-markers") Command = "gpu_markers";
		else if (Command == "dxvalidate" || Command == "dxgi-dbg" || Command == "dxgi_dbg")
		{
			// One switch, historically spelled several ways: the D3D debug
			// layer is requested through either slot, so set both.
			Core.ParamsData.set(ECoreParams::dxvalidate, true);
			Core.ParamsData.set(ECoreParams::dxgi_dbg, true);
			continue;
		}
		// Deprecated Vulkan spellings: aliases of the unified renderer flags.
		// ECoreParams::vkdebug / vkvalidate have no readers any more.
		else if (Command == "vkdebug")
		{
			g_vkdebug_deprecated_used = true;
			Core.ParamsData.set(ECoreParams::dxdebug, true);
			continue;
		}
		else if (Command == "vkvalidate")
		{
			Core.ParamsData.set(ECoreParams::dxvalidate, true);
			Core.ParamsData.set(ECoreParams::dxgi_dbg, true);
			continue;
		}

		auto EnumData = magic_enum::enum_cast<ECoreParams>(Command);
		if (EnumData.has_value())
		{
			Core.ParamsData.set(EnumData.value(), true);
		}
	}
}