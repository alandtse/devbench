#pragma once

#include "core/Json.h"

#include <cstdint>
#include <vector>

/// Answers the user32 imports of the SKSE plugins, whose overlays (Dear ImGui menus) ask Windows for pointer and keys:
/// with what devbench leases and holds, else with the real ones. Pointer, keys and window order of the user stay.
namespace dvb::OverlayInput
{
	/// Answers the imports of every SKSE plugin loaded by now. Called when input is injected, never on the game's thread.
	void Attach();

	/// Publishes the key codes (core/KeyboardInputState.h) devbench holds. Input thread, once a poll.
	void SetHeldKeys(const std::vector<std::uint16_t>& a_codes);

	/// Leases the pointer the overlays of a_window see: a point in screen pixels, for a_ms.
	void LeasePointer(HWND a_window, POINT a_screen, int a_ms);

	void ReleasePointer() noexcept;

	/// The lease as results show it: { "active", "remainingMs", "plugins" } (plugins = how many ask here now).
	json Status();
}
