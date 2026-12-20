#include "core/InspectLogic.h"

#include <algorithm>
#include <cctype>
#include <tuple>

namespace dvb::InspectLogic
{
	std::optional<LightsScope> ParseLightsScope(std::string_view a_scope)
	{
		if (a_scope.empty() || a_scope == "ref")
			return LightsScope::kRef;
		if (a_scope == "scene")
			return LightsScope::kScene;
		return std::nullopt;
	}

	std::vector<std::string> TraversalBudget::TruncatedBy() const
	{
		std::vector<std::string> out;
		if (m_nodesExhausted)
			out.emplace_back("nodes");
		if (m_parentsExhausted)
			out.emplace_back("parentSteps");
		if (m_outputExhausted)
			out.emplace_back("output");
		return out;
	}

	void OrderScene(std::vector<SceneEntry>& a_entries)
	{
		std::stable_sort(a_entries.begin(), a_entries.end(), [](const SceneEntry& a, const SceneEntry& b) {
			if (a.distance.has_value() != b.distance.has_value())
				return a.distance.has_value();
			if (a.distance && *a.distance != *b.distance)
				return *a.distance < *b.distance;
			return std::tie(a.name, a.path, a.x, a.y, a.z) < std::tie(b.name, b.path, b.x, b.y, b.z);
		});
	}

	bool ArtAttachedOrNoSpell(const HandObservation& a_hand)
	{
		return !a_hand.holdsSpell || (a_hand.casterPresent && a_hand.artAttached);
	}

	namespace
	{
		bool HandReady(const HandObservation& a_hand)
		{
			if (!a_hand.holdsSpell)
				return true;
			return a_hand.casterPresent && a_hand.artAttached && !a_hand.artLoading && !a_hand.artPending && a_hand.artNodePresent;
		}
	}

	bool HandsReady(const HandsObservation& a_hands)
	{
		return a_hands.settledDrawn && HandReady(a_hands.left) && HandReady(a_hands.right);
	}

	bool NameMatches(std::string_view a_name, std::string_view a_filter)
	{
		if (a_filter.empty())
			return true;
		const auto it = std::search(a_name.begin(), a_name.end(), a_filter.begin(), a_filter.end(),
			[](unsigned char l, unsigned char r) { return std::tolower(l) == std::tolower(r); });
		return it != a_name.end();
	}

	std::string BackgroundWarning(bool a_focused, std::optional<bool> a_alwaysActive)
	{
		if (a_focused || !a_alwaysActive || *a_alwaysActive)
			return {};
		return "the game window is in the background and bAlwaysActive is off, so the engine pauses; "
			   "run game setAlwaysActive or set [General] bAlwaysActive=1";
	}
}
