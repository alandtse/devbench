#include "core/CoverageLogic.h"

#include <algorithm>
#include <cmath>

namespace dvb::Coverage
{
	namespace
	{
		constexpr double      kNearest = 1.0;        // world units, as in ScreenBounds
		constexpr float       kCoincident = 1.002f;  // an overlay lies on the surface it covers, not exactly in front of it
		constexpr std::size_t kStopEvery = 64;       // triangles between two questions whether to stop

		struct Plane
		{
			double x, y, z, d;
		};

		bool Behind(const Plane& a_plane, const Vec3& a_center, double a_radius)
		{
			const double length = std::sqrt(a_plane.x * a_plane.x + a_plane.y * a_plane.y + a_plane.z * a_plane.z);
			const double side = a_plane.x * a_center[0] + a_plane.y * a_center[1] + a_plane.z * a_center[2] + a_plane.d;
			return side < -a_radius * length;
		}

		double SideLength(const std::array<float, 4>& a_row)
		{
			return std::sqrt(double{ a_row[0] } * a_row[0] + double{ a_row[1] } * a_row[1] + double{ a_row[2] } * a_row[2]);
		}
	}

	bool SphereInView(const WorldToCam& a_camera, const Vec3& a_center, float a_radius)
	{
		const auto& depth = a_camera[3];
		if (Behind({ depth[0], depth[1], depth[2], depth[3] - kNearest }, a_center, a_radius))
			return false;
		for (std::size_t axis = 0; axis < 2; ++axis) {
			const auto& row = a_camera[axis];
			for (const double sign : { 1.0, -1.0 })
				if (Behind({ depth[0] + sign * row[0], depth[1] + sign * row[1], depth[2] + sign * row[2], depth[3] + sign * row[3] }, a_center, a_radius))
					return false;
		}
		return true;
	}

	double AspectRatio(const WorldToCam& a_camera)
	{
		const double across = SideLength(a_camera[0]);
		const double up = SideLength(a_camera[1]);
		return across > 0.0 && up > 0.0 ? up / across : 1.0;
	}

	Picture::Picture(const WorldToCam& a_camera, std::size_t a_width, std::size_t a_height, std::size_t a_shapes, std::size_t a_objects, double a_nearest) :
		m_camera(a_camera), m_nearest(std::max(a_nearest, kNearest)), m_width(a_width), m_height(a_height), m_near(a_width * a_height, 0.0f), m_veil(a_width * a_height, 0.0f),
		m_shape(a_width * a_height, kNothing), m_object(a_width * a_height, kNothing), m_shapeStamp(a_width * a_height, kNothing),
		m_objectStamp(a_width * a_height, kNothing), m_shapeSeen(a_width * a_height, kNothing), m_objectSeen(a_width * a_height, kNothing),
		m_shapes(a_shapes), m_objects(a_objects), m_added(a_shapes)
	{}

	void Picture::Project(std::span<const Vec3> a_points)
	{
		m_corners.resize(a_points.size());
		std::ranges::transform(a_points, m_corners.begin(), [&](const Vec3& a_point) {
			const auto row = [&](const std::array<float, 4>& a_row) {
				return double{ a_row[0] } * a_point[0] + double{ a_row[1] } * a_point[1] + double{ a_row[2] } * a_point[2] + a_row[3];
			};
			return Corner{ row(m_camera[0]), row(m_camera[1]), row(m_camera[3]) };
		});
	}

	void Picture::Include(Count& a_count, const Corner& a_corner) const
	{
		const double u = 0.5 + 0.5 * a_corner.x / a_corner.depth;
		const double v = 0.5 - 0.5 * a_corner.y / a_corner.depth;
		if (!a_count.screen) {
			a_count.screen = ScreenBounds::Screen{ { u, v }, { u, v }, a_corner.depth };
			return;
		}
		auto& screen = *a_count.screen;
		screen.min = { std::min(screen.min[0], u), std::min(screen.min[1], v) };
		screen.max = { std::max(screen.max[0], u), std::max(screen.max[1], v) };
		screen.nearest = std::min(screen.nearest, a_corner.depth);
	}

