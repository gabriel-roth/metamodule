#pragma once
#include <array>
#include <string_view>

namespace MetaModule
{

// Names of the console commands that the M4 passes on to CpuTools on the A7
struct CpuToolNames {
	static constexpr std::array<std::string_view, 15> names{
		"tools", "info",  "cpu",  "bench", "prof", "render",  "params",  "set",
		"list",  "audio", "play", "stop",  "mem",  "plugins", "balance",
	};

	// Case-insensitive. b must be lower-case
	static constexpr bool equals(std::string_view a, std::string_view b) {
		if (a.size() != b.size())
			return false;
		for (size_t i = 0; i < a.size(); i++) {
			auto c = a[i] >= 'A' && a[i] <= 'Z' ? char(a[i] + 32) : a[i];
			if (c != b[i])
				return false;
		}
		return true;
	}

	static constexpr bool is_cpu_tool(std::string_view cmd) {
		for (auto name : names) {
			if (equals(cmd, name))
				return true;
		}
		return false;
	}
};

} // namespace MetaModule
