#pragma once

#include "core/FixedStepLogic.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dvb::FixedStep
{
	/// Any thread but the main thread. Holds the engine's BSTimer clamp at a_fps frames per game second while
	/// a_ownerState reports kRunning and Cancel(a_owner) was not called, then writes back the value it replaced unless
	/// something else rewrote it first. Returns once the main thread has applied it. Throws ToolError 409 while another
	/// hold exists or when the hold ended before it was applied, 503 without a timer, 504 when the main thread does not
	/// apply it in time.
	void Begin(int a_fps, const std::string& a_owner, std::function<FixedStepLogic::Owner()> a_ownerState);

	/// Ends a_owner's hold on the next frame.
	void Cancel(std::string_view a_owner);

	/// Main thread, once per engine frame (driven by GameClock::Tick): applies, checks and restores the hold.
	void Reconcile();

	/// The last known outcome of a_owner's hold; nullopt when it never had one.
	std::optional<FixedStepLogic::Outcome> OutcomeOf(std::string_view a_owner);
}
