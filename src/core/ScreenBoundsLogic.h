#pragma once

#include <array>
#include <optional>

namespace dvb::ScreenBounds
{
	using Vec3 = std::array<float, 3>;
	using WorldToCam = std::array<std::array<float, 4>, 4>;  ///< clip = row . (x, y, z, 1), row 3 is the depth along the view

	/// Where a box lands on the picture: 0..1 across it from the top left, beyond that range outside it.
	struct Screen
	{
		std::array<double, 2> min{};
		std::array<double, 2> max{};
		double                nearest = 0;  ///< world units along the view to the nearest part that counts, never under 1
	};

	/// The eight corners of a model-space box placed by a rotation, scale and position.
	std::array<Vec3, 8> Corners(const Vec3& a_min, const Vec3& a_max, const std::array<Vec3, 3>& a_rotate, float a_scale, const Vec3& a_translate);

	/// The rectangle round the part of the box at least 1 world unit in front of the camera; nullopt when none of it is.
	std::optional<Screen> Project(const WorldToCam& a_camera, const std::array<Vec3, 8>& a_corners);

	/// Whether any of the rectangle lies on the picture, one seen edge-on included.
	bool InFrame(const Screen& a_screen);

	/// The part of the picture the rectangle covers, 0..1; 0 when it lies outside.
	double Share(const Screen& a_screen);
}
