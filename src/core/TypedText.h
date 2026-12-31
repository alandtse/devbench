#pragma once

#include "core/ToolRegistry.h"

#include <format>
#include <string>
#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>

namespace dvb
{
	/// The most UTF-16 units one keyboard `type` sends.
	inline constexpr int kMaximumTypeUnits = 1024;

	/// The text of a keyboard `type` as UTF-16 units, one per typed character event. Throws 400 for text it cannot send.
	inline std::wstring TypedUnits(std::string_view a_utf8)
	{
		if (a_utf8.empty())
			throw ToolError(400, "keyboard type needs non-empty 'text'");
		const int units = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, a_utf8.data(), static_cast<int>(a_utf8.size()), nullptr, 0);
		if (units <= 0)
			throw ToolError(400, "keyboard type: 'text' is not valid UTF-8");
		if (units > kMaximumTypeUnits)
			throw ToolError(400, std::format("keyboard type: 'text' is {} UTF-16 units, over the {} allowed", units, kMaximumTypeUnits));
		std::wstring wide(static_cast<std::size_t>(units), L'\0');
		::MultiByteToWideChar(CP_UTF8, 0, a_utf8.data(), static_cast<int>(a_utf8.size()), wide.data(), units);
		return wide;
	}
}
