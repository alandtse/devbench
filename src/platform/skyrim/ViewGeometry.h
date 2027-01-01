#pragma once

#include "core/CoverageLogic.h"

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace dvb::ViewGeometry
{
	using Coverage::Vec3;

	/// A counted reference to the engine's vertex and index memory, which it frees with the last one. Main thread.
	class BufferHold
	{
	public:
		explicit BufferHold(RE::BSGraphics::TriShape* a_buffers);
		BufferHold(BufferHold&& a_other) noexcept :
			m_buffers(std::exchange(a_other.m_buffers, nullptr)) {}
		BufferHold& operator=(BufferHold&& a_other) noexcept
		{
			std::swap(m_buffers, a_other.m_buffers);
			return *this;
		}
		~BufferHold();

	private:
		RE::BSGraphics::TriShape* m_buffers;
	};

	/// What it takes to work out a shape's triangles off the main thread. The engine's own vertex and index memory is
	/// referenced, not copied: `holds` keeps it alive even when the shape is given other buffers meanwhile.
	struct Snapshot
	{
		struct Part
		{
			const std::uint8_t*  vertices = nullptr;
			std::size_t          stride = 0;
			std::size_t          vertexCount = 0;
			const std::uint16_t* indices = nullptr;
			std::size_t          indexCount = 0;
			std::size_t          skinOffset = 0;  ///< of a vertex's weights and bone numbers, which count through all the shape's bones, not its partition's; used with bones only
		};

		RE::NiPointer<RE::BSGeometry> geometry;
		std::vector<BufferHold>       holds;
		std::vector<Part>             parts;
		RE::NiTransform               world;
		std::vector<RE::NiTransform>  bones;                 ///< skin to world, by bone number; empty for a rigid shape
		std::vector<Vec3>             dynamic;               ///< positions the CPU moves, in place of those in the vertices
		RE::NiBound                   expected;              ///< in model space for a rigid shape, in world space for a skinned one
		const char*                   unreadable = nullptr;  ///< why there are no triangles to read; null when there are
	};

	/// Main thread.
	Snapshot Take(RE::BSGeometry* a_geometry);

	/// The same for a quarter of a cell's land, whose vertices only the graphics card holds: from the cell's own heights.
	Snapshot TakeLand(RE::BSGeometry* a_geometry, std::span<const float, 289> a_heights, std::size_t a_quad);

	struct Mesh
	{
		std::vector<Vec3>          points;  ///< in the world
		std::vector<std::uint16_t> indices;
	};

	/// One mesh per part, or none with a_snapshot.unreadable set when the positions do not fit the shape's bounds. Any thread.
	std::vector<Mesh> Read(Snapshot& a_snapshot);
}
