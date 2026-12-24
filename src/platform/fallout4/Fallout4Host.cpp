// The Fallout 4 / Fallout 4 VR side of the core's platform seam (src/core/Host.h,
// src/core/Log.h, src/core/GameState.h). One translation unit, three small
// definitions — if this file grows, whatever was added probably belongs in a tool.

#include "core/GameState.h"
#include "core/GameText.h"
#include "core/Host.h"
#include "core/Log.h"

#include "Version.h"

#include <filesystem>

namespace
{
	void SpdlogSink(dvb::dlog::Level a_level, std::string_view a_message)
	{
		switch (a_level) {
		case dvb::dlog::Level::trace:
			logs::trace("{}", a_message);
			break;
		case dvb::dlog::Level::debug:
			logs::debug("{}", a_message);
			break;
		case dvb::dlog::Level::info:
			logs::info("{}", a_message);
			break;
		case dvb::dlog::Level::warn:
			logs::warn("{}", a_message);
			break;
		case dvb::dlog::Level::error:
			logs::error("{}", a_message);
			break;
		case dvb::dlog::Level::critical:
			logs::critical("{}", a_message);
			break;
		}
	}

	std::string ExeBasename()
	{
		char        path[MAX_PATH]{};
		const DWORD len = ::GetModuleFileNameA(nullptr, path, MAX_PATH);
		if (len == 0 || len == MAX_PATH)
			return {};
		return std::filesystem::path(path).filename().string();
	}
}

namespace dvb::platform
{
	// Called first thing in F4SEPlugin_Load, before LoadConfig (which needs DataDir
	// and DefaultPort) and before anything logs through the core.
	void InstallHost()
	{
		dlog::SetSink(&SpdlogSink);
		host::Install(host::Identity{
			.game = "fallout4",
			.extender = "F4SE",
			.exe = ExeBasename(),
			.version = DEVBENCH_VERSION_STRING,
			.vr = REL::Module::IsVR(),
		});
	}
}

namespace dvb::game
{
	// BSGraphics::State::frameCount — the engine's own per-frame counter, read
	// hook-free, mirroring what the Skyrim platform does with its equivalent global.
	// devbench takes no per-frame hook by design; this number is what lets
	// `GET /api/health` tell "main thread busy" from "main thread hung" without one.
	//
	// The state block is FO4-CommonLib's BSGraphics::State singleton, RelocationID(600795,
	// 2704621): old-gen and next-gen IDs (1.11.x takes next-gen's), and VR's address
	// library maps 600795 too (0x65A2AB0 on 1.2.72, the offset measured in the FO4VR scope
	// investigation). The value is plausibility-gated below rather than trusted outright.
	//
	// Returns -1 when the address cannot be resolved or the value fails the gate. The
	// core treats -1 as "no frame signal" and degrades gracefully (health reports the
	// pending/last-completed markers without the hung-vs-busy discrimination).
	int CurrentFrame()
	{
		// Resolve once; the address is stable for the process lifetime.
		static std::uint32_t* counter = []() -> std::uint32_t* {
			constexpr std::uintptr_t kFrameCountField = 0x98;  // BSGraphics::State::frameCount

			std::uintptr_t state = 0;
			try {
				state = REL::RelocationID(600795, 2704621).address();
			} catch (...) {
				return nullptr;
			}
			if (!state)
				return nullptr;
			return reinterpret_cast<std::uint32_t*>(state + kFrameCountField);
		}();

		if (!counter)
			return -1;

		// The main loop writes this while we read it off the listener thread;
		// atomic_ref makes that read well-defined (a raw load is a formal data race
		// the compiler is free to hoist).
		const std::uint32_t raw = std::atomic_ref<std::uint32_t>(*counter).load(std::memory_order_relaxed);

		// Plausibility gate. A frame counter is a small monotonically-rising integer;
		// anything above ~2 years of continuous play at 144 Hz means the offset is
		// wrong on this build, and reporting a garbage number as a frame is worse than
		// reporting none (the stall watchdog would act on it).
		constexpr std::uint32_t kImplausible = 0x40000000;
		if (raw >= kImplausible)
			return -1;
		return static_cast<int>(raw);
	}

	std::vector<std::string> LoadedPluginNames()
	{
		std::vector<std::string> names;
		// GetSingleton's default argument caches VR's plugin list on its first call, which must not be before data load.
		auto* dh = RE::TESDataHandler::GetSingleton(false);
		if (!dh)
			return names;
		for (const auto* file : dh->files)
			if (file && file->IsActive())
				names.push_back(FromGame(file->GetFilename()));
		return names;
	}
}

namespace dvb::host
{
	std::filesystem::path LogDir()
	{
		auto dir = F4SE::log::log_directory();
		if (!dir)
			return {};
		// F4SEVR's resolver can land on the flat-rim folder. The plugin's own log file
		// comes from here too, so the `log` tool and the log file agree.
		const auto gamePath = REL::Module::IsVR() ? "Fallout4VR/F4SE" : "Fallout4/F4SE";
		if (!dir->generic_string().ends_with(gamePath))
			return dir->parent_path().append(gamePath);
		return *dir;
	}

	/**
	 * Sets Main::quitGame, the flag the console's qqq sets; the main loop then runs the
	 * engine's own shutdown. The offset (+0x24) is CommonLibF4's flat layout, so the block
	 * is checked by content first: the eight state flags at +0x24 read 0 or 1 and hwnd
	 * is a live window. A layout that fails the check is refused, not written.
	 */
	std::string RequestQuit()
	{
		auto* main = RE::Main::GetSingleton();
		if (!main)
			return "the engine's Main singleton is null";
		const auto* flags = reinterpret_cast<const std::uint8_t*>(&main->quitGame);
		for (int i = 0; i < 8; ++i) {
			if (flags[i] > 1)
				return std::format("Main+0x{:X} reads {} where a flag (0 or 1) was expected; the layout differs on this runtime", 0x24 + i, flags[i]);
		}
		if (!::IsWindow(reinterpret_cast<::HWND>(main->hwnd)))
			return "Main::hwnd is not a window; the layout differs on this runtime";
		main->quitGame = true;
		return {};
	}
}
