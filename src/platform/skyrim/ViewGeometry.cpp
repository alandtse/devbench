#include "ViewGeometry.h"

#include <DirectXPackedVector.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <intrin.h>

namespace dvb::ViewGeometry
{
	namespace
	{
		constexpr std::uint64_t kStrideMask = 0xF;
		constexpr std::size_t   kStrideUnit = 4;
		constexpr std::size_t   kDynamicStride = 16;
		constexpr std::size_t   kWeights = 4;
		constexpr std::size_t   kSkinBytes = kWeights * sizeof(std::uint16_t) + kWeights;
		constexpr std::uint32_t kMaxSegments = 4096;
		constexpr std::uint32_t kMaxBones = 1024;
		constexpr std::uint32_t kMaxPartitions = 256;
		constexpr float         kRigidSlack = 1.2f;
		constexpr float         kSkinnedSlack = 2.5f;  // the engine's bound of a skinned shape follows the bones, not the skin
		constexpr float         kBoundPadding = 8.0f;
		constexpr std::size_t   kLandSide = 17;  // vertices along a quarter of a cell
		constexpr float         kLandStep = 128.0f;
		constexpr std::size_t   kStrayShare = 20;  // one vertex in this many may lie outside the bound

		constexpr auto kLandIndices = [] {
			std::array<std::uint16_t, (kLandSide - 1) * (kLandSide - 1) * 6> out{};
			std::size_t                                                      at = 0;
			for (std::size_t y = 0; y + 1 < kLandSide; ++y) {
				for (std::size_t x = 0; x + 1 < kLandSide; ++x) {
					const auto a = static_cast<std::uint16_t>(y * kLandSide + x);
					const auto c = static_cast<std::uint16_t>(a + kLandSide + 1);
					for (const auto index : { a, static_cast<std::uint16_t>(a + 1), c, a, c, static_cast<std::uint16_t>(a + kLandSide) })
						out[at++] = index;
				}
			}
			return out;
		}();

		Vec3 ToVec(const RE::NiPoint3& a_point) { return { a_point.x, a_point.y, a_point.z }; }

		std::size_t Stride(const RE::BSGraphics::VertexDesc& a_desc)
		{
			std::uint64_t bits = 0;
			std::memcpy(&bits, &a_desc, sizeof(bits));
			return static_cast<std::size_t>(bits & kStrideMask) * kStrideUnit;
		}

		/// The triangle ranges a segmented shape draws now; false when it draws none of them.
		bool VisibleSegments(RE::BSSubIndexTriShape* a_shape, const Snapshot::Part& a_whole, std::vector<Snapshot::Part>& a_out)
		{
			const auto& data = a_shape->GetSubIndexedTrishapeRuntimeData();
			if (!data.segmentData || data.numSegments == 0 || data.numSegments > kMaxSegments) {
				a_out.push_back(a_whole);
				return true;
			}
			const std::span segments{ data.segmentData, data.numSegments };
			std::size_t     triangles = 0;
			for (const auto& segment : segments)
				triangles += segment.unkTriCount;
			// A segment starts at an index, not at a triangle, unless the last one shows otherwise.
			const auto&       last = segments.back();
			const std::size_t unit = last.index + last.unkTriCount == triangles && last.index != 0 ? 3 : 1;
			for (const auto& segment : segments) {
				const std::size_t first = segment.index * unit;
				if (segment.flags == 0 || segment.numTris == 0 || first >= a_whole.indexCount)
					continue;
				auto part = a_whole;
				part.indices += first;
				part.indexCount = std::min<std::size_t>(std::size_t{ segment.numTris } * 3, a_whole.indexCount - first);
				a_out.push_back(part);
			}
			return !a_out.empty();
		}

		void TakeDynamic(RE::BSDynamicTriShape* a_shape, std::size_t a_vertexCount, Snapshot& a_out)
		{
			auto&                     data = a_shape->GetDynamicTrishapeRuntimeData();
			const RE::BSSpinLockGuard guard{ data.lock };
			if (!data.dynamicData || data.dataSize < a_vertexCount * kDynamicStride)
				return;
			a_out.dynamic.resize(a_vertexCount);
			for (std::size_t i = 0; i < a_vertexCount; ++i)
				std::memcpy(&a_out.dynamic[i], static_cast<const std::uint8_t*>(data.dynamicData) + i * kDynamicStride, sizeof(Vec3));
		}

