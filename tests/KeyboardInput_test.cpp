#include "test_framework.h"

#include "core/KeyboardHost.h"
#include "core/KeyboardInput.h"
#include "core/ToolRegistry.h"

#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

// The keyboard device against a fake game: the seam below records what would reach the game's input queue. The
// device is a process-wide singleton, so every case uses its own owner and keys and leaves nothing held.

using dvb::json;
using dvb::ToolContext;
using dvb::ToolError;

namespace
{
	struct Queued
	{
		std::uint16_t scancode;
		bool          down;
		float         heldSecs;
		std::uint64_t generation;
	};

	std::mutex          g_mutex;
	std::vector<Queued> g_queued;
	bool                g_ready = true;
	std::int64_t        g_gameNowMs = 1000;
	std::uint64_t       g_cutoff = 0;

	std::vector<Queued> QueuedFor(std::uint16_t a_scancode)
	{
		std::lock_guard     lock(g_mutex);
		std::vector<Queued> out;
		for (const auto& q : g_queued)
			if (q.scancode == a_scancode)
				out.push_back(q);
		return out;
	}

	json Call(json a_args, bool a_internal = false)
	{
		a_args["device"] = "keyboard";
		ToolContext ctx;
		ctx.internal = a_internal;
		dvb::keyboard::RejectExternalCleanup(a_args, ctx);
		return dvb::keyboard::Handle(a_args, ctx);
	}

	int ErrorCode(const std::function<void()>& a_fn)
	{
		try {
			a_fn();
		} catch (const ToolError& e) {
			return e.code;
		}
		return 0;
	}

	bool WaitFor(const std::function<bool()>& a_done, int a_ms = 3000)
	{
		const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(a_ms);
		while (std::chrono::steady_clock::now() < until) {
			if (a_done())
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return a_done();
	}

	bool Held(std::uint16_t a_scancode)
	{
		for (const auto& held : Call({ { "action", "status" } })["held"])
			if (held["scancode"] == a_scancode)
				return true;
		return false;
	}
}

namespace dvb::kbhost
{
	bool        Ready() { return g_ready; }
	const char* NotReadyReason() { return "test: not ready"; }
	const char* Injection() { return "Test.Queue"; }

	std::int32_t EngineId(std::uint16_t a_code) { return EngineButtonOf(a_code).id; }

	std::future<json> QueueButton(const KeyboardLease& a_lease, bool a_down, float a_heldSecs)
	{
		{
			std::lock_guard lock(g_mutex);
			g_queued.push_back({ a_lease.key.scancode, a_down, a_heldSecs, a_lease.generation });
		}
		std::promise<json> done;
		done.set_value(json{ { "frame", 7 } });
		return done.get_future();
	}

	void CutRepeats(std::uint64_t a_generation) noexcept { g_cutoff = a_generation; }

	std::int64_t GameNowMs() { return g_gameNowMs; }

