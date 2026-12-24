#include "GameEvents_Fallout4.h"
#include "Tools_Fallout4.h"

#include "core/Config.h"
#include "core/GameState.h"
#include "core/Host.h"
#include "core/HostApi.h"
#include "core/KeyboardInput.h"
#include "core/SavePluginCheck.h"
#include "core/Server.h"
#include "core/VRInput.h"
#include "core/tools/CommonTools.h"
#include "core/tools/GfxTools.h"

#include "Version.h"

#include <intrin.h>
#include <memory>
#include <set>
#include <spdlog/sinks/basic_file_sink.h>
#include <thread>

// Load-order-proof interface entry (see HostApi::GetApiEntry). A consumer does
// GetModuleHandle("devbench.dll") + GetProcAddress("DevBench_GetApiFunction"),
// calls it, and receives the same GetApi the message handshake would deliver. The
// return address names the caller's module for `inspect kind='registrants'`.
extern "C" __declspec(dllexport) void* DevBench_GetApiFunction()
{
	return dvb::HostApi::GetApiEntry(_ReturnAddress());
}

// The same route for DevBenchAPI::DevBenchMainThreadApi (DevBenchAPI.h says why it is
// a separate service). A devbench without it has no such export, so GetProcAddress
// answers null: "not supported", never a bad call.
extern "C" __declspec(dllexport) const void* DevBench_GetMainThreadApi()
{
	return dvb::HostApi::GetMainThreadEntry(_ReturnAddress());
}

// devbench, Fallout 4 / Fallout 4 VR entry point.
//
// One DLL serves every runtime (old-gen 1.10.163, next-gen 1.10.984, 1.11.x, VR 1.2.72):
// FO4-CommonLib's cross build resolves per-runtime addresses at load, as CommonLibSSE-NG
// does for Skyrim SE/AE/VR, so there is no separate VR build to keep in step.

namespace
{
	// Process-lifetime: do not join server threads during DLL detach.
	dvb::Server* g_server = nullptr;

	// The config's alwaysActive, kept until the INI settings exist (ApplyAlwaysActive).
	bool g_alwaysActive = false;

	/**
	 * Forces [General] bAlwaysActive on in the running engine (not the INI file), once, when
	 * the config asks: flat Fallout 4 stops its main loop while unfocused, so every main-thread
	 * tool would time out with the game in the background. VR never pauses. Main thread.
	 */
	void ApplyAlwaysActive()
	{
		static bool applied = false;
		if (!g_alwaysActive || applied)
			return;
		applied = true;
		if (auto* setting = RE::GetINISetting("bAlwaysActive:General")) {
			setting->SetBinary(true);
			logs::info("devbench: bAlwaysActive forced on (alwaysActive config)");
		} else {
			logs::warn("devbench: alwaysActive requested but bAlwaysActive:General is unavailable");
		}
	}

