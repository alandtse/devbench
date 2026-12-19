#pragma once

#include <string_view>

namespace dvb::FixedStepLogic
{
	/// The engine's BSTimer clamp, in milliseconds, for a_fps frames per game second: the game time each frame advances
	/// while it is set.
	float ClampFor(int a_fps);

	/// a_clamp as the engine records it in its history of frame deltas, in seconds.
	float DeltaSecondsFor(float a_clamp);

	/// One hold on the engine's clamp: the value devbench wrote and the value it replaced (0, or the player's iFPSClamp).
	struct Lease
	{
		float ours{ 0.0f };
		float previous{ 0.0f };
	};

	enum class Owner
	{
		kRunning,    // still needs the fixed step
		kFinished,   // done with it
		kAbandoned,  // gave up waiting on it: frames it still produces are not fixed
	};

	enum class Action
	{
		kHold,     // the owner still runs and the clamp is still ours
		kRestore,  // the owner finished: write previous back
		kAbandon,  // the owner was abandoned: write previous back and say so
		kLost,     // something else rewrote the clamp (a load, another mod): leave it and end the hold
	};

	/// What to do with a_lease this frame, given the live clamp and its owner's state.
	Action Decide(const Lease& a_lease, float a_current, Owner a_owner);

	enum class Outcome
	{
		kHolding,
		kRestored,
		kAbandoned,
		kLost,
	};

	/// The outcome as a burst reports it: a hold whose owner has finished is restored on the next frame, so until then it
	/// reads restoring, not holding.
	std::string_view OutcomeName(Outcome a_outcome, bool a_ownerRunning);
}
