// Which triangles of a view are nearest to the camera, for inspect kind=assets.

#include "test_framework.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <vector>

#include "core/CoverageLogic.h"

using namespace dvb::Coverage;

namespace
{
	// At the origin, looking along +Y with +Z up, 90 degrees both ways.
	constexpr WorldToCam                   kCamera{ { { 1, 0, 0, 0 }, { 0, 0, 1, 0 }, { 0, 1, 0, 0 }, { 0, 1, 0, 0 } } };
	constexpr std::array<std::uint16_t, 6> kQuad{ 0, 1, 2, 0, 2, 3 };
	constexpr std::array<std::uint16_t, 6> kQuadFromBehind{ 2, 1, 0, 3, 2, 0 };
	constexpr std::size_t                  kSide = 20;
	constexpr std::uint32_t                kAll = kSide * kSide;

	// Faces the camera at depth a_y, counterclockwise as seen.
	std::vector<Vec3> Wall(float a_y, float a_x0, float a_x1, float a_z0, float a_z1)
	{
		return { { a_x0, a_y, a_z0 }, { a_x1, a_y, a_z0 }, { a_x1, a_y, a_z1 }, { a_x0, a_y, a_z1 } };
	}

	std::vector<Vec3> Filling(float a_y) { return Wall(a_y, -a_y, a_y, -a_y, a_y); }
	std::vector<Vec3> LeftHalf(float a_y) { return Wall(a_y, -a_y, 0, -a_y, a_y); }

	struct Item
	{
		Surface                    surface;
		std::vector<Vec3>          points;
		std::vector<std::uint16_t> indices{ kQuad.begin(), kQuad.end() };
	};

	Picture Take(const std::vector<Item>& a_items, std::size_t a_shapes, std::size_t a_objects)
	{
		Picture picture(kCamera, kSide, kSide, a_shapes, a_objects);
		for (const auto& i : a_items)
			picture.Draw(i.surface, i.points, i.indices);
		picture.Settle();
		for (const auto& i : a_items)
			picture.Overlay(i.surface, i.points, i.indices);
		picture.Finish();
		return picture;
	}

	bool Near(double a, double b) { return std::fabs(a - b) <= 1e-6; }
}

TEST_CASE("coverage: a wall that fills the view covers every sample once, seam included")
{
	const auto p = Take({ { { 0, 0 }, Filling(10) } }, 1, 1);
	CHECK(p.Shapes()[0].drawn == kAll);
	CHECK(p.Shapes()[0].visible == kAll);
	CHECK(p.SolidSamples() == kAll);
	CHECK(Near(p.Shapes()[0].screen->min[0], 0));
	CHECK(Near(p.Shapes()[0].screen->max[1], 1));
	CHECK(Near(p.Shapes()[0].screen->nearest, 10));
}

TEST_CASE("coverage: left and up on the picture are left and up in the world")
{
	const auto p = Take({ { { 0, 0 }, Wall(10, -10, 0, 0, 10) } }, 1, 1);
	CHECK(p.Nearest()[0] == 0);
	CHECK(p.Nearest()[kSide - 1] == Picture::kNothing);
	CHECK(p.Nearest()[kAll - 1] == Picture::kNothing);
	CHECK(p.Shapes()[0].visible == kAll / 4);
}

TEST_CASE("coverage: a solid wall hides what is behind it, in either order")
{
	const Item near{ { 0, 0 }, Filling(10) };
	const Item far{ { 1, 1 }, Filling(20) };
	for (const auto& order : { std::vector{ near, far }, std::vector{ far, near } }) {
		const auto p = Take(order, 2, 2);
		CHECK(p.Shapes()[0].visible == kAll);
		CHECK(p.Shapes()[1].drawn == kAll);
		CHECK(p.Shapes()[1].visible == 0);
	}
}

TEST_CASE("coverage: half hidden leaves half")
{
	const auto p = Take({ { { 0, 0 }, LeftHalf(10) }, { { 1, 1 }, Filling(20) } }, 2, 2);
	CHECK(p.Shapes()[1].drawn == kAll);
	CHECK(p.Shapes()[1].visible == kAll / 2);
}

