#pragma once

#include "core/CoverageLogic.h"

#include <cstdint>
#include <span>
#include <vector>

namespace dvb::ViewGeometry
{
	using Coverage::Vec3;

	/// What it takes to work out a shape's triangles off the main thread. The engine's own vertex and index memory is
	/// referenced, not copied: it lives as long as the geometry and the skin partition held here.
	struct Snapshot
	{
		struct Part
		{
			const std::uint8_t*  vertices = nullptr;
			std::size_t          stride = 0;
			std::size_t          vertexCount = 0;
			const std::uint16_t* indices = nullptr;
			std::size_t          indexCount = 0;
			std::size_t          skinOffset = 0;  ///< of the weights and bone numbers in a vertex; used with bones only
		};

		RE::NiPointer<RE::BSGeometry>      geometry;
		RE::NiPointer<RE::NiSkinPartition> partition;
		std::vector<Part>                  parts;
		RE::NiTransform                    world;
		std::vector<RE::NiTransform>       bones;                 ///< skin to world, by bone number; empty for a rigid shape
		std::vector<Vec3>                  dynamic;               ///< positions the CPU moves, in place of those in the vertices
		RE::NiBound                        expected;              ///< in model space for a rigid shape, in world space for a skinned one
		const char*                        unreadable = nullptr;  ///< why there are no triangles to read; null when there are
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
