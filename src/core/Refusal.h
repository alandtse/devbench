#pragma once

#include <string_view>

namespace dvb
{
	/// Why a request is refused, with its HTTP status; status 0 allows it.
	struct Refusal
	{
		int              status = 0;
		std::string_view why;
	};
}
