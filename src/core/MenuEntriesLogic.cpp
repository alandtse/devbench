#include "core/MenuEntriesLogic.h"

#include "core/GameText.h"
#include "core/ToolRegistry.h"

#include <algorithm>
#include <format>

namespace dvb::MenuEntries
{
	namespace
	{
		constexpr std::size_t kMaxNamed = 40;  // an inventory can hold hundreds; the error only has to help

		std::string EntryNames(const std::vector<List>& a_lists, std::string_view a_listPath)
		{
			std::string out;
			std::size_t count = 0;
			for (const auto& list : a_lists) {
				if (!a_listPath.empty() && list.path != a_listPath)
					continue;
				for (const auto& entry : list.entries) {
					if (++count <= kMaxNamed)
						out += std::format("{}'{}'", out.empty() ? "" : ", ", entry.text);
				}
			}
			if (count > kMaxNamed)
				out += std::format(" and {} more", count - kMaxNamed);
			return out.empty() ? "none" : out;
		}
	}

	std::string CleanText(std::string_view a_text)
	{
		constexpr std::string_view kSpace = " \t\r\n";
		const auto                 trim = [&](std::string_view a_in) {
			const auto first = a_in.find_first_not_of(kSpace);
			return first == std::string_view::npos ? std::string_view{} : a_in.substr(first, a_in.find_last_not_of(kSpace) - first + 1);
		};
		auto text = trim(a_text);
		if (text.size() > 1 && text.front() == '$')
			text.remove_prefix(1);
		return std::string(text);
	}

	Match Find(const std::vector<List>& a_lists, std::string_view a_text, std::string_view a_listPath, int a_index)
	{
		const auto         wanted = CleanText(a_text);
		std::vector<Match> matches;
		for (std::size_t l = 0; l < a_lists.size(); ++l) {
			if (!a_listPath.empty() && a_lists[l].path != a_listPath)
				continue;
			for (std::size_t i = 0; i < a_lists[l].entries.size(); ++i)
				if ((a_index < 0 || a_lists[l].entries[i].index == a_index) && SameFileName(a_lists[l].entries[i].text, wanted))
					matches.push_back({ l, i });
		}
		if (std::ranges::any_of(matches, [&](const Match& a_match) { return a_lists[a_match.list].focused; }))
			std::erase_if(matches, [&](const Match& a_match) { return !a_lists[a_match.list].focused; });
		if (matches.empty())
			throw ToolError(404, std::format("no entry '{}'; entries: {}", wanted, EntryNames(a_lists, a_listPath)));
		if (matches.size() > 1) {
			std::string where;
			for (std::size_t m = 0; m < matches.size() && m < kMaxNamed; ++m)
				where += std::format("{}{} index {}", m ? ", " : "", a_lists[matches[m].list].path, a_lists[matches[m].list].entries[matches[m].entry].index);
			throw ToolError(409, std::format("'{}' matches {} entries; add 'list' or 'index': {}", wanted, matches.size(), where));
		}
		const auto& list = a_lists[matches[0].list];
		if (!list.entries[matches[0].entry].enabled)
			throw ToolError(409, std::format("'{}' is greyed out", wanted));
		if (!list.acceptsInput)
			throw ToolError(409, std::format("'{}' cannot be chosen: its list takes no presses right now", wanted));
		return matches[0];
	}
}