	void InitLogging()
	{
		// The host seam's folder, with its fix for F4SEVR's resolver landing on the wrong game.
		auto path = dvb::host::LogDir();
		if (path.empty())
			return;

		path /= "devbench.log";
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path.string(), true);
		auto log = std::make_shared<spdlog::logger>("global", std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(log));
		spdlog::set_pattern("[%H:%M:%S.%e] [%^%L%$] %v");
	}

	void ApplyLogLevel(const std::string& a_level)
	{
		const auto lvl = spdlog::level::from_str(a_level);  // unknown string → 'off'; guard that
		const auto resolved = (lvl == spdlog::level::off && a_level != "off") ? spdlog::level::info : lvl;
		if (resolved == spdlog::level::off && a_level != "off")
			logs::warn("devbench: unknown logLevel '{}' — keeping info", a_level);
		spdlog::set_level(resolved);
		spdlog::flush_on(resolved);
	}

	void StartServer()
	{
		if (g_server)  // one server per process, whichever message got here first
			return;

		const dvb::Config cfg = dvb::LoadConfig();
		ApplyLogLevel(cfg.logLevel);
		if (!cfg.enabled) {
			logs::info("devbench: server disabled via config; not starting");
			return;
		}

		dvb::tools::SetAllowMemoryWrites(cfg.allowMemoryWrites);
		g_alwaysActive = cfg.alwaysActive;
		// autoDismissMenus (Skyrim's modal watch) is a shared key this platform does not
		// implement yet. Say so, rather than accept the key and quietly do nothing with it.
		// disableVanityCamera defaults to true, so it is not warned about: Fallout simply
		// has no idle camera handling.
		if (!cfg.autoDismissMenus.empty())
			logs::warn("devbench: autoDismissMenus is not implemented on Fallout 4 yet; ignored");

		g_server = new dvb::Server("127.0.0.1", cfg.port);
		g_server->Events().SetFrameProvider(&dvb::game::CurrentFrame);
		g_server->Tools().SetStrictArgs(cfg.strictToolArgs);
		g_server->SetAllowedOrigins(cfg.allowedOrigins);
		// Tools are registered BEFORE Start() so they appear on both transports from
		// the very first request rather than racing a client that connects instantly.
		dvb::tools::RegisterCommonTools(g_server->Tools(), g_server->Events());
		// Fallout implements the graphics seam (Device_Fallout4.cpp), so the graphics
		// tools are advertised here. A platform without that seam must not register them.
		dvb::tools::RegisterGfxTools(g_server->Tools(), g_server->Events());
		dvb::RegisterGameTools(g_server->Tools(), g_server->Events());
		// Cross-plugin C-ABI: wire the provider to this host's registry + bus BEFORE
		// Start(), so a consumer that registers a tool the instant it gets the interface
		// finds a live registry rather than racing the server's first request.
		dvb::HostApi::Init(g_server->Tools(), g_server->Events(), DEVBENCH_BUILD_NUMBER);
		// Never let a throw here escape into F4SE's message dispatch: as on Skyrim, that
		// aborts the remaining listeners and leaves every later-loaded plugin without the
		// message. A dev tool failing to start must not take the load order down with it.
		try {
			g_server->Start();
		} catch (const std::exception& e) {
			logs::error("devbench: server failed to start: {}", e.what());
			try {
				g_server->Stop();
			} catch (...) {
				logs::error("devbench: Stop() also failed");
			}
		} catch (...) {
			logs::error("devbench: server failed to start (unknown exception)");
			try {
				g_server->Stop();
			} catch (...) {
				logs::error("devbench: Stop() also failed");
			}
		}
		// Try here so the "menu" event stream starts as early as it can, but do NOT
		// assume it succeeds: RE::UI is NOT up at kPostLoad on FO4VR. The first version
		// of this asserted it was, swallowed the null, and shipped a detector that
		// reported an empty menu set through a cell transition — see the retry at
		// kGameDataReady below. (Same shape as the Skyrim platform's kInputLoaded note:
		// BSInputDeviceManager is null at kPostLoad and registering then silently
		// no-ops.) The open-menu ANSWERS do not depend on this — they read
		// RE::UI::menuMap directly — so a false here costs events, not correctness.
		dvb::InstallGameEvents(g_server->Events());
	}

	// Listener for messages from ANY plugin. The default MessageHandler is registered
	// with sender "F4SE" and therefore only receives F4SE's own messages, so a consumer
	// mod's interface dispatch would never reach us without this second registration.
	//
	// A default-constructed zstring is a string_view with data() == nullptr, which is how
	// "any sender" is spelled at the F4SE plugin-manager boundary. It is NOT written as
	// zstring{nullptr}: constructing a string_view from a null pointer runs strlen on it.
	void OnInterfaceMessage(F4SE::MessagingInterface::Message* a_msg)
	{
		if (a_msg)
			dvb::HostApi::OnInterfaceRequest(a_msg->type, a_msg->data, a_msg->sender);
	}

	// Register the any-sender listener. Called TWICE on purpose — see the block comment
	// on kPostLoad in MessageHandler. F4SE's plugin manager de-duplicates by listener
	// handle, so the second call adds only the lists the first one could not reach.
	void RegisterAnySenderListener(const char* a_when)
	{
		auto* messaging = F4SE::GetMessagingInterface();
		if (!messaging)
			return;
		if (!messaging->RegisterListener(OnInterfaceMessage, F4SE::stl::zstring{}))
			logs::warn(
				"devbench: could not listen for cross-plugin interface requests at {} — "
				"other plugins may not be able to register tools",
				a_when);
	}

	/**
	 * Installs the VR input hooks if OpenVR is up. On the last chance (kGameLoaded) a miss
	 * starts a background retry every 250 ms for up to a minute; hooks installed that late
	 * may sit behind other mods' hooks, which `input` status then reports per slot.
	 */
	void InstallVRInput(bool a_lastChance)
	{
		if (!REL::Module::IsVR() || dvb::MarkVRInputReady(g_server->Events()) || !a_lastChance)
			return;
		std::thread([] {
			for (int attempt = 0; attempt < 240; ++attempt) {
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
				if (dvb::MarkVRInputReady(g_server->Events()))
					return;
			}
			logs::warn("devbench: OpenVR interfaces never became available; VR input stays unavailable");
		}).detach();
	}

	const char* MessageName(std::uint32_t a_type)
	{
		using M = F4SE::MessagingInterface;
		switch (a_type) {
		case M::kPostLoad:
			return "kPostLoad";
		case M::kPostPostLoad:
			return "kPostPostLoad";
		case M::kPreLoadGame:
			return "kPreLoadGame";
		case M::kPostLoadGame:
			return "kPostLoadGame";
		case M::kPreSaveGame:
			return "kPreSaveGame";
		case M::kPostSaveGame:
			return "kPostSaveGame";
		case M::kDeleteGame:
			return "kDeleteGame";
		case M::kInputLoaded:
			return "kInputLoaded";
		case M::kNewGame:
			return "kNewGame";
		case M::kGameLoaded:
			return "kGameLoaded";
		case M::kGameDataReady:
			return "kGameDataReady";
		default:
			return "?";
		}
	}

	/**
	 * The `lifecycle` event an F4SE message is published as, with Skyrim's names, or null for a
	 * message that is not one. postLoadGame is how a caller knows a queued load finished.
	 */
	const char* LifecycleEvent(std::uint32_t a_type)
	{
		using M = F4SE::MessagingInterface;
		switch (a_type) {
		case M::kGameDataReady:
			return "dataLoaded";
		case M::kNewGame:
			return "newGame";
		case M::kPreLoadGame:
			return "preLoadGame";
		case M::kPostLoadGame:
			return "postLoadGame";
		case M::kPostSaveGame:
			return "saveGame";
		case M::kDeleteGame:
			return "deleteGame";
		default:
			return nullptr;
		}
	}

	void MessageHandler(F4SE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg)
			return;

		// One line per lifecycle message, once each. F4SEVR delivers kPostLoad and
		// kPostPostLoad from the plugin manager itself, but everything from kInputLoaded
		// onwards depends on an engine hook landing on the VR binary — which is exactly
		// what "the server never started" turned out to hinge on. Recording what actually
		// arrives makes the next such question a log read instead of an investigation.
		static std::set<std::uint32_t> seen;
		if (seen.insert(a_msg->type).second)
			logs::info("devbench: F4SE message {} ({})", a_msg->type, MessageName(a_msg->type));

		// kPostLoad, matching the Skyrim platform — NOT kGameDataReady as before.
		//
		// Two reasons, both measured against F4SEVR 0.6.20's PluginManager rather than
		// assumed:
		//
		// 1. kGameDataReady reaches us only if F4SEVR's GameDataReady hook landed on the
		//    VR binary. On this install it never arrived: the server never started, in a
		//    session that loaded a save. kPostLoad and kPostPostLoad are dispatched
		//    directly by the plugin manager after the load loop, with no hook involved,
		//    so they cannot fail that way.
		//
		// 2. It is the only point at which the any-sender listener can reach every
		//    plugin. F4SEVR's RegisterListener(sender = nullptr) is a SNAPSHOT: it walks
		//    the listener table AS IT EXISTS AT THAT MOMENT and appends itself to each
		//    slot. A plugin loaded later gets a fresh, empty slot, and Dispatch only ever
		//    walks the SENDER's own slot — so that plugin can never reach us, addressed
		//    or broadcast. Registering from F4SEPlugin_Load, as devbench did, covered
		//    only the handles that existed while devbench was loading.
		//
		// The tools query game state lazily, so an open port before the data handler is
		// ready is not a correctness problem — the `health` endpoint reports the frame
		// signal, which is the honest answer to "can the game answer yet".
		if (a_msg->type == F4SE::MessagingInterface::kPostLoad) {
			RegisterAnySenderListener("kPostLoad");
			StartServer();
		}

		// Retry the menu-event sink once the engine is actually up. RE::UI is null at
		// kPostLoad, so the attempt in StartServer() is best-effort; kGameDataReady and
		// kGameLoaded both arrive on this install (~12 s later, per the message log
		// above) and RE::UI is live by then. InstallGameEvents is idempotent, so calling
		// on both is free — whichever lands first wins, and if neither does, the
		// menuMap-backed answers are still correct; only the "menu" event stream is lost.
		if (g_server &&
			(a_msg->type == F4SE::MessagingInterface::kGameDataReady ||
				a_msg->type == F4SE::MessagingInterface::kGameLoaded))
			dvb::InstallGameEvents(g_server->Events());

		// The INI settings are read by then. kGameLoaded too, for an F4SE whose
		// kGameDataReady does not reach us (see the kPostLoad note above).
		if (g_server && (a_msg->type == F4SE::MessagingInterface::kGameDataReady ||
							a_msg->type == F4SE::MessagingInterface::kGameLoaded)) {
			ApplyAlwaysActive();
			dvb::SavePluginCheck::OnDataLoaded();
		}

		// VR input hooks. OpenVR comes up between kPostPostLoad and kGameDataReady, so
		// both messages find it. Installing here puts devbench on the OpenVR slots before
		// FO4-CommonFramework mods, which patch the controller-state slots on the first
		// frame after kGameLoaded, so their hooks see injected input as they see real input.
		if (g_server && (a_msg->type == F4SE::MessagingInterface::kGameDataReady ||
							a_msg->type == F4SE::MessagingInterface::kGameLoaded))
			InstallVRInput(a_msg->type == F4SE::MessagingInterface::kGameLoaded);

		if (g_server) {
			if (const char* event = LifecycleEvent(a_msg->type))
				g_server->Events().Publish("lifecycle", dvb::json{ { "event", event } });
		}

		// Never carry an injected tracked set or a held key across a scene reset.
		if (g_server) {
			if (a_msg->type == F4SE::MessagingInterface::kPreLoadGame) {
				dvb::ReleaseVRInputForLifecycle("preLoadGame");
				dvb::keyboard::ReleaseForLifecycle();
			} else if (a_msg->type == F4SE::MessagingInterface::kNewGame) {
				dvb::ReleaseVRInputForLifecycle("newGame");
				dvb::keyboard::ReleaseForLifecycle();
			}
		}
	}
}

