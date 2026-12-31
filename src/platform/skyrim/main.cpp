#include "ActorIdle.h"
#include "Autorun.h"
#include "BackgroundRun.h"
#include "CameraOrbit.h"
#include "Capture.h"
#include "ConsoleHook.h"
#include "ConsoleLogCapture.h"
#include "FreeCamera.h"
#include "GameEvents.h"
#include "InputHotkeys.h"
#include "KeyboardInput.h"
#include "ModalWatch.h"
#include "ReachControl.h"
#include "Recording.h"
#include "RecordingsMenu.h"
#include "RemovedClipGuard.h"
#include "StallWatchdog.h"
#include "TimeScaleControl.h"
#include "Tools.h"
#include "VanityCamera.h"
#include "Version.h"
#include "core/Config.h"
#include "core/GameState.h"
#include "core/GameText.h"
#include "core/HostApi.h"
#include "core/SavePluginCheck.h"
#include "core/Server.h"
#include "core/VRInput.h"
#include "core/tools/CommonTools.h"

#include <cstring>
#include <memory>
#include <spdlog/sinks/basic_file_sink.h>

namespace dvb::platform
{
	void InstallHost();  // SkyrimHost.cpp
}

namespace
{
	// Process-lifetime: DLL detach runs after Windows terminates the server's workers,
	// so destroying it there would wait for threads that can no longer finish.
	dvb::Server* g_server = nullptr;
	dvb::Config  g_config;  // captured at kPostLoad; used at kInputLoaded

	void InitLogging()
	{
		auto path = SKSE::log::log_directory();
		if (!path)
			return;
		*path /= std::format("{}.log", SKSE::PluginDeclaration::GetSingleton()->GetName());

		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
		auto log = std::make_shared<spdlog::logger>("global", std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(log));
		spdlog::set_pattern("[%H:%M:%S.%e] [%^%L%$] %v");
	}

	// Apply the config's log level (default info). Lowering to debug/trace surfaces
	// per-tool-invocation logging for diagnosing client/agent interactions.
	void ApplyLogLevel(const std::string& a_level)
	{
		const auto lvl = spdlog::level::from_str(a_level);  // unknown string → 'off'; guard that
		const auto resolved = (lvl == spdlog::level::off && a_level != "off") ? spdlog::level::info : lvl;
		if (resolved == spdlog::level::off && a_level != "off")
			logs::warn("devbench: unknown logLevel '{}' — keeping info", a_level);
		spdlog::set_level(resolved);
		spdlog::flush_on(resolved);
	}

