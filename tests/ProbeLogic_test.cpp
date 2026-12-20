#include "test_framework.h"

#include "core/ProbeLogic.h"

#include <cmath>
#include <limits>
#include <stdexcept>

using namespace dvb::ProbeLogic;
using dvb::json;

namespace
{
	constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

	Ring MakeRing(std::size_t a_capacity)
	{
		return Ring({ "a.x", "b" }, a_capacity);
	}
}

TEST_CASE("probe: names")
{
	CHECK(ValidName("openshaders.grass.flutter.p0"));
	CHECK(ValidName("a:b-c_d"));
	CHECK(!ValidName(""));
	CHECK(!ValidName("has space"));
	CHECK(!ValidName("comma,name"));
	CHECK(!ValidName("x.srcFrame"));  // would collide with the generated source-column label
	CHECK(ValidName("x.srcFrames"));
	CHECK(!ValidName(std::string(kMaxNameLength + 1, 'a')));
	CHECK(ValidName(std::string(kMaxNameLength, 'a')));
}

TEST_CASE("probe: a ring keeps the newest rows and counts the dropped")
{
	auto ring = MakeRing(3);
	for (int f = 10; f < 15; ++f)
		CHECK(ring.Push(f, f * 16.0, { { 1.0f, f }, { 2.0f, f } }));
	CHECK(ring.Size() == 3);
	CHECK(ring.Dropped() == 2);
	const auto rows = ring.Rows(std::nullopt, 0);
	CHECK(rows.front().frame == 12);
	CHECK(rows.back().frame == 14);
}

TEST_CASE("probe: a repeated or earlier frame is ignored")
{
	auto ring = MakeRing(8);
	CHECK(ring.Push(5, 0.0, {}));
	CHECK(!ring.Push(5, 1.0, {}));
	CHECK(!ring.Push(4, 2.0, {}));
	CHECK(ring.Size() == 1);
}

TEST_CASE("probe: skipped frames are counted, not hidden")
{
	auto ring = MakeRing(8);
	ring.Push(1, 0.0, {});
	ring.Push(2, 0.0, {});
	ring.Push(6, 0.0, {});  // 3, 4, 5 passed
	CHECK(ring.MissedFrames() == 3);
}

TEST_CASE("probe: a short row is padded with missing cells")
{
	auto ring = MakeRing(4);
	ring.Push(1, 0.0, { { 1.5f, 1 } });
	const auto row = ring.Rows(std::nullopt, 0).front();
	CHECK(row.cells.size() == 2);
	CHECK(std::isnan(row.cells[1].value));
	CHECK(row.cells[1].sourceFrame == -1);
}

TEST_CASE("probe: reading since a frame and with a limit")
{
	auto ring = MakeRing(8);
	for (int f = 1; f <= 6; ++f)
		ring.Push(f, f, {});
	CHECK(ring.Rows(3, 0).size() == 3);
	CHECK(ring.Rows(3, 0).front().frame == 4);
	CHECK(ring.Rows(std::nullopt, 2).size() == 2);
	CHECK(ring.Rows(6, 0).empty());
}

TEST_CASE("probe: clear resets the counters and accepts an earlier frame")
{
	auto ring = MakeRing(2);
	ring.Push(1, 0.0, {});
	ring.Push(2, 0.0, {});
	ring.Push(9, 0.0, {});
	ring.Clear();
	CHECK(ring.Size() == 0);
	CHECK(ring.Dropped() == 0);
	CHECK(ring.MissedFrames() == 0);
	CHECK(ring.Push(1, 0.0, {}));
}

TEST_CASE("probe: csv leaves a missing value empty")
{
	auto ring = MakeRing(4);
	ring.Push(1, 16.5, { { 0.25f, 1 }, { kNaN, -1 } });
	ring.Push(2, 33.0, { { 0.5f, 1 }, { 3.0f, 2 } });
	const auto rows = ring.Rows(std::nullopt, 0);
	CHECK(ToCsv(ring.Names(), rows, false) == "frame,gameMs,a.x,b\n1,16.5,0.25,\n2,33,0.5,3\n");
	CHECK(ToCsv(ring.Names(), rows, true) == "frame,gameMs,a.x,a.x.srcFrame,b,b.srcFrame\n1,16.5,0.25,1,,\n2,33,0.5,1,3,2\n");
}

TEST_CASE("probe: json uses null for a missing value")
{
	auto ring = MakeRing(4);
	ring.Push(1, 16.5, { { 0.25f, 1 }, { kNaN, -1 } });
	const json out = ToJson(ring.Names(), ring.Rows(std::nullopt, 0), false);
	CHECK(out["columns"] == json::array({ "frame", "gameMs", "a.x", "b" }));
	CHECK(out["rows"][0][0] == 1);
	CHECK(out["rows"][0][2] == 0.25);
	CHECK(out["rows"][0][3].is_null());
}

TEST_CASE("probe: integer arguments are range checked, never narrowed")
{
	constexpr auto top = static_cast<std::int64_t>(kMaxFrames);
	CHECK(ParseIntegerArgument(json::object(), "frames", 3600, 1, top) == 3600);
	CHECK(ParseIntegerArgument(json{ { "frames", nullptr } }, "frames", 3600, 1, top) == 3600);
	CHECK(ParseIntegerArgument(json{ { "frames", 120 } }, "frames", 3600, 1, top) == 120);
	CHECK(ParseIntegerArgument(json{ { "frames", top } }, "frames", 3600, 1, top) == top);
	CHECK(ParseIntegerArgument(json{ { "limit", 0 } }, "limit", 0, 0, top) == 0);

	const auto refused = [&](const json& a_value, std::int64_t a_min) {
		try {
			(void)ParseIntegerArgument(json{ { "n", a_value } }, "n", a_min, a_min, top);
		} catch (const std::invalid_argument&) {
			return true;
		}
		return false;
	};
	CHECK(refused(0, 1));
	CHECK(refused(top + 1, 1));
	CHECK(refused("many", 1));
	CHECK(refused(1.5, 1));
	CHECK(refused(-0.5, 0));
	CHECK(refused(-1, 0));
	CHECK(refused(4294967296LL, 0));
}