namespace dvb::platform
{
	void InstallHost();             // Fallout4Host.cpp
	void MarkMainThread();          // MainThread.cpp
	void InstallMainThreadQueue();  // MainThread.cpp
}

namespace
{
	/**
	 * The version data F4SE for 1.10.980 and later loads a plugin by, in place of F4SEPlugin_Query.
	 * F4SE for 1.10.984 reads the 1.10.980 flags and F4SE for 1.11.x the 1.11.137 ones, so both
	 * are set. F4SE reads it from the DLL mapped as data, before any code runs: constant-initialized.
	 */
	constexpr F4SE::PluginVersionData MakeVersionData()
	{
		F4SE::PluginVersionData data{};
		data.PluginVersion({ DEVBENCH_VERSION_MAJOR, DEVBENCH_VERSION_MINOR, DEVBENCH_VERSION_PATCH });
		data.PluginName("devbench");
		data.UsesAddressLibrary(true);
		data.UsesAddressLibraryAE(true);
		data.UsesSigScanning(false);
		data.IsLayoutDependent(true);
		data.IsLayoutDependentAE(true);
		data.CompatibleVersions({ F4SE::RUNTIME_1_10_984, F4SE::RUNTIME_1_11_240 });
		return data;
	}

	/**
	 * The runtimes F4SEPlugin_Query accepts: old-gen 1.10.163 and VR 1.2.72 or later, the two
	 * whose F4SE still calls the query. Next-gen and 1.11.x load through F4SEPlugin_Version.
	 */
	bool IsSupportedQueryRuntime(const REL::Version& a_runtime)
	{
		return REL::Module::IsVR() ? a_runtime >= F4SE::RUNTIME_LATEST_VR : a_runtime == F4SE::RUNTIME_1_10_163;
	}
}

