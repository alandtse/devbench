#include "core/GameState.h"

#include "core/GameText.h"

#include <RE/Skyrim.h>

#include <atomic>

namespace dvb::game
{
	int CurrentFrame()
	{
		// Resolve once (RelocationID lookup is not free); the address is stable for the
		// process. First call happens well after load, so the address library is ready.
		static int32_t* counter = []() -> int32_t* {
			try {
				return reinterpret_cast<int32_t*>(REL::RelocationID(525008, 411489).address());
			} catch (...) {
				return nullptr;
			}
		}();
		// The engine main loop writes this global while we read it off the listener thread;
		// atomic_ref makes that read well-defined (a raw *counter is a formal data race the
		// compiler may cache/hoist).
		return counter ? std::atomic_ref<int32_t>(*counter).load(std::memory_order_relaxed) : -1;
	}

	std::vector<std::string> LoadedPluginNames()
	{
		std::vector<std::string> names;
		auto*                    dh = RE::TESDataHandler::GetSingleton();
		if (!dh)
			return names;
		const auto add = [&](const RE::TESFile* const* a_files, std::size_t a_count) {
			for (std::size_t i = 0; i < a_count; ++i)
				if (a_files[i])
					names.push_back(FromGame(a_files[i]->GetFilename()));
		};
		add(dh->GetLoadedMods(), dh->GetLoadedModCount());
		add(dh->GetLoadedLightMods(), dh->GetLoadedLightModCount());
		return names;
	}
}
