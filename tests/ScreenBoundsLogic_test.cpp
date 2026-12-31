// Where a reference's box lands on the picture, for inspect kind=refs onScreen.

#include "test_framework.h"

#include <array>
#include <cmath>

#include "core/ScreenBoundsLogic.h"

using namespace dvb::ScreenBounds;

namespace
{
	// At the origin, looking along +Y, 90 degrees both ways.
	constexpr WorldToCam          kCamera{ { { 1, 0, 0, 0 }, { 0, 0, 1, 0 }, { 0, 1, 0, 0 }, { 0, 1, 0, 0 } } };
	constexpr std::array<Vec3, 3> kUpright{ { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };

	std::array<Vec3, 8> Cube(float a_x, float a_y, float a_z, float a_scale = 1.0f)
	{
		return Corners({ -10, -10, -10 }, { 10, 10, 10 }, kUpright, a_scale, { a_x, a_y, a_z });
	}

	bool Near(double a, double b) { return std::fabs(a - b) <= 1e-6; }
}

TEST_CASE("a box straight ahead sits in the middle of the picture")
{
	const auto s = Project(kCamera, Cube(0, 110, 0));
	CHECK(s.has_value());
	CHECK(Near(s->min[0], 0.45));
	CHECK(Near(s->max[0], 0.55));
	CHECK(Near(s->min[1], 0.45));
	CHECK(Near(s->max[1], 0.55));
	CHECK(Near(s->nearest, 100));
	CHECK(Near(Share(*s), 0.01));
}

TEST_CASE("right of the view is right on the picture, above it is towards the top")
{
	const auto s = Project(kCamera, Cube(50, 110, 50));
	CHECK(s.has_value());
	CHECK(s->min[0] > 0.5);
	CHECK(s->max[1] < 0.5);
}

TEST_CASE("the scale of a reference makes its box larger")
{
	const auto s = Project(kCamera, Cube(0, 120, 0, 2.0f));
	CHECK(s.has_value());
	CHECK(Near(s->max[0] - s->min[0], 0.2));
}

TEST_CASE("a quarter turn swaps the sides of a box")
{
	constexpr std::array<Vec3, 3> quarter{ { { 0, 1, 0 }, { -1, 0, 0 }, { 0, 0, 1 } } };
	const auto                    s = Project(kCamera, Corners({ -1, -40, -1 }, { 1, 40, 1 }, quarter, 1.0f, { 0, 101, 0 }));
	CHECK(s.has_value());
	CHECK(Near(s->max[0] - s->min[0], 0.4));
}

TEST_CASE("a box behind the camera is nowhere on the picture")
{
	CHECK(!Project(kCamera, Cube(0, -110, 0)).has_value());
}

TEST_CASE("what is less than 1 unit in front of the camera is cut off")
{
	const auto plane = [](float a_depth) { return Project(kCamera, Corners({ -0.1f, 0, -0.1f }, { 0.1f, 0, 0.1f }, kUpright, 1.0f, { 0, a_depth, 0 })); };
	CHECK(!plane(0.5f).has_value());
	CHECK(plane(1.0f).has_value());
	CHECK(Near(Project(kCamera, Cube(0, 0, 0))->nearest, 1));
}

TEST_CASE("a box round the camera covers the whole picture")
{
	const auto s = Project(kCamera, Cube(0, 0, 0));
	CHECK(s.has_value());
	CHECK(Near(Share(*s), 1.0));
}

TEST_CASE("a box beside the picture has no share of it, one across its edge has its inner part")
{
	const auto beside = Project(kCamera, Cube(400, 110, 0));
	CHECK(beside.has_value());
	CHECK(!InFrame(*beside));
	CHECK(Share(*beside) == 0.0);
	const auto across = Project(kCamera, Corners({ -10, 0, -10 }, { 10, 0, 10 }, kUpright, 1.0f, { 100, 100, 0 }));
	CHECK(across.has_value());
	CHECK(InFrame(*across));
	CHECK(Near(Share(*across), 0.05 * 0.1));
}

TEST_CASE("a plane seen from its thin side is in the frame without covering any of it")
{
	const auto s = Project(kCamera, Corners({ 0, 0, -10 }, { 0, 10, 10 }, kUpright, 1.0f, { 0, 100, 0 }));
	CHECK(s.has_value());
	CHECK(InFrame(*s));
	CHECK(Share(*s) == 0.0);
}