	template <class Plot>
	void Picture::Fill(const Corner& a_a, const Corner& a_b, const Corner& a_c, bool a_twoSided, Plot&& a_plot)
	{
		struct Pixel
		{
			double x, y, inverse;
		};
		const auto toPixel = [&](const Corner& a_corner) {
			return Pixel{ (0.5 + 0.5 * a_corner.x / a_corner.depth) * static_cast<double>(m_width),
				(0.5 - 0.5 * a_corner.y / a_corner.depth) * static_cast<double>(m_height), 1.0 / a_corner.depth };
		};
		const Pixel  a = toPixel(a_a);
		const Pixel  b = toPixel(a_b);
		const Pixel  c = toPixel(a_c);
		const double area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
		// Front faces are counterclockwise as seen, which is a negative area with y pointing down.
		if (area == 0.0 || (area > 0.0 && !a_twoSided) || !std::isfinite(area))
			return;

		const auto first = [](double a_low, std::size_t a_size) {
			return static_cast<std::size_t>(std::clamp(std::ceil(a_low - 0.5), 0.0, static_cast<double>(a_size)));
		};
		const auto end = [](double a_high, std::size_t a_size) {
			return static_cast<std::size_t>(std::clamp(std::floor(a_high - 0.5) + 1.0, 0.0, static_cast<double>(a_size)));
		};
		const std::size_t x0 = first(std::min({ a.x, b.x, c.x }), m_width);
		const std::size_t x1 = end(std::max({ a.x, b.x, c.x }), m_width);
		const std::size_t y0 = first(std::min({ a.y, b.y, c.y }), m_height);
		const std::size_t y1 = end(std::max({ a.y, b.y, c.y }), m_height);
		for (std::size_t y = y0; y < y1; ++y) {
			const double py = static_cast<double>(y) + 0.5;
			for (std::size_t x = x0; x < x1; ++x) {
				const double px = static_cast<double>(x) + 0.5;
				const double wa = ((b.x - px) * (c.y - py) - (b.y - py) * (c.x - px)) / area;
				const double wb = ((c.x - px) * (a.y - py) - (c.y - py) * (a.x - px)) / area;
				const double wc = 1.0 - wa - wb;
				if (wa < 0.0 || wb < 0.0 || wc < 0.0)
					continue;
				a_plot(y * m_width + x, static_cast<float>(wa * a.inverse + wb * b.inverse + wc * c.inverse));
			}
		}
	}

	template <class Plot>
	bool Picture::Rasterize(const Surface& a_surface, std::span<const std::uint16_t> a_indices, Count* a_bounds, const Stop& a_stop, Plot&& a_plot)
	{
		const float scale = 1.0f / (1.0f + a_surface.pushBack);
		const auto  plot = [&](std::size_t a_sample, float a_inverse) { a_plot(a_sample, a_inverse * scale); };
		for (std::size_t i = 0; i + 2 < a_indices.size(); i += 3) {
			if (a_stop && i / 3 % kStopEvery == 0 && a_stop())
				return false;
			if (std::max({ a_indices[i], a_indices[i + 1], a_indices[i + 2] }) >= m_corners.size())
				continue;
			const std::array<Corner, 3> in{ m_corners[a_indices[i]], m_corners[a_indices[i + 1]], m_corners[a_indices[i + 2]] };

			std::array<Corner, 4> out{};
			std::size_t           count = 0;
			for (std::size_t j = 0; j < 3; ++j) {
				const Corner& from = in[j];
				const Corner& to = in[(j + 1) % 3];
				const bool    front = from.depth >= m_nearest;
				if (front)
					out[count++] = from;
				if (front != (to.depth >= m_nearest)) {
					const double t = (m_nearest - from.depth) / (to.depth - from.depth);
					out[count++] = { from.x + t * (to.x - from.x), from.y + t * (to.y - from.y), m_nearest };
				}
			}
			if (count < 3)
				continue;
			if (a_bounds)
				for (std::size_t j = 0; j < count; ++j)
					Include(*a_bounds, out[j]);
			const auto outside = [&](auto&& a_test) { return std::all_of(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(count), a_test); };
			if (outside([](const Corner& c) { return c.x > c.depth; }) || outside([](const Corner& c) { return c.x < -c.depth; }) ||
				outside([](const Corner& c) { return c.y > c.depth; }) || outside([](const Corner& c) { return c.y < -c.depth; }))
				continue;
			if (a_bounds)
				a_bounds->inView = true;
			for (std::size_t j = 2; j < count; ++j)
				Fill(out[0], out[j - 1], out[j], a_surface.twoSided, plot);
		}
		return true;
	}