	// Listener for messages from ANY plugin (registered with a nullptr sender). The
	// default OnMessage listener only receives SKSE-sender messages, so a consumer mod's
	// interface request would never reach us without this. Only acts on the request.
	void OnInterfaceMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		// Unpack SKSE's Message here: HostApi lives in the core now and must not name a
		// script-extender type. F4SE's listener does the identical three-field unpack.
		if (a_msg)
			dvb::HostApi::OnInterfaceRequest(a_msg->type, a_msg->data, a_msg->sender);
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg)
			return;
		if (a_msg->type == SKSE::MessagingInterface::kPreLoadGame || a_msg->type == SKSE::MessagingInterface::kNewGame)
			dvb::CameraOrbit::EndSession();  // an orbit never carries into another game
		if (a_msg->type == SKSE::MessagingInterface::kPreLoadGame || a_msg->type == SKSE::MessagingInterface::kNewGame)
			dvb::ActorIdle::EndSession();  // nor does an idle loop
		if (a_msg->type == SKSE::MessagingInterface::kPreLoadGame)
			dvb::FreeCamera::BeginLoad();
		else if (a_msg->type == SKSE::MessagingInterface::kNewGame || a_msg->type == SKSE::MessagingInterface::kPostLoadGame)
			dvb::FreeCamera::EndLoad();
		// Init at kPostLoad, not kDataLoaded: SKSE runs ALL plugins' kPostLoad before any
		// kDataLoaded, so the cross-plugin interface is ready when consumer mods request it
		// at their kDataLoaded (otherwise plugin order can make us answer too late — a
		// consumer would see "devbench not present"). The HTTP server only listens here;
		// tool handlers query game state lazily when invoked (by then the game is loaded).
		if (a_msg->type == SKSE::MessagingInterface::kPostLoad) {
			const dvb::Config cfg = dvb::LoadConfig();
			ApplyLogLevel(cfg.logLevel);
			if (cfg.disableVanityCamera)
				dvb::VanityCamera::Install();  // independent of the server: the idle camera is a game setting
			if (!cfg.enabled) {
				logs::info("devbench: server disabled via config; not starting");
			} else {
				// Register built-in tools and wire the cross-plugin host API (which
				// registers its self-test tool) BEFORE Start() so they appear on both
				// transports from the first request; then attach game-event sources.
				g_config = cfg;  // kept for kInputLoaded (input sink registers later)
				g_server = new dvb::Server("127.0.0.1", cfg.port);
				g_server->Events().SetFrameProvider(&dvb::game::CurrentFrame);
				dvb::tools::RegisterCommonTools(g_server->Tools(), g_server->Events());
				dvb::tools::SetAllowMemoryWrites(cfg.allowMemoryWrites);
				g_server->Tools().SetStrictArgs(cfg.strictToolArgs);
				g_server->SetAllowedOrigins(cfg.allowedOrigins);
				dvb::RegisterCoreTools(g_server->Tools(), g_server->Events());
				dvb::ModalWatch::Init(g_server->Tools(), g_server->Events(), cfg.autoDismissMenus);
				dvb::Recording::SetLoadSettleMs(cfg.loadSettleMs);
				dvb::Recording::SetDefaultIntervalMs(cfg.recordIntervalMs);
				dvb::Recording::SetCoupling(cfg.couplingAnchorMs, cfg.couplingCellMs, cfg.cleanTransition, cfg.cleanTransitionCell);
				dvb::Recording::SetCaptureDefaults(cfg.captureSettleMs);
				dvb::Capture::SetEvents(&g_server->Events());
				dvb::Capture::SetDefaults(cfg);
				dvb::ArmAutoRun(g_server->Tools(), cfg.autoRunPath, cfg.autoRunRestoreScene);
				dvb::HostApi::Init(g_server->Tools(), g_server->Events(), DEVBENCH_BUILD_NUMBER, {
																									 .set = +[](float scale, std::uint32_t leaseMs, const char* owner) {
																										 const auto validation = dvb::TimeScaleControl::Validate(scale, false, false);
																										 return validation.accepted && dvb::TimeScaleControl::Set(validation.value,
																																		   static_cast<std::int64_t>(leaseMs), owner && *owner ? owner : "api:anonymous", false)
																										                                   .ok;
																									 },
																									 .get = &dvb::TimeScaleControl::Effective,
																								 });
				// Never let a throw here escape into SKSE's kPostLoad dispatch: that aborts the
				// remaining listeners, silently leaving every later-loaded plugin without its
				// kPostLoad (observed as other mods' API-dependent features vanishing, with the
				// fault showing up only in an unrelated mod's log). A dev tool failing to start
				// must not take the rest of the load order down with it.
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
				dvb::InstallGameEvents(g_server->Events());
				dvb::StallWatchdog::Start(g_server->Events(), cfg.stallWatchdogMs);
				dvb::ConsoleHook::Install(g_server->Events());  // observe console commands as events / for recording
				dvb::CameraOrbit::Install();                    // camera action='orbit' holds the gameplay camera round the player
				dvb::ConsoleLogCapture::InstallPrintHook();     // every printed line reaches a console capture
				dvb::RemovedClipGuard::Install();

				// Receive cross-plugin interface requests from ANY plugin (nullptr sender),
				// so consumer mods' dispatches reach us (mirrors MergeMapper). Registered
				// at kPostLoad, before consumers request at their kDataLoaded.
				if (auto* m = SKSE::GetMessagingInterface())
					m->RegisterListener(nullptr, OnInterfaceMessage);
			}
		}
		// Register input hotkeys at kInputLoaded — BSInputDeviceManager is null at kPostLoad,
		// so registering then silently no-ops. kInputLoaded fires once the input subsystem is up.
		if (a_msg->type == SKSE::MessagingInterface::kInputLoaded && g_server) {
			dvb::MarkKeyboardInputReady();
			dvb::MarkVRInputReady(g_server->Events());
			dvb::InstallInputHotkeys(g_server->Tools(), g_config);
		}

		// Register the optional in-game menus at kDataLoaded (the frameworks are up by then). Each
		// is inert if its framework isn't installed; both drive devbench via dvb::RunTool, so they
		// need the server (g_server). SMF and FUCK are independent — host either, both, or neither.
		if (a_msg->type == SKSE::MessagingInterface::kDataLoaded && g_server) {
			dvb::SavePluginCheck::OnDataLoaded();
			if (g_config.alwaysActive) {
				if (dvb::BackgroundRun::SetAlwaysActive(true))
					logs::info("devbench: bAlwaysActive forced on (alwaysActive config)");
				else
					logs::warn("devbench: alwaysActive requested but bAlwaysActive:General is unavailable");
			}
			dvb::UI::Register();
			dvb::UI::RegisterFuck();
		}

		if (g_server) {
			// Never carry a synthetic held key across a scene reset. This callback is on Skyrim's
			// main thread, so the keyboard layer hands cleanup to a worker and returns immediately.
			if (a_msg->type == SKSE::MessagingInterface::kPreLoadGame) {
				dvb::ReleaseKeyboardInputForLifecycle("preLoadGame");
				dvb::ReachControl::EndSession();  // a reach never carries into another game
				dvb::ReleaseVRInputForLifecycle("preLoadGame");
			} else if (a_msg->type == SKSE::MessagingInterface::kNewGame) {
				dvb::ReleaseKeyboardInputForLifecycle("newGame");
				dvb::ReachControl::EndSession();
				dvb::ReleaseVRInputForLifecycle("newGame");
			}

			// Publish lifecycle events (dataLoaded and later load/save/new-game).
			dvb::OnSKSEMessage(a_msg->type, a_msg->data);
			// Remember the save the player loaded or just wrote, so a recording started
			// afterward can stamp a reproducible entry point — even when the user loaded via
			// the in-game menu (devbench didn't broker it). kPreLoadGame / kSaveGame carry the
			// save's base name as a null-terminated string in data.
			//
			// Read it with a BOUNDED strnlen — do NOT use a_msg->dataLen. For kSaveGame dataLen is
			// not the string length, and std::string(data, dataLen) with a bogus length allocates
			// huge and HANGS the main thread (this handler runs there). Verified live: that hang
			// is exactly what froze the game on a console `save`.
			if ((a_msg->type == SKSE::MessagingInterface::kPreLoadGame ||
					a_msg->type == SKSE::MessagingInterface::kSaveGame) &&
				a_msg->data) {
				const char* raw = static_cast<const char*>(a_msg->data);
				std::string name = dvb::FromGame(std::string_view(raw, strnlen(raw, 255)));  // capped; never trust dataLen
				if (name.size() > 4 && name.compare(name.size() - 4, 4, ".ess") == 0)
					name.resize(name.size() - 4);  // the load tool takes the stem, not the filename
				if (!name.empty())
					dvb::Recording::NoteLoadEntry(name);
			}
			// Fire the one-shot autorun benchmark once a game has loaded.
			if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame)
				dvb::OnPostLoadGame();
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	InitLogging();
	// The core resolves config paths, the default port, and its log sink through the
	// host seam, so it must exist before LoadConfig or any core log line.
	dvb::platform::InstallHost();
	SKSE::AllocTrampoline(1 << 10);
	logs::info("devbench {} loaded", DEVBENCH_VERSION_STRING);

	if (auto* messaging = SKSE::GetMessagingInterface())
		messaging->RegisterListener(OnMessage);

	return true;
}