		void TakeSkinned(RE::BSGeometry* a_geometry, RE::NiSkinInstance* a_skin, Snapshot& a_out)
		{
			auto*       partition = a_skin->skinPartition.get();
			auto*       data = a_skin->skinData.get();
			const auto  bones = data ? data->GetBoneCount() : 0;
			const auto  count = partition ? partition->numPartitions : 0;
			const auto* dismember = netimmerse_cast<RE::BSDismemberSkinInstance*>(a_skin);
			if (!bones || bones > kMaxBones || !count || count > kMaxPartitions || (!a_skin->bones && !a_skin->boneWorldTransforms)) {
				a_out.unreadable = "no skin data";
				return;
			}
			a_out.bones.resize(bones);
			for (std::uint32_t i = 0; i < bones; ++i) {
				const auto* world = a_skin->boneWorldTransforms ? a_skin->boneWorldTransforms[i] : nullptr;
				if (!world && a_skin->bones && a_skin->bones[i])
					world = &a_skin->bones[i]->world;
				a_out.bones[i] = world ? *world * data->GetBoneDataSkinToBone(i) : a_geometry->world;
			}

			std::uint32_t off = 0;
			for (std::uint32_t i = 0; i < count; ++i) {
				const auto& source = partition->partitions[i];
				if (dismember) {
					const auto& shown = dismember->GetRuntimeData();
					if (shown.partitions && static_cast<std::int32_t>(i) < shown.numPartitions && !shown.partitions[i].visible) {
						++off;
						continue;
					}
				}
				auto* buffers = source.buffData;
				if (!buffers || !buffers->rawVertexData || !buffers->rawIndexData)
					continue;
				Snapshot::Part part{
					.vertices = buffers->rawVertexData,
					.stride = Stride(buffers->vertexDesc),
					.vertexCount = partition->vertexCount ? partition->vertexCount : source.vertices,  // the indices count through all partitions
					.indices = buffers->rawIndexData,
					.indexCount = std::size_t{ source.triangles } * 3,
					.skinOffset = buffers->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING),
				};
				if (buffers->vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED) && part.skinOffset + kSkinBytes <= part.stride) {
					a_out.holds.emplace_back(buffers);
					a_out.parts.push_back(part);
				}
			}
			a_out.expected = a_geometry->worldBound;
			if (off == count)
				a_out.unreadable = "all segments off";
			else if (a_out.parts.empty())
				a_out.unreadable = "no vertex data in memory";
			else if (auto* dynamic = a_geometry->AsDynamicTriShape())
				TakeDynamic(dynamic, std::ranges::max(a_out.parts, {}, &Snapshot::Part::vertexCount).vertexCount, a_out);
		}

		Vec3 Skin(const Snapshot& a_snapshot, const std::uint8_t* a_skin, const RE::NiPoint3& a_point)
		{
			std::array<std::uint16_t, kWeights> weights{};
			std::memcpy(weights.data(), a_skin, sizeof(weights));
			const auto*  bones = a_skin + sizeof(weights);
			RE::NiPoint3 sum{};
			float        total = 0.0f;
			for (std::size_t i = 0; i < kWeights; ++i) {
				const float weight = DirectX::PackedVector::XMConvertHalfToFloat(weights[i]);
				if (!(weight > 0.0f) || bones[i] >= a_snapshot.bones.size())
					continue;
				sum += (a_snapshot.bones[bones[i]] * a_point) * weight;
				total += weight;
			}
			return ToVec(total > 0.0f ? sum / total : a_snapshot.world * a_point);
		}

		bool Within(const RE::NiBound& a_bound, const RE::NiPoint3& a_point, float a_slack)
		{
			const float reach = a_bound.radius * a_slack + kBoundPadding;
			return (a_point - a_bound.center).SqrLength() <= reach * reach;
		}
	}

	BufferHold::BufferHold(RE::BSGraphics::TriShape* a_buffers) :
		m_buffers(a_buffers)
	{
		_InterlockedIncrement(reinterpret_cast<volatile long*>(&m_buffers->refCount));
	}

	BufferHold::~BufferHold()
	{
		if (!m_buffers)
			return;
		using func_t = void(void*, RE::BSGraphics::TriShape*);
		static REL::Relocation<func_t> release{ RELOCATION_ID(75480, 77267) };
		release(nullptr, m_buffers);
	}

	Snapshot Take(RE::BSGeometry* a_geometry)
	{
		Snapshot out;
		out.geometry.reset(a_geometry);
		out.world = a_geometry->world;
		const auto& data = a_geometry->GetGeometryRuntimeData();
		if (auto* skin = data.skinInstance.get()) {
			TakeSkinned(a_geometry, skin, out);
			return out;
		}
		auto* shape = a_geometry->AsTriShape();
		auto* buffers = data.rendererData;
		if (!shape || !buffers) {
			out.unreadable = "not a triangle mesh";
			return out;
		}
		if (!buffers->rawVertexData || !buffers->rawIndexData) {
			out.unreadable = "no vertex data in memory";
			return out;
		}
		out.holds.emplace_back(buffers);
		const auto&    counts = shape->GetTrishapeRuntimeData();
		Snapshot::Part whole{
			.vertices = buffers->rawVertexData,
			.stride = Stride(buffers->vertexDesc),
			.vertexCount = counts.vertexCount,
			.indices = buffers->rawIndexData,
			.indexCount = std::size_t{ counts.triangleCount } * 3,
		};
		out.expected = a_geometry->GetModelData().modelBound;
		if (auto* dynamic = a_geometry->AsDynamicTriShape())
			TakeDynamic(dynamic, whole.vertexCount, out);
		if (out.dynamic.empty() && whole.stride < sizeof(Vec3)) {
			out.unreadable = "no positions in the vertex data";
			return out;
		}
		if (auto* segmented = a_geometry->AsSubIndexTriShape()) {
			if (!VisibleSegments(segmented, whole, out.parts))
				out.unreadable = "all segments off";
		} else {
			out.parts.push_back(whole);
		}
		return out;
	}

	Snapshot TakeLand(RE::BSGeometry* a_geometry, std::span<const float, 289> a_heights, std::size_t a_quad)
	{
		Snapshot out;
		out.geometry.reset(a_geometry);
		out.world = a_geometry->world;
		out.expected = a_geometry->GetModelData().modelBound;
		constexpr float half = static_cast<float>(kLandSide - 1) * kLandStep;
		const float     left = a_quad & 1 ? 0.0f : -half;
		const float     bottom = a_quad & 2 ? 0.0f : -half;
		for (std::size_t i = 0; i < a_heights.size(); ++i)
			out.dynamic.push_back({ left + static_cast<float>(i % kLandSide) * kLandStep, bottom + static_cast<float>(i / kLandSide) * kLandStep, a_heights[i] });
		out.parts.push_back({ .vertexCount = a_heights.size(), .indices = kLandIndices.data(), .indexCount = kLandIndices.size() });
		return out;
	}

	std::vector<Mesh> Read(Snapshot& a_snapshot)
	{
		std::vector<Mesh> out;
		if (a_snapshot.unreadable)
			return out;
		const bool          skinned = !a_snapshot.bones.empty();
		const std::uint8_t* lastVertices = nullptr;
		for (const auto& part : a_snapshot.parts) {
			Mesh mesh;
			mesh.indices.assign(part.indices, part.indices + part.indexCount);
			// Up to the last vertex in use: what the card reads is there, the count alone does not say so for one partition.
			const std::size_t used = mesh.indices.empty() ? 0 : std::size_t{ std::ranges::max(mesh.indices) } + 1;
			const std::size_t vertexCount = std::min(part.vertexCount, used);
			if (part.vertices && part.vertices == lastVertices && out.back().points.size() >= vertexCount) {
				mesh.points = out.back().points;
				out.push_back(std::move(mesh));
				continue;
			}
			lastVertices = part.vertices;
			const bool dynamic = a_snapshot.dynamic.size() >= vertexCount;
			if (!dynamic && part.stride < sizeof(Vec3)) {
				a_snapshot.unreadable = "no positions in the vertex data";
				return {};
			}
			mesh.points.resize(vertexCount);
			std::size_t strays = 0;
			for (std::size_t i = 0; i < vertexCount; ++i) {
				const auto*  vertex = part.vertices ? part.vertices + i * part.stride : nullptr;
				RE::NiPoint3 point;
				std::memcpy(&point, dynamic ? static_cast<const void*>(&a_snapshot.dynamic[i]) : vertex, sizeof(Vec3));
				mesh.points[i] = skinned ? Skin(a_snapshot, vertex + part.skinOffset, point) : ToVec(a_snapshot.world * point);
				const RE::NiPoint3 checked = skinned ? RE::NiPoint3{ mesh.points[i][0], mesh.points[i][1], mesh.points[i][2] } : point;
				strays += a_snapshot.expected.radius > 0.0f && !Within(a_snapshot.expected, checked, skinned ? kSkinnedSlack : kRigidSlack);
			}
			if (strays > vertexCount / kStrayShare) {
				a_snapshot.unreadable = "the vertex data does not fit the shape's bounds";
				return {};
			}
			out.push_back(std::move(mesh));
		}
		return out;
	}
}