	void Picture::Drop(const Surface& a_surface)
	{
		auto& added = m_added[a_surface.shape];
		auto& object = m_objects[a_surface.object];
		object.drawn -= added.drawn;
		object.visible -= added.visible;
		added = { .dropped = true };
		m_shapes[a_surface.shape] = {};
	}

	bool Picture::Draw(const Surface& a_surface, std::span<const Vec3> a_points, std::span<const std::uint16_t> a_indices, const Stop& a_stop)
	{
		Project(a_points);
		auto&      shape = m_shapes[a_surface.shape];
		auto&      object = m_objects[a_surface.object];
		auto&      added = m_added[a_surface.shape];
		const bool whole = Rasterize(a_surface, a_indices, &shape, a_stop, [&](std::size_t a_sample, float a_inverse) {
			if (m_shapeStamp[a_sample] != a_surface.shape) {
				m_shapeStamp[a_sample] = a_surface.shape;
				++shape.drawn;
			}
			if (m_objectStamp[a_sample] != a_surface.object) {
				m_objectStamp[a_sample] = a_surface.object;
				++object.drawn;
				++added.drawn;
			}
			if (a_surface.layer == Layer::kSolid && a_inverse > m_near[a_sample]) {
				m_near[a_sample] = a_inverse;
				m_shape[a_sample] = a_surface.shape;
				m_object[a_sample] = a_surface.object;
			}
		});
		if (!whole) {
			Drop(a_surface);
			return false;
		}
		object.inView |= shape.inView;
		if (shape.screen) {
			if (!object.screen) {
				object.screen = shape.screen;
			} else {
				auto& all = *object.screen;
				for (std::size_t axis = 0; axis < 2; ++axis) {
					all.min[axis] = std::min(all.min[axis], shape.screen->min[axis]);
					all.max[axis] = std::max(all.max[axis], shape.screen->max[axis]);
				}
				all.nearest = std::min(all.nearest, shape.screen->nearest);
			}
		}
		return true;
	}

	void Picture::Settle()
	{
		for (std::size_t i = 0; i < m_shape.size(); ++i) {
			if (m_shape[i] == kNothing)
				continue;
			++m_solid;
			if (m_added[m_shape[i]].dropped)
				continue;
			++m_shapes[m_shape[i]].visible;
			++m_objects[m_object[i]].visible;
		}
	}

	bool Picture::Overlay(const Surface& a_surface, std::span<const Vec3> a_points, std::span<const std::uint16_t> a_indices, const Stop& a_stop)
	{
		if (a_surface.layer == Layer::kSolid)
			return true;
		Project(a_points);
		auto&      shape = m_shapes[a_surface.shape];
		auto&      object = m_objects[a_surface.object];
		auto&      added = m_added[a_surface.shape];
		const bool whole = Rasterize(a_surface, a_indices, nullptr, a_stop, [&](std::size_t a_sample, float a_inverse) {
			if (a_inverse * kCoincident < m_near[a_sample])
				return;
			if (a_surface.layer == Layer::kSeeThrough)
				m_veil[a_sample] = std::max(m_veil[a_sample], a_inverse);
			if (m_shapeSeen[a_sample] != a_surface.shape) {
				m_shapeSeen[a_sample] = a_surface.shape;
				++shape.visible;
			}
			if (m_objectSeen[a_sample] != a_surface.object && m_object[a_sample] != a_surface.object) {
				m_objectSeen[a_sample] = a_surface.object;
				++object.visible;
				++added.visible;
			}
		});
		if (!whole)
			Drop(a_surface);
		return whole;
	}

	void Picture::Finish()
	{
		for (std::size_t i = 0; i < m_shape.size(); ++i) {
			if (m_shape[i] == kNothing || m_veil[i] <= m_near[i] || m_added[m_shape[i]].dropped)
				continue;
			++m_shapes[m_shape[i]].behindSeeThrough;
			++m_objects[m_object[i]].behindSeeThrough;
		}
	}
}
