#pragma once

#include "core/Json.h"
#include "core/KeyboardInputState.h"

#include <cstdint>
#include <future>

// The keyboard input seam.
//
// What the core's keyboard device (core/KeyboardInput.cpp) needs from the game: putting a key's press and release
// into the game's input, keeping a pressed key repeating every frame until its release, and the game clock a hold's
// duration is measured on. Each platform links exactly one definition of these functions.
//
// Threading: everything here is callable from any thread; the platform marshals to the game's own thread itself.
namespace dvb::kbhost
{
	/// Whether keys can be injected now (the platform's injection point is installed).
	bool Ready();

	/// What a 503 says while Ready() is false.
	const char* NotReadyReason();

	/// The injection path capabilities name, such as "Skyrim.BSInputEventQueue".
	const char* Injection();

	/// The id the game's own device reports for a key code (a scan code on Skyrim, a virtual key on Fallout 4; a
	/// mouse button's index on both), as results show it.
	std::int32_t EngineId(std::uint16_t a_code);

	/// Queues a press (a_down) or the release of a_lease's key into the game's input on the game's thread. A press
	/// keeps the key repeating every frame, with a growing heldDownSecs, until its release; a release carries
	/// a_heldSecs. The future yields { "frame": n } once the game took it and may still be pending on return.
	/// Throws ToolError(503) when the game cannot take the key now, also through the future.
	std::future<json> QueueButton(const KeyboardLease& a_lease, bool a_down, float a_heldSecs);

	/// Stops the repeats of every key whose lease generation is a_generation or older, and makes a press of such a
	/// lease that is still queued fail. Called on load and new game, possibly from the game's thread: never blocks.
	void CutRepeats(std::uint64_t a_generation) noexcept;

	/// Game time in milliseconds; only differences mean anything.
	std::int64_t GameNowMs();

	/// Blocks for a_gameMs of game time. False when a wall-clock backstop ran out first (the game stalled).
	bool SleepGameMs(int a_gameMs);
}
