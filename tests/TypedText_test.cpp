#include "core/TypedText.h"

#include "test_framework.h"

#include <string>

using dvb::kMaximumTypeUnits;
using dvb::ToolError;
using dvb::TypedUnits;

namespace
{
	int Refusal(const std::string& a_text)
	{
		try {
			(void)TypedUnits(a_text);
		} catch (const ToolError& e) {
			return e.code;
		}
		return 0;
	}
}

TEST_CASE("typed text becomes one unit a character, two past the basic plane")
{
	CHECK(TypedUnits("cold, dim") == L"cold, dim");
	CHECK(TypedUnits("\xC3\xBC") == L"\u00FC");
	CHECK(TypedUnits("\xF0\x9F\x94\xA5").size() == 2);
}

TEST_CASE("typed text that cannot be sent is refused whole")
{
	const auto most = static_cast<std::size_t>(kMaximumTypeUnits);
	CHECK(Refusal("") == 400);
	CHECK(Refusal("\xFF") == 400);
	CHECK(Refusal(std::string(most + 1, 'a')) == 400);
	CHECK(Refusal(std::string(most, 'a')) == 0);
}
