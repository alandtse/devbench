#include "SceneBudgetLogic.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <string>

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

		constexpr std::array<std::string_view, kSlotCount> kSettingStems{
			"RefCount", "ActorRefCount", "ActiveRefCount", "AnimatedObjectsCount",
			"ParticlesCount", "EmittersCount", "GeometryCount", "TriangleCount",
			"WaterCount", "GeometryMemory", "TextureMemory", "WaterMemory",
			"LightCount", "LightExcessGeometry", "DecalCount", "HavokTriCount"
		};

		constexpr std::string_view kSettingSection = ":BudgetCaps";

		constexpr double kNanosecondsPerMs = 1e6;

		double RoundToNanoseconds(double a_ms) { return std::round(a_ms * kNanosecondsPerMs) / kNanosecondsPerMs; }

		bool IsMemorySlot(Slot a_slot)
		{
			return a_slot == Slot::kGeometryMemory || a_slot == Slot::kTextureMemory || a_slot == Slot::kWaterMemory;
		}
	}

	std::string CapSetting(Slot a_slot, bool a_interior)
	{
		const auto i = static_cast<std::size_t>(a_slot);
		if (i >= kSlotCount)
			return {};
		return std::string("u").append(kSettingStems[i]).append(a_interior ? "Interior" : "").append(kSettingSection);
	}

	std::string MsCostSetting(Slot a_slot)
	{
		const auto i = static_cast<std::size_t>(a_slot);
		if (i >= kSlotCount || IsMemorySlot(a_slot))
			return {};
		return std::string("fMs").append(kSettingStems[i]).append(kSettingSection);
	}

	double FloatAsDecimal(float a_value)
	{
		char       buffer[32];
		const auto result = std::to_chars(buffer, buffer + sizeof(buffer), a_value);
		return result.ec == std::errc{} ? std::stod(std::string(buffer, result.ptr)) : static_cast<double>(a_value);
	}

	double EstimatedMs(const Counts& a_counts, const Limits& a_limits)
	{
		double ms = 0.0;
		for (std::size_t i = 0; i < kSlotCount; ++i)
			if (a_limits[i].msEach)
				ms += static_cast<double>(a_counts[i]) * *a_limits[i].msEach;
		return RoundToNanoseconds(ms);
	}

	json Assess(const Counts& a_counts, const std::vector<Slot>& a_slots, const Limits& a_limits, std::optional<double> a_maxMs)
	{
		json categories = json::object();
		for (const auto slot : a_slots) {
			const auto  i = static_cast<std::size_t>(slot);
			const auto& limit = a_limits[i];
			json        entry{ { "count", a_counts[i] } };
			if (limit.cap) {
				entry["cap"] = *limit.cap;
				entry["overCap"] = static_cast<double>(a_counts[i]) > *limit.cap;
			}
			if (limit.msEach)
				entry["ms"] = RoundToNanoseconds(static_cast<double>(a_counts[i]) * *limit.msEach);
			categories[std::string(SlotName(slot))] = std::move(entry);
		}
		const double ms = EstimatedMs(a_counts, a_limits);
		json         out{ { "categories", std::move(categories) }, { "estimatedMs", ms } };
		if (a_maxMs) {
			out["maxMsPerFrame"] = *a_maxMs;
			out["overMs"] = ms > *a_maxMs;
		}
		return out;
	}

	std::string_view SlotName(Slot a_slot)
	{
		const auto i = static_cast<std::size_t>(a_slot);
		return i < kSlotCount ? kNames[i] : std::string_view{};
	}

	const std::vector<Slot>& MeasuredSlots()
	{
		static const std::vector<Slot> slots{ Slot::kRefs, Slot::kActorRefs, Slot::kActiveRefs, Slot::kAnimatedObjects, Slot::kParticles, Slot::kEmitters, Slot::kGeometry, Slot::kTriangles,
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

	bool ParseSnapshotRequest(const json& a_args, SnapshotRequest& a_out, std::string& a_error)
	{
		a_out = SnapshotRequest{};
		if (const auto it = a_args.find("budgetSnapshots"); it != a_args.end()) {
			if (!it->is_boolean()) {
				a_error = "replay: 'budgetSnapshots' must be a boolean";
				return false;
			}
			a_out.enabled = it->get<bool>();
		}
		if (!a_out.enabled)
			return true;

		const auto top = a_args.find("budgetTop");
		if (top == a_args.end())
			return true;
		const auto value = top->is_number_integer() ? top->get<std::int64_t>() : -1;
		if (value < 0 || value > static_cast<std::int64_t>(kMaxSnapshotRefs)) {
			a_error = std::format("replay: 'budgetTop' must be an integer 0..{}", kMaxSnapshotRefs);
			return false;
		}
		a_out.top = static_cast<std::size_t>(value);
		return true;
	}

	json SnapshotStep(std::string_view a_checkpointId, std::size_t a_top)
	{
		return json{
			{ "tool", "inspect" },
			{ "label", "budget:" + std::string(a_checkpointId) },
			{ "args", json{ { "kind", "budget" }, { "scope", "cell" }, { "limit", a_top } } },
		};
	}
}
