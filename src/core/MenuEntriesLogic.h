#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

// The entries of an open menu's lists as plain data, and which one a text means.
namespace dvb::MenuEntries
{
	struct Entry
	{
		int         index = 0;  ///< position in the menu's own list, which also holds entries a filter hides
		std::string text;
		bool        enabled = true;
	};

	struct List
	{
		std::string        path;                 ///< dotted path from _root, usable with the `gfx` tool; "buttons" for a message box
		int                selected = -1;        ///< -1 = nothing selected
		bool               focused = false;      ///< the list the menu sends key presses to
		bool               acceptsInput = true;  ///< false while the menu itself ignores presses on this list
		std::vector<Entry> entries;
	};

	struct Match
	{
		std::size_t list = 0;
		std::size_t entry = 0;
	};

	/// An entry's text without the '$' that marks a translation key and without surrounding white space.
	std::string CleanText(std::string_view a_text);

	/// The one entry whose whole text is a_text, ignoring case. a_listPath (empty = every list) and a_index (an Entry::index, -1 = any)
	/// narrow the search, and of matches in several lists the focused list's counts. Throws ToolError: 404 when nothing
	/// matches, 409 when several do, or the entry is greyed out or its list takes no input.
	Match Find(const std::vector<List>& a_lists, std::string_view a_text, std::string_view a_listPath, int a_index);
}
