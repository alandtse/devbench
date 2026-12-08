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

	/// Nodes read across one or more walks, which share one node guard.
	struct Traversal
	{
		std::size_t visited = 0;
		bool        complete = true;
	};

	/// Main thread. Counts a_root's subtree with the per-node rules of the engine's unused [BudgetCaps] profiler
	/// (AccumulateSceneStats) without running it; a light counts when a_isActiveLight says the renderer uses it.
	/// a_traversal counts every node read and is marked incomplete when the node guard stops the walk early.
	SceneBudgetLogic::Counts Walk(RE::NiAVObject* a_root, const IsActiveLight& a_isActiveLight, Traversal& a_traversal);

}
