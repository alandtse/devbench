#include "FixedStep.h"

#include "GameClock.h"
#include "ToolRegistry.h"

#include <RE/B/BSTimer.h>

#include <chrono>
#include <condition_variable>
#include <format>
#include <map>
#include <mutex>

namespace dvb::FixedStep
{
	namespace
	{
		using FixedStepLogic::Action;
		using FixedStepLogic::Outcome;

		constexpr auto        kApplyTimeout = std::chrono::milliseconds(2000);
		constexpr std::size_t kMaxRememberedOutcomes = 32;

		struct Hold
		{
			std::string           owner;
			FixedStepLogic::Lease lease;
			std::function<bool()> ownerRunning;
			bool                  applied{ false };
			bool                  cancelled{ false };
		};

		std::mutex                     g_mutex;
		std::condition_variable        g_appliedCv;
		std::optional<Hold>            g_hold;
		std::map<std::string, Outcome> g_outcomes;

		// Called with g_mutex held.
		void Finish(Outcome a_outcome)
		{
			g_outcomes[g_hold->owner] = a_outcome;
			while (g_outcomes.size() > kMaxRememberedOutcomes)
				g_outcomes.erase(g_outcomes.begin());
			g_hold.reset();
			GameClock::Disengage();
		}
	}

	void Begin(int a_fps, const std::string& a_owner, std::function<bool()> a_ownerRunning)
	{
		if (!RE::BSTimer::GetSingleton())
			throw ToolError(503, "fixed step: the engine timer is not available yet");
		std::unique_lock lock(g_mutex);
		if (g_hold)
			throw ToolError(409, std::format("fixed step: '{}' already holds the engine's frame step", g_hold->owner));
		g_hold = Hold{ a_owner, { FixedStepLogic::ClampFor(a_fps), 0.0f }, std::move(a_ownerRunning) };
		g_outcomes[a_owner] = Outcome::kHolding;
		GameClock::Engage();
		if (!g_appliedCv.wait_for(lock, kApplyTimeout, [&] { return !g_hold || g_hold->owner != a_owner || g_hold->applied; })) {
			g_hold->cancelled = true;
			throw ToolError(504, "fixed step: the main thread did not apply the frame step in time");
		}
	}

	void Cancel(std::string_view a_owner)
	{
		const std::lock_guard lock(g_mutex);
		if (g_hold && g_hold->owner == a_owner)
			g_hold->cancelled = true;
	}

	void Reconcile()
	{
		std::function<bool()> ownerRunning;
		{
			const std::lock_guard lock(g_mutex);
			if (!g_hold)
				return;
			auto* timer = RE::BSTimer::GetSingleton();
			if (!timer)
				return;
			if (!g_hold->applied) {
				if (g_hold->cancelled) {
					Finish(Outcome::kRestored);
					return;
				}
				g_hold->lease.previous = timer->clamp;
				timer->clamp = g_hold->lease.ours;
				g_hold->applied = true;
				g_appliedCv.notify_all();
				return;
			}
			if (!g_hold->cancelled)
				ownerRunning = g_hold->ownerRunning;
		}
		// The owner's check takes its own lock, so it runs outside this one.
		const bool running = ownerRunning && ownerRunning();

		const std::lock_guard lock(g_mutex);
		auto*                 timer = RE::BSTimer::GetSingleton();
		if (!g_hold || !timer)
			return;
		switch (FixedStepLogic::Decide(g_hold->lease, timer->clamp, running && !g_hold->cancelled)) {
		case Action::kHold:
			return;
		case Action::kRestore:
			timer->clamp = g_hold->lease.previous;
			Finish(Outcome::kRestored);
			return;
		case Action::kLost:
			Finish(Outcome::kLost);
			return;
		}
	}

	std::optional<FixedStepLogic::Outcome> OutcomeOf(std::string_view a_owner)
	{
		const std::lock_guard lock(g_mutex);
		if (const auto it = g_outcomes.find(std::string(a_owner)); it != g_outcomes.end())
			return it->second;
		return std::nullopt;
	}
}
