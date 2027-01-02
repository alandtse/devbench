#include "test_framework.h"

#include "core/MenuEntriesLogic.h"
#include "core/ToolRegistry.h"

using namespace dvb::MenuEntries;

namespace
{
	std::vector<List> Journal()
	{
		return {
			{ "_root.main", 0, false, true, { { 0, "Save", false }, { 1, "Load" }, { 2, "Quit" } } },
			{ "_root.saves", -1, false, true, { { 3, "Whiterun" }, { 7, "Whiterun" }, { 8, "Load" } } },
			{ "_root.busy", -1, false, false, { { 0, "Wait here" } } },
		};
	}

	int CodeOf(std::string_view a_text, std::string_view a_list = {}, int a_index = -1)
	{
		try {
			Find(Journal(), a_text, a_list, a_index);
		} catch (const dvb::ToolError& e) {
			return e.code;
		}
		return 0;
	}
}

TEST_CASE("menu entry text loses its translation mark and outer white space")
{
	CHECK(CleanText("$Quit") == "Quit");
	CHECK(CleanText("  $New Game \r\n") == "New Game");
	CHECK(CleanText("$") == "$");
	CHECK(CleanText("Costs $5") == "Costs $5");
	CHECK(CleanText(" \t").empty());
}

TEST_CASE("a menu entry is found by its whole text in any case")
{
	const auto quit = Find(Journal(), "$QUIT", {}, -1);
	CHECK(quit.list == 0u);
	CHECK(quit.entry == 2u);
	CHECK(CodeOf("Qui") == 404);
	CHECK(CodeOf("") == 404);
	const std::vector<List> accents{ { "a", 0, false, true, { { 0,
																"\xC3\x89p\xC3\xA9"
																"e" } } } };
	CHECK(Find(accents,
			  "\xC3\xA9p\xC3\xA9"
			  "E",
			  {}, -1)
			  .entry == 0u);
}

TEST_CASE("a menu entry text that several entries share is refused until it is narrowed down")
{
	CHECK(CodeOf("Load") == 409);
	CHECK(Find(Journal(), "Load", "_root.saves", -1).entry == 2u);
	CHECK(CodeOf("Whiterun", "_root.saves") == 409);
	CHECK(Find(Journal(), "Whiterun", "_root.saves", 7).entry == 1u);
	CHECK(CodeOf("Whiterun", "_root.saves", 1) == 404);
	CHECK(CodeOf("Load", "_root.nowhere") == 404);
}

TEST_CASE("of lists that share an entry text the focused one is meant")
{
	auto lists = Journal();
	lists[1].focused = true;
	CHECK(Find(lists, "Load", {}, -1).list == 1u);
	CHECK(Find(lists, "Load", "_root.main", -1).list == 0u);
	CHECK(Find(lists, "Quit", {}, -1).list == 0u);
}

TEST_CASE("a greyed-out menu entry or one in a list that takes no input is refused")
{
	CHECK(CodeOf("Save") == 409);
	CHECK(CodeOf("Wait here") == 409);
}
