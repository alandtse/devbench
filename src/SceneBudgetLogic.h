#pragma once

#include "Json.h"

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

	/// The slots devbench's walk counts and compares with the engine's.
	const std::vector<Slot>& MeasuredSlots();

	using Counts = std::array<std::uint64_t, kSlotCount>;

	inline void Add(Counts& a_into, const Counts& a_from)
	{
		for (std::size_t i = 0; i < kSlotCount; ++i)
			a_into[i] += a_from[i];
	}

	/// { geometry: n, triangles: n, ... } for a_slots.
	json ToJson(const Counts& a_counts, const std::vector<Slot>& a_slots);

	/// One object per slot in a_slots: { own, engine, match }; `matches` is true when every slot agrees.
	json Compare(const Counts& a_own, const Counts& a_engine, const std::vector<Slot>& a_slots);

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
}
