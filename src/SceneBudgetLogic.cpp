#include "SceneBudgetLogic.h"

#include <algorithm>

namespace dvb::SceneBudgetLogic
{
	namespace
	{
		constexpr std::array<std::string_view, kSlotCount> kNames{
			"refs", "actorRefs", "activeRefs", "animatedObjects",
			"particles", "emitters", "geometry", "triangles",
			"water", "geometryMemory", "textureMemory", "waterMemory",
			"lights", "lightExcessGeometry", "decals", "havokTriCost"
		};
	}

	std::string_view SlotName(Slot a_slot)
	{
		const auto i = static_cast<std::size_t>(a_slot);
		return i < kSlotCount ? kNames[i] : std::string_view{};
	}

	const std::vector<Slot>& MeasuredSlots()
	{
		static const std::vector<Slot> slots{ Slot::kParticles, Slot::kEmitters, Slot::kGeometry, Slot::kTriangles,
			Slot::kGeometryMemory, Slot::kLights, Slot::kDecals, Slot::kHavokTriCost };
		return slots;
	}

	json ToJson(const Counts& a_counts, const std::vector<Slot>& a_slots)
	{
		json out = json::object();
		for (const auto slot : a_slots)
			out[std::string(SlotName(slot))] = a_counts[static_cast<std::size_t>(slot)];
		return out;
	}

	json Compare(const Counts& a_own, const Counts& a_engine, const std::vector<Slot>& a_slots)
	{
		json slots = json::object();
		bool all = true;
		for (const auto slot : a_slots) {
			const auto i = static_cast<std::size_t>(slot);
			const bool match = a_own[i] == a_engine[i];
			all = all && match;
			slots[std::string(SlotName(slot))] = json{ { "own", a_own[i] }, { "engine", a_engine[i] }, { "match", match } };
		}
		return json{ { "matches", all }, { "slots", std::move(slots) } };
	}

	std::optional<Scope> ParseScope(std::string_view a_scope)
	{
		if (a_scope.empty() || a_scope == "ref")
			return Scope::kRef;
		if (a_scope == "cell")
			return Scope::kCell;
		return std::nullopt;
	}

	std::optional<Slot> ParseSortSlot(std::string_view a_name)
	{
		if (a_name.empty())
			return Slot::kTriangles;
		for (const auto slot : MeasuredSlots())
			if (SlotName(slot) == a_name)
				return slot;
		return std::nullopt;
	}

	void OrderByCost(std::vector<RefTotal>& a_refs, Slot a_sort)
	{
		const auto i = static_cast<std::size_t>(a_sort);
		std::stable_sort(a_refs.begin(), a_refs.end(), [i](const RefTotal& a, const RefTotal& b) {
			if (a.counts[i] != b.counts[i])
				return a.counts[i] > b.counts[i];
			return a.label < b.label;
		});
	}
}