TEST_CASE("coverage: a see-through surface hides nothing and is reported in front")
{
	const auto p = Take({ { { 0, 0, Layer::kSeeThrough }, LeftHalf(10) }, { { 1, 1 }, Filling(20) } }, 2, 2);
	CHECK(p.Shapes()[0].visible == kAll / 2);
	CHECK(p.Shapes()[1].visible == kAll);
	CHECK(p.Shapes()[1].behindSeeThrough == kAll / 2);
}

TEST_CASE("coverage: a see-through surface behind a solid one is hidden")
{
	const auto p = Take({ { { 0, 0, Layer::kSeeThrough }, Filling(20) }, { { 1, 1 }, Filling(10) } }, 2, 2);
	CHECK(p.Shapes()[0].drawn == kAll);
	CHECK(p.Shapes()[0].visible == 0);
	CHECK(p.Shapes()[1].behindSeeThrough == 0);
}

TEST_CASE("coverage: an overlay on the very surface it covers is seen and veils nothing")
{
	const auto p = Take({ { { 0, 0 }, Filling(10) }, { { 1, 1, Layer::kOverlay }, Filling(10) } }, 2, 2);
	CHECK(p.Shapes()[1].visible == kAll);
	CHECK(p.Shapes()[0].behindSeeThrough == 0);
}

TEST_CASE("coverage: an object counts a sample once however many of its shapes are there")
{
	const auto p = Take({ { { 0, 0 }, Filling(20) }, { { 1, 0 }, LeftHalf(10) }, { { 2, 0, Layer::kSeeThrough }, Filling(5) }, { { 3, 0, Layer::kSeeThrough }, Filling(4) } }, 4, 1);
	CHECK(p.Objects()[0].drawn == kAll);
	CHECK(p.Objects()[0].visible == kAll);
	CHECK(p.Shapes()[0].visible == kAll / 2);
	CHECK(p.Shapes()[2].visible == kAll);
}

TEST_CASE("coverage: the back of a one-sided surface is not drawn")
{
	const std::vector<std::uint16_t> back(kQuadFromBehind.begin(), kQuadFromBehind.end());
	Surface                          surface{ 0, 0 };
	CHECK(Take({ { surface, Filling(10), back } }, 1, 1).Shapes()[0].drawn == 0);
	surface.twoSided = true;
	CHECK(Take({ { surface, Filling(10), back } }, 1, 1).Shapes()[0].drawn == kAll);
}

TEST_CASE("coverage: ground that runs under the camera is cut at the near plane, not dropped")
{
	// 5 below the eye, from behind it to far ahead: it fills the lower half of the picture.
	const auto p = Take({ { { 0, 0 }, { { -9000, -500, -5 }, { 9000, -500, -5 }, { 9000, 9000, -5 }, { -9000, 9000, -5 } } } }, 1, 1);
	CHECK(p.Shapes()[0].visible == kAll / 2);
	CHECK(Near(p.Shapes()[0].screen->nearest, 1));
}

TEST_CASE("coverage: nothing behind the camera or beside the view is drawn")
{
	const auto p = Take({ { { 0, 0 }, Filling(-10) }, { { 1, 1 }, Wall(10, 20, 30, -5, 5) } }, 2, 2);
	CHECK(p.Shapes()[0].drawn == 0);
	CHECK(!p.Shapes()[0].screen);
	CHECK(p.Shapes()[1].drawn == 0);
	CHECK(p.Shapes()[1].screen.has_value());
}

TEST_CASE("coverage: a stand-in pushed back gives way to the real thing at the same place")
{
	Surface standIn{ 1, 1 };
	standIn.pushBack = 0.01f;
	const auto p = Take({ { standIn, Filling(10) }, { { 0, 0 }, Filling(10.05f) } }, 2, 2);
	CHECK(p.Shapes()[0].visible == kAll);
	CHECK(p.Shapes()[1].visible == 0);
}

TEST_CASE("coverage: a triangle that names a missing vertex is skipped")
{
	const auto p = Take({ { { 0, 0 }, Filling(10), { 0, 1, 9, 0, 1, 2, 3 } } }, 1, 1);
	CHECK(p.Shapes()[0].drawn > 0);
	CHECK(p.Shapes()[0].drawn < kAll);
}