	bool SleepGameMs(int a_gameMs)
	{
		g_gameNowMs += a_gameMs;
		return true;
	}
}

TEST_CASE("keyboard: a down then an up queue a press and a release carrying the game-time hold")
{
	const json down = Call({ { "action", "down" }, { "key", "w" }, { "owner", "kb-down-up" } });
	CHECK(down["accepted"] == true);
	CHECK(down["pending"] == false);
	CHECK(down["frame"] == 7);
	CHECK(Held(0x11));
	g_gameNowMs += 1500;
	const json up = Call({ { "action", "up" }, { "key", "w" }, { "owner", "kb-down-up" } });
	CHECK(up["released"] == true);
	CHECK(!Held(0x11));
	const auto queued = QueuedFor(0x11);
	CHECK(queued.size() == 2);
	CHECK(queued[0].down);
	CHECK(queued[0].heldSecs == 0.0F);
	CHECK(!queued[1].down);
	CHECK(queued[1].heldSecs > 1.49F && queued[1].heldSecs < 1.51F);
}

TEST_CASE("keyboard: the same owner's second down is idempotent, another owner's is a conflict")
{
	Call({ { "action", "down" }, { "key", "a" }, { "owner", "kb-owner-1" } });
	const json again = Call({ { "action", "down" }, { "key", "a" }, { "owner", "kb-owner-1" } });
	CHECK(again["alreadyHeld"] == true);
	CHECK(ErrorCode([] { Call({ { "action", "down" }, { "key", "a" }, { "owner", "kb-owner-2" } }); }) == 409);
	CHECK(ErrorCode([] { Call({ { "action", "up" }, { "key", "a" }, { "owner", "kb-owner-2" } }); }) == 409);
	Call({ { "action", "up" }, { "key", "a" }, { "owner", "kb-owner-1" } });
	CHECK(QueuedFor(0x1E).size() == 2);
}

TEST_CASE("keyboard: a tap presses, waits its duration in game time and releases")
{
	const auto before = g_gameNowMs;
	const json tap = Call({ { "action", "tap" }, { "key", "tab" }, { "owner", "kb-tap" }, { "durationMs", 80 } });
	CHECK(tap["up"]["released"] == true);
	CHECK(g_gameNowMs - before == 80);
	const auto queued = QueuedFor(0x0F);
	CHECK(queued.size() == 2);
	CHECK(queued[0].down);
	CHECK(!queued[1].down);
	CHECK(!Held(0x0F));
}

TEST_CASE("keyboard: an unbalanced sequence is rejected before anything is queued")
{
	const auto code = ErrorCode([] {
		Call({ { "action", "sequence" }, { "owner", "kb-seq-bad" },
			{ "events", json::array({ json{ { "action", "down" }, { "key", "leftShift" } }, json{ { "action", "tap" }, { "key", "e" } } }) } });
	});
	CHECK(code == 400);
	CHECK(QueuedFor(0x2A).empty());
	CHECK(QueuedFor(0x12).empty());
}

TEST_CASE("keyboard: a balanced sequence runs its events in order")
{
	const json result = Call({ { "action", "sequence" }, { "owner", "kb-seq" },
		{ "events", json::array({ json{ { "action", "down" }, { "key", "leftControl" } },
						json{ { "action", "tap" }, { "key", "c" } },
						json{ { "action", "up" }, { "key", "leftControl" } } }) } });
	CHECK(result["eventsRun"] == 3);
	std::vector<std::pair<std::uint16_t, bool>> order;
	{
		std::lock_guard lock(g_mutex);
		for (const auto& q : g_queued)
			if (q.scancode == 0x1D || q.scancode == 0x2E)
				order.emplace_back(q.scancode, q.down);
	}
	const std::vector<std::pair<std::uint16_t, bool>> expected{ { 0x1D, true }, { 0x2E, true }, { 0x2E, false }, { 0x1D, false } };
	CHECK(order == expected);
}

TEST_CASE("keyboard: releaseAll releases only the caller's keys")
{
	Call({ { "action", "down" }, { "key", "j" }, { "owner", "kb-all-1" } });
	Call({ { "action", "down" }, { "key", "k" }, { "owner", "kb-all-2" } });
	const json result = Call({ { "action", "releaseAll" }, { "owner", "kb-all-1" } });
	CHECK(result["released"].size() == 1);
	CHECK(!Held(0x24));
	CHECK(Held(0x25));
	Call({ { "action", "up" }, { "key", "k" }, { "owner", "kb-all-2" } });
}

TEST_CASE("keyboard: an external caller cannot force a release or release every owner")
{
	CHECK(ErrorCode([] { Call({ { "action", "up" }, { "key", "l" }, { "owner", "kb-ext" }, { "force", true } }); }) == 403);
	CHECK(ErrorCode([] { Call({ { "action", "releaseAll" }, { "owner", "kb-ext" }, { "all", true } }); }) == 403);
	CHECK(ErrorCode([] { Call({ { "action", "releaseAll" }, { "owner", "kb-ext" }, { "all", true } }, true); }) == 0);
}

TEST_CASE("keyboard: nothing is queued while the game is not ready")
{
	g_ready = false;
	CHECK(ErrorCode([] { Call({ { "action", "down" }, { "key", "m" }, { "owner", "kb-ready" } }); }) == 503);
	g_ready = true;
	CHECK(QueuedFor(0x32).empty());
	CHECK(dvb::keyboard::Capabilities()["injection"] == "Test.Queue");
}

TEST_CASE("keyboard: a hold is released when its lease expires")
{
	Call({ { "action", "down" }, { "key", "n" }, { "owner", "kb-expire" }, { "maxHoldMs", 100 } });
	CHECK(Held(0x31));
	CHECK(WaitFor([] { return !Held(0x31); }));
	const auto queued = QueuedFor(0x31);
	CHECK(queued.size() == 2);
	CHECK(!queued.back().down);
}

TEST_CASE("keyboard: a load cuts the repeats and releases every key held before it")
{
	Call({ { "action", "down" }, { "key", "o" }, { "owner", "kb-load" } });
	const auto generation = QueuedFor(0x18).back().generation;
	dvb::keyboard::ReleaseForLifecycle();
	CHECK(g_cutoff == generation);
	CHECK(WaitFor([] { return !Held(0x18); }));
}
