#pragma once

#include "core/SceneBudgetLogic.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_set>

namespace RE
{
	class NiAVObject;
	class NiLight;
}

namespace dvb::SceneBudget
{
	using IsActiveLight = std::function<bool(const RE::NiLight*)>;

	/// Nodes read across one or more walks, which share one node guard and count each animated base form once.
	struct Traversal
	{
		std::size_t                       visited = 0;
		bool                              complete = true;
		std::unordered_set<std::uint32_t> animatedBases;
	};

	/// Main thread. Counts a_root's subtree with the per-node rules of the engine's unused [BudgetCaps] profiler
	/// (AccumulateSceneStats) without running it; a light counts when a_isActiveLight says the renderer uses it.
	/// a_traversal counts every node read and is marked incomplete when the node guard stops the walk early.
	SceneBudgetLogic::Counts Walk(RE::NiAVObject* a_root, const IsActiveLight& a_isActiveLight, Traversal& a_traversal);

	/// The live [BudgetCaps] caps (the interior set when a_interior) and per-item ms costs.
	SceneBudgetLogic::Limits ReadLimits(bool a_interior);

	/// The live fMaxMsUsagePerFrame; nullopt when the setting is missing.
	std::optional<double> ReadMaxMs();

}
