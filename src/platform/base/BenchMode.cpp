#include <Neoeter/Platform/Base/StdAfx.h>
#include <Neoeter/Platform/Base/BenchMode.h>

#include <cstdlib>
#include <string>

namespace Neoeter::Bench
{
	namespace
	{
		// Same explicit parsing contract as the client switches: only
		// "1", "true", "yes" and "on" (case-insensitive, full ASCII whitespace
		// set trimmed) are ON; unset, empty and anything else are OFF.
		const char* const kAsciiWhitespace = " \t\r\n\v\f";

		// 0 = not read yet, 1 = latched off, 2 = latched on.
		int gs_latched = 0;
		bool gs_noLimit = false;
	}

	bool ParseEnvSwitch(const char* value)
	{
		if (value == nullptr)
			return false;
		std::string text(value);
		const std::size_t first = text.find_first_not_of(kAsciiWhitespace);
		if (first == std::string::npos)
			return false;
		const std::size_t last = text.find_last_not_of(kAsciiWhitespace);
		text = text.substr(first, last - first + 1);
		for (std::size_t i = 0; i < text.size(); ++i)
		{
			const char c = text[i];
			if (c >= 'A' && c <= 'Z')
				text[i] = static_cast<char>(c - 'A' + 'a');
		}
		return text == "1" || text == "true" || text == "yes" || text == "on";
	}

	bool NoLimit()
	{
		if (gs_latched == 0)
		{
			gs_noLimit = ParseEnvSwitch(std::getenv("OPENMT2_BENCH_NOLIMIT"));
			gs_latched = gs_noLimit ? 2 : 1;
		}
		return gs_noLimit;
	}
}
