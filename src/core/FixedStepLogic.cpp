#include "core/FixedStepLogic.h"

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

	float DeltaSecondsFor(float a_clamp)
	{
		return a_clamp / kMsPerSecond;
	}

	Action Decide(const Lease& a_lease, float a_current, Owner a_owner)
	{
		if (a_current != a_lease.ours)
			return Action::kLost;
		switch (a_owner) {
		case Owner::kRunning:
			return Action::kHold;
		case Owner::kAbandoned:
			return Action::kAbandon;
		case Owner::kFinished:
			break;
		}
		return Action::kRestore;
	}

	std::string_view OutcomeName(Outcome a_outcome, bool a_ownerRunning)
	{
		switch (a_outcome) {
		case Outcome::kHolding:
			return a_ownerRunning ? "holding" : "restoring";
		case Outcome::kRestored:
			return "restored";
		case Outcome::kAbandoned:
			return "abandoned";
		case Outcome::kLost:
			return "lost";
		}
		return {};
	}
}
