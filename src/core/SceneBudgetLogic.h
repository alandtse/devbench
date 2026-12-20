#pragma once

#include "core/Json.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dvb::SceneBudgetLogic
{
	/// The engine's [BudgetCaps] categories, in the order of its 16-slot counter block (BGSSceneInfo + 8).
	enum class Slot : std::size_t
	{
		kRefs,
		kActorRefs,
		kActiveRefs,
		kAnimatedObjects,
		kParticles,
		kEmitters,
		kGeometry,
		kTriangles,
		kWater,
		kGeometryMemory,
		kTextureMemory,
		kWaterMemory,
		kLights,
		kLightExcessGeometry,
		kDecals,
		kHavokTriCost,
		kCount
	};

	inline constexpr std::size_t kSlotCount = static_cast<std::size_t>(Slot::kCount);

	/// The JSON key of each slot, in slot order.
	std::string_view SlotName(Slot a_slot);

	/// The slots devbench's walk counts.
	const std::vector<Slot>& MeasuredSlots();

	using Counts = std::array<std::uint64_t, kSlotCount>;

	inline void Add(Counts& a_into, const Counts& a_from)
	{
		for (std::size_t i = 0; i < kSlotCount; ++i)
			a_into[i] += a_from[i];
	}

	/// { geometry: n, triangles: n, ... } for a_slots.
	json ToJson(const Counts& a_counts, const std::vector<Slot>& a_slots);

	enum class Scope
	{
		kRef,
		kCell,
	};

	/// "" and "ref" read one reference's 3D; "cell" reads every loaded reference in the player's cell.
	std::optional<Scope> ParseScope(std::string_view a_scope);

	/// The slot a "sort" argument names ("" is triangles); nullopt for a name that is not a measured slot.
	std::optional<Slot> ParseSortSlot(std::string_view a_name);

	struct RefTotal
	{
		std::string label;
		Counts      counts{};
		std::size_t index = 0;  // the caller's own slot for this entry
	};

	/// Highest a_sort first, ties by label, so the same cell always yields the same order before a limit.
	void OrderByCost(std::vector<RefTotal>& a_refs, Slot a_sort);

	/// The engine's per-frame ms allowance for a scene.
	inline constexpr std::string_view kMaxMsSetting = "fMaxMsUsagePerFrame:BudgetCaps";

	/// The [BudgetCaps] cap of a_slot, e.g. "uTriangleCountInterior:BudgetCaps".
	std::string CapSetting(Slot a_slot, bool a_interior);

	/// The [BudgetCaps] ms cost of one a_slot item, e.g. "fMsTriangleCount:BudgetCaps"; "" for the memory slots, which
	/// have a cap but no cost.
	std::string MsCostSetting(Slot a_slot);

	/// A slot's live [BudgetCaps] values; nullopt when the setting is missing.
	struct Limit
	{
		std::optional<double> cap;
		std::optional<double> msEach;
	};
	using Limits = std::array<Limit, kSlotCount>;

	/// a_value as the decimal it was written as (0.021f reads 0.021, not 0.0209999993), for INI floats shown in JSON.
	double FloatAsDecimal(float a_value);

	/// Sum of count * ms cost over every slot that has a cost, as the engine's EstimateCellBudgetCost adds it.
	double EstimatedMs(const Counts& a_counts, const Limits& a_limits);

	/// { categories: { <slot>: { count, cap?, overCap?, ms? } }, estimatedMs, maxMsPerFrame?, overMs? } for a_slots.
	json Assess(const Counts& a_counts, const std::vector<Slot>& a_slots, const Limits& a_limits, std::optional<double> a_maxMs);

	inline constexpr std::size_t kDefaultSnapshotRefs = 10;
	inline constexpr std::size_t kMaxSnapshotRefs = 50;

	/// What replay's budgetSnapshots/budgetTop ask for; top is how many of the costliest references each snapshot lists.
	struct SnapshotRequest
	{
		bool        enabled = false;
		std::size_t top = kDefaultSnapshotRefs;
	};

	/// Reads replay's budgetSnapshots/budgetTop; false with a_error naming the bad argument and its range.
	bool ParseSnapshotRequest(const json& a_args, SnapshotRequest& a_out, std::string& a_error);

	/// The inspect kind=budget scope=cell step that snapshots a checkpoint's cell, listing a_top costliest references.
	json SnapshotStep(std::string_view a_checkpointId, std::size_t a_top);
}
