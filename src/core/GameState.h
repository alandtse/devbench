#pragma once

#include <string>
#include <vector>

namespace dvb::game
{
	// The game's global frame counter (read-only, hook-free). devbench takes no per-frame
	// hook by design, so this reads the same engine global CS uses
	// (REL::RelocationID(525008, 411489)) — a plain int incremented by the main loop. Stamped
	// onto events / recording samples / inspect so they can be synced to a Tracy or CS capture.
	// Returns -1 if the address can't be resolved (e.g. id absent on this runtime).
	int CurrentFrame();

	/// File names of the regular and light plugins the game has loaded, as UTF-8; empty before it has
	/// loaded them. Main thread only.
	std::vector<std::string> LoadedPluginNames();
}
