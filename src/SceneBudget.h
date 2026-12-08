#pragma once

#include "SceneBudgetLogic.h"

#include <functional>

namespace RE
{
	class NiAVObject;
	class NiLight;
}

namespace dvb::SceneBudget
{
	using IsActiveLight = std::function<bool(const RE::NiLight*)>;

	/// Main thread. Counts a_root's subtree with the per-node rules of the engine's unused [BudgetCaps] profiler
	/// (AccumulateSceneStats) without running it; a light counts when a_isActiveLight says the renderer uses it.
	/// a_visited counts every node read.
	SceneBudgetLogic::Counts Walk(RE::NiAVObject* a_root, const IsActiveLight& a_isActiveLight, std::size_t& a_visited);

	/// Main thread. Runs the engine's own CollectSceneStats on a_root and returns its 16 counters. That code clears
	/// TES+0x158 after every node and never frees its list of animated base ids: keep it to one-off checks.
	SceneBudgetLogic::Counts RunEngine(RE::NiAVObject* a_root);
}
