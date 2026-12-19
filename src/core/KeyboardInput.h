#pragma once

#include "core/Json.h"

#include <cstddef>

namespace dvb
{
	class EventBus;
	struct ToolContext;
}

// The `input` tool's keyboard device (contract v1), shared by every platform: owned, bounded holds of keys and
// mouse buttons, taps, balanced sequences and their automatic release. The game is reached through
// core/KeyboardHost.h; each platform's input tool routes device='keyboard' here and adds the result of
// Capabilities() to its own capabilities.
namespace dvb::keyboard
{
	inline constexpr int         kContractVersion = 1;
	inline constexpr int         kDefaultTapMs = 50;
	inline constexpr int         kDefaultMaxHoldMs = 5000;
	inline constexpr int         kMaximumMaxHoldMs = 60000;
	inline constexpr std::size_t kMaximumHeldKeys = 8;
	inline constexpr std::size_t kMaximumSequenceEvents = 128;
	inline constexpr int         kMaximumSequenceMs = 30000;

	/// Where input.keyboard events go. Set once at registration.
	void SetEvents(EventBus& a_events);

	/// The `input` tool's contract name and version, as every input result carries it.
	json Contract();

	/// capabilities.keyboard: readiness, limits, actions and the key catalog.
	json Capabilities();

	/// Answers device='keyboard': status, down, up, tap, sequence, releaseAll.
	json Handle(const json& a_args, const ToolContext& a_ctx);

	/// Throws ToolError(403) when an external caller sets the cleanup flags only internal callers may use (force,
	/// all), whatever the device.
	void RejectExternalCleanup(const json& a_args, const ToolContext& a_ctx);

	/// Releases every key held before now, off the calling thread: called on load and new game from the game's
	/// thread, so it never waits or locks there.
	void ReleaseForLifecycle() noexcept;
}