TEST_CASE("coverage: a sphere is in view when any of it can be")
{
	CHECK(SphereInView(kCamera, { 0, 100, 0 }, 1));
	CHECK(SphereInView(kCamera, { 0, -5, 0 }, 10));
	CHECK(!SphereInView(kCamera, { 0, -50, 0 }, 10));
	CHECK(!SphereInView(kCamera, { 200, 100, 0 }, 10));
	CHECK(SphereInView(kCamera, { 200, 100, 0 }, 100));
	CHECK(!SphereInView(kCamera, { 0, 100, 200 }, 10));
}

TEST_CASE("coverage: the picture's shape comes from the camera's matrix")
{
	CHECK(Near(AspectRatio(kCamera), 1));
	auto wide = kCamera;
	wide[1][2] = 2;
	CHECK(Near(AspectRatio(wide), 2));
	CHECK(Near(AspectRatio({}), 1));
}

TEST_CASE("coverage: what is nearer than the camera's near plane hides nothing")
{
	Picture    picture(kCamera, kSide, kSide, 2, 2, 15.0);
	const auto near = Filling(10);
	const auto far = Filling(20);
	picture.Draw({ 0, 0 }, near, kQuad);
	picture.Draw({ 1, 1 }, far, kQuad);
	picture.Settle();
	picture.Finish();
	CHECK(picture.Shapes()[0].drawn == 0);
	CHECK(!picture.Shapes()[0].screen);
	CHECK(picture.Shapes()[1].visible == kAll);
}

TEST_CASE("coverage: walls on both sides of the picture are not in it, whatever the rectangle round them")
{
	auto       sides = Wall(10, -30, -20, -5, 5);
	const auto right = Wall(10, 20, 30, -5, 5);
	sides.insert(sides.end(), right.begin(), right.end());
	const auto p = Take({ { { 0, 0 }, sides, { 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7 } }, { { 1, 1 }, Wall(10, 0, 0.01f, 0, 0.01f) } }, 2, 2);
	CHECK(dvb::ScreenBounds::InFrame(*p.Shapes()[0].screen));
	CHECK(!p.Shapes()[0].inView);
	CHECK(!p.Objects()[0].inView);
	CHECK(p.Shapes()[1].inView);
	CHECK(p.Shapes()[1].drawn == 0);
}

TEST_CASE("coverage: a shape stopped halfway counts for nothing but still hides what is behind it")
{
	std::vector<std::uint16_t> many;
	for (int i = 0; i < 100; ++i)
		many.insert(many.end(), kQuad.begin(), kQuad.end());
	const auto stopSecondTime = [] { return [asked = 0]() mutable { return ++asked == 2; }; };
	for (const auto layer : { Layer::kSolid, Layer::kSeeThrough }) {
		const Surface whole{ 0, 0, Layer::kSolid };
		const Surface cut{ 1, 0, layer };
		const Surface far{ 2, 1, Layer::kSolid };
		Picture       p(kCamera, kSide, kSide, 3, 2);
		CHECK(p.Draw(whole, LeftHalf(5), kQuad));
		CHECK(p.Draw(cut, Filling(10), many, layer == Layer::kSolid ? Picture::Stop{ stopSecondTime() } : Picture::Stop{}) == (layer != Layer::kSolid));
		CHECK(p.Draw(far, Filling(20), kQuad));
		p.Settle();
		if (layer != Layer::kSolid)
			CHECK(!p.Overlay(cut, Filling(10), many, stopSecondTime()));
		p.Finish();
		CHECK(p.Shapes()[1].drawn == 0);
		CHECK(p.Shapes()[1].visible == 0);
		CHECK(!p.Shapes()[1].screen);
		CHECK(p.Objects()[0].drawn == kAll / 2);
		CHECK(p.Objects()[0].visible == kAll / 2);
		CHECK(p.SolidSamples() == kAll);
		CHECK(p.Shapes()[2].visible == (layer == Layer::kSolid ? 0 : kAll / 2));
	}
}