extern "C" DLLEXPORT constinit auto F4SEPlugin_Version = MakeVersionData();

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Query(const F4SE::QueryInterface* a_f4se, F4SE::PluginInfo* a_info)
{
	a_info->infoVersion = F4SE::PluginInfo::kVersion;
	a_info->name = "devbench";
	a_info->version = DEVBENCH_VERSION_MAJOR;

	if (a_f4se->IsEditor())
		return false;

	return IsSupportedQueryRuntime(a_f4se->RuntimeVersion());
}

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Load(const F4SE::LoadInterface* a_f4se)
{
	InitLogging();
	F4SE::Init(a_f4se, false);

	// Before anything else: the core's config paths, default port, and log sink all
	// route through the host seam, so it has to exist before LoadConfig or a dlog call.
	dvb::platform::InstallHost();
	// The thread every main-thread task is checked against, and devbench's own drain on it:
	// F4SE VR's task queues run tasks on worker threads (MainThread.cpp has the numbers).
	dvb::platform::MarkMainThread();
	dvb::platform::InstallMainThreadQueue();

	const auto runtime = REL::Module::get().version();
	logs::info("devbench {} loading — {} v{}.{}.{}", DEVBENCH_VERSION_STRING,
		REL::Module::IsVR() ? "Fallout 4 VR" : "Fallout 4", runtime[0], runtime[1], runtime[2]);

	if (auto* messaging = F4SE::GetMessagingInterface()) {
		messaging->RegisterListener(MessageHandler);
		// Second listener, any sender, for cross-plugin interface requests. Registering
		// here reaches only the plugins already loaded (F4SEVR's null-sender registration
		// is a snapshot — see MessageHandler), so it is a partial measure kept because it
		// costs nothing: it lets an EARLY-loading consumer that asks during its own
		// kPostLoad, before ours runs, still find us. The registration that reaches
		// everyone happens at kPostLoad.
		RegisterAnySenderListener("plugin load");
	}

	return true;
}
