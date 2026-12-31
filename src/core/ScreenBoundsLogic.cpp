#include "core/ScreenBoundsLogic.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <optional>

namespace dvb::ScreenBounds
{
	namespace
	{
		constexpr double kNearest = 1.0;  // world units; dividing by less blows the rectangle up

		using Clip = std::array<double, 3>;  // x, y, depth

		Clip ToClip(const WorldToCam& a_camera, const Vec3& a_point)
		{
			const auto row = [&](std::size_t a_row) {
				const auto& r = a_camera[a_row];
				return double{ r[0] } * a_point[0] + double{ r[1] } * a_point[1] + double{ r[2] } * a_point[2] + r[3];
			};
			return { row(0), row(1), row(3) };
		}
	}

	std::array<Vec3, 8> Corners(const Vec3& a_min, const Vec3& a_max, const std::array<Vec3, 3>& a_rotate, float a_scale, const Vec3& a_translate)
	{
		std::array<Vec3, 8> out{};
		for (std::size_t i = 0; i < out.size(); ++i) {
			const Vec3 local{ i & 1 ? a_max[0] : a_min[0], i & 2 ? a_max[1] : a_min[1], i & 4 ? a_max[2] : a_min[2] };
			for (std::size_t axis = 0; axis < 3; ++axis)
				out[i][axis] = a_translate[axis] + a_scale * (a_rotate[axis][0] * local[0] + a_rotate[axis][1] * local[1] + a_rotate[axis][2] * local[2]);
		}
		return out;
	}

	std::optional<Screen> Project(const WorldToCam& a_camera, const std::array<Vec3, 8>& a_corners)
	{
		std::array<Clip, 8> clip{};
		std::ranges::transform(a_corners, clip.begin(), [&](const Vec3& a_corner) { return ToClip(a_camera, a_corner); });

		constexpr double kFar = std::numeric_limits<double>::max();
		Screen           out{ { kFar, kFar }, { -kFar, -kFar }, kFar };
		const auto       take = [&](const Clip& a_clip) {
			const double u = 0.5 + 0.5 * a_clip[0] / a_clip[2];
			const double v = 0.5 - 0.5 * a_clip[1] / a_clip[2];
			out.min = { std::min(out.min[0], u), std::min(out.min[1], v) };
			out.max = { std::max(out.max[0], u), std::max(out.max[1], v) };
			out.nearest = std::min(out.nearest, a_clip[2]);
		};
		for (std::size_t i = 0; i < clip.size(); ++i) {
			const bool front = clip[i][2] >= kNearest;
			if (front)
				take(clip[i]);
			for (std::size_t bit = 1; bit < clip.size(); bit <<= 1) {
				const std::size_t j = i | bit;
				if (j == i || front == (clip[j][2] >= kNearest))
					continue;
				// The edge crosses the near plane: a corner behind the camera would land mirrored.
				const double t = (kNearest - clip[i][2]) / (clip[j][2] - clip[i][2]);
				take({ clip[i][0] + t * (clip[j][0] - clip[i][0]), clip[i][1] + t * (clip[j][1] - clip[i][1]), kNearest });
			}
		}
		if (out.nearest == kFar)
			return std::nullopt;
		return out;
	}

	bool InFrame(const Screen& a_screen)
	{
		return a_screen.min[0] <= 1.0 && a_screen.max[0] >= 0.0 && a_screen.min[1] <= 1.0 && a_screen.max[1] >= 0.0;
	}

	double Share(const Screen& a_screen)
	{
		const auto inside = [&](std::size_t a_axis) {
			return std::max(0.0, std::min(1.0, a_screen.max[a_axis]) - std::max(0.0, a_screen.min[a_axis]));
		};
		return inside(0) * inside(1);
	}
}
