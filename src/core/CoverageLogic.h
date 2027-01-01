#pragma once

#include "core/ScreenBoundsLogic.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace dvb::Coverage
{
	using ScreenBounds::Vec3;
	using ScreenBounds::WorldToCam;

	/// Whether any of a sphere can lie in the picture, at least 1 unit in front of the camera. Never false for one that does.
	bool SphereInView(const WorldToCam& a_camera, const Vec3& a_center, float a_radius);

	/// The picture's width over its height, from the camera's own matrix; 1 for a matrix that has no sides.
	double AspectRatio(const WorldToCam& a_camera);

	enum class Layer
	{
		kSolid,       ///< hides what is behind it
		kSeeThrough,  ///< has holes or is alpha tested: hides nothing for certain
		kOverlay,     ///< blended, a decal or the like: hides nothing
	};

	struct Surface
	{
		std::uint32_t shape = 0;   ///< the caller's index, < the shape count
		std::uint32_t object = 0;  ///< the caller's index, < the object count
		Layer         layer = Layer::kSolid;
		bool          twoSided = false;
		float         pushBack = 0.0f;  ///< fraction of its depth it is moved away, for a stand-in that coincides with the real thing
	};

	/// Samples of the picture; divide by Picture::SampleCount for a share of it.
	struct Count
	{
		std::uint32_t                       drawn = 0;             ///< it covers them, hidden or not
		std::uint32_t                       visible = 0;           ///< of those, no solid surface is in front
		std::uint32_t                       behindSeeThrough = 0;  ///< of the visible ones, a see-through surface is in front; counted for solid surfaces only
		std::optional<ScreenBounds::Screen> screen;                ///< the rectangle round its triangles; empty when none is in front of the camera
		bool                                inView = false;        ///< one of its triangles reaches into the picture, or may at a corner of it
	};

	/// A small picture of which surface is nearest at each sample, drawn from triangles. Call Draw for every surface, then
	/// Settle, then Overlay for every surface that is not solid, then Finish. An object's surfaces must be passed one after another.
	class Picture
	{
	public:
		/// a_nearest: the camera's near plane; what is nearer is not drawn. At least 1 unit.
		Picture(const WorldToCam& a_camera, std::size_t a_width, std::size_t a_height, std::size_t a_shapes, std::size_t a_objects, double a_nearest = 1.0);

		/// Asked every few triangles; true ends the drawing.
		using Stop = std::function<bool()>;

		/// Triangles as index triples into world positions; a triple that names a missing vertex is skipped. False when a_stop
		/// ended it: the shape then counts for nothing, but what was drawn of it still hides what is behind.
		bool Draw(const Surface& a_surface, std::span<const Vec3> a_points, std::span<const std::uint16_t> a_indices, const Stop& a_stop = {});
		void Settle();
		bool Overlay(const Surface& a_surface, std::span<const Vec3> a_points, std::span<const std::uint16_t> a_indices, const Stop& a_stop = {});
		void Finish();

		std::size_t               Width() const { return m_width; }
		std::size_t               Height() const { return m_height; }
		std::size_t               SampleCount() const { return m_width * m_height; }
		std::uint32_t             SolidSamples() const { return m_solid; }
		const std::vector<Count>& Shapes() const { return m_shapes; }
		const std::vector<Count>& Objects() const { return m_objects; }
		/// The shape nearest at each sample, row by row from the top left; kNothing where no solid surface is.
		const std::vector<std::uint32_t>& Nearest() const { return m_shape; }

		static constexpr std::uint32_t kNothing = 0xFFFFFFFF;

	private:
		struct Corner
		{
			double x, y, depth;
		};

		/// What one shape added to its object's count, to take it back.
		struct Added
		{
			std::uint32_t drawn = 0;
			std::uint32_t visible = 0;
			bool          dropped = false;
		};

		void Project(std::span<const Vec3> a_points);
		void Drop(const Surface& a_surface);
		void Include(Count& a_count, const Corner& a_corner) const;
		template <class Plot>
		bool Rasterize(const Surface& a_surface, std::span<const std::uint16_t> a_indices, Count* a_bounds, const Stop& a_stop, Plot&& a_plot);
		template <class Plot>
		void Fill(const Corner& a_a, const Corner& a_b, const Corner& a_c, bool a_twoSided, Plot&& a_plot);

		WorldToCam                 m_camera;
		double                     m_nearest;
		std::size_t                m_width;
		std::size_t                m_height;
		std::vector<Corner>        m_corners;  // clip space, reused between surfaces
		std::vector<float>         m_near;     // 1 / depth of the nearest solid surface, 0 for none
		std::vector<float>         m_veil;     // the same for see-through surfaces
		std::vector<std::uint32_t> m_shape;
		std::vector<std::uint32_t> m_object;
		std::vector<std::uint32_t> m_shapeStamp;
		std::vector<std::uint32_t> m_objectStamp;
		std::vector<std::uint32_t> m_shapeSeen;
		std::vector<std::uint32_t> m_objectSeen;
		std::vector<Count>         m_shapes;
		std::vector<Count>         m_objects;
		std::vector<Added>         m_added;  // by shape
		std::uint32_t              m_solid = 0;
	};
}
