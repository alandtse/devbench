#include "FixedStepLogic.h"

namespace dvb::FixedStepLogic
{
	namespace
	{
		constexpr float kMsPerSecond = 1000.0f;
	}

	float ClampFor(int a_fps)
	{
		return a_fps > 0 ? kMsPerSecond / static_cast<float>(a_fps) : 0.0f;
	}

	Action Decide(const Lease& a_lease, float a_current, bool a_ownerRunning)
	{
		if (a_current != a_lease.ours)
			return Action::kLost;
		return a_ownerRunning ? Action::kHold : Action::kRestore;
	}

	std::string_view OutcomeName(Outcome a_outcome, bool a_ownerRunning)
	{
		switch (a_outcome) {
		case Outcome::kHolding:
			return a_ownerRunning ? "holding" : "restoring";
		case Outcome::kRestored:
			return "restored";
		case Outcome::kLost:
			return "lost";
		}
		return {};
	}
}
