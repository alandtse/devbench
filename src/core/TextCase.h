#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

// Text compared without regard to case, byte by byte: for identifiers, paths and names, not for prose.
// Windows file names go through SameFileName (GameText.h), which folds every script.
namespace dvb
{
	[[nodiscard]] inline char ToLower(char a_char) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_char))); }

	[[nodiscard]] inline std::string ToLower(std::string_view a_text)
	{
		std::string out(a_text);
		for (char& c : out)
			c = ToLower(c);
		return out;
	}

	[[nodiscard]] inline bool EqualsNoCase(std::string_view a_left, std::string_view a_right)
	{
		return std::ranges::equal(a_left, a_right, [](char l, char r) { return ToLower(l) == ToLower(r); });
	}

	/// An empty needle is in every text.
	[[nodiscard]] inline bool ContainsNoCase(std::string_view a_text, std::string_view a_needle)
	{
		return a_needle.empty() || !std::ranges::search(a_text, a_needle, [](char l, char r) { return ToLower(l) == ToLower(r); }).empty();
	}

	[[nodiscard]] inline bool StartsWithNoCase(std::string_view a_text, std::string_view a_prefix)
	{
		return a_text.size() >= a_prefix.size() && EqualsNoCase(a_text.substr(0, a_prefix.size()), a_prefix);
	}

	[[nodiscard]] inline bool EndsWithNoCase(std::string_view a_text, std::string_view a_suffix)
	{
		return a_text.size() >= a_suffix.size() && EqualsNoCase(a_text.substr(a_text.size() - a_suffix.size()), a_suffix);
	}
}
