#include "test_framework.h"

#include "core/RoundLogic.h"

#include <cmath>

using namespace dvb;

TEST_CASE("values round to the requested decimal places, half away from zero")
{
	CHECK(RoundTo<2>(1.005) == std::round(1.005 * 100.0) / 100.0);
	CHECK(RoundTo<2>(-1.236) == -1.24);
	CHECK(RoundTo<4>(0.12345) == std::round(0.12345 * 10000.0) / 10000.0);
	CHECK(RoundTo<0>(2.5) == 3.0);
	CHECK(RoundTo<2>(0.0) == 0.0);
}
