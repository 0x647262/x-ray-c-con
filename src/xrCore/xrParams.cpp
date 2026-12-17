#include "stdafx.h"
#include "xrParams.h"

#include <magic_enum/magic_enum.hpp>
#include <cctype>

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
		// -vkvalidate is the Vulkan spelling of the validation switch: the same bit as -dxgi-dbg.
		else if (Command == "dxgi-dbg" || Command == "vkvalidate") Command = "dxgi_dbg";
		// -vkdebug is the Vulkan spelling of the renderer telemetry switch: the same bit as -dxdebug.
		else if (Command == "vkdebug") Command = "dxdebug";

		auto EnumData = magic_enum::enum_cast<ECoreParams>(Command);
		if (EnumData.has_value())
		{
			Core.ParamsData.set(EnumData.value(), true);
		}
	}
}