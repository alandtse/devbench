#include "Tools.h"
#include "ActorIdle.h"
#include "AnimEvents.h"
#include "BackgroundRun.h"
#include "CameraOrbit.h"
#include <RE/T/ThirdPersonState.h>

#include "AssetInfo.h"
#include "Capture.h"
#include "ConsoleLogCapture.h"
#include "DrawStats.h"
#include "FormIdentity.h"
#include "FormLookup.h"
#include "FormSearch.h"
#include "FreeCamera.h"
#include "GameEvents.h"
#include "Gfx.h"
#include "KeyboardInput.h"
#include "Map.h"
#include "MenuEntries.h"
#include "ModalWatch.h"
#include "Papyrus.h"
#include "PausedConsole.h"
#include "RayCast.h"
#include "Recording.h"
#include "ReplayDriver.h"
#include "SaveDelete.h"
#include "SceneBudget.h"
#include "TimeScaleControl.h"
#include "Version.h"
#include "ViewAssets.h"
#include "core/ActorIdleLogic.h"
#include "core/CameraFrameLogic.h"
#include "core/DifficultyLogic.h"
#include "core/DrawStatsLogic.h"
#include "core/EventBus.h"
#include "core/FilesLogic.h"
#include "core/FormSearchLogic.h"
#include "core/GameState.h"
#include "core/GameText.h"
#include "core/HeldLightsLogic.h"
#include "core/HostApi.h"
#include "core/InspectLogic.h"
#include "core/Json.h"
#include "core/MainThread.h"
#include "core/Probe.h"
#include "core/ReplayTrajectory.h"
#include "core/RunStatusLogic.h"
#include "core/SavePluginCheck.h"
#include "core/ScenarioPolicy.h"
#include "core/SceneBudgetLogic.h"
#include "core/ScreenBoundsLogic.h"
#include "core/Server.h"
#include "core/TextCase.h"
#include "core/ToolExtensions.h"
#include "core/ToolRegistry.h"
#include "core/VRInputState.h"
#include "core/ViewAssetsLogic.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <thread>
#include <unordered_set>

namespace dvb
{
	namespace
	{
		// Main thread. What the orbit was asked for and whether it has applied yet (it applies on the next
		// third-person camera update).
		json OrbitJson()
		{
			const auto&     s = CameraOrbit::State();
			const auto&     r = s.Requested();
			constexpr float kRad = 180.0f / 3.14159265f;
			json            requested = nullptr;
			if (s.On())
				requested = json{ { "yawDeg", r.yawRad * kRad },
					{ "pitchDeg", r.pitchRad ? json(*r.pitchRad * kRad) : json(nullptr) },
					{ "zoom", r.zoom ? json(*r.zoom) : json(nullptr) },
					{ "right", r.offset ? json(r.offset->x) : json(nullptr) },
					{ "up", r.offset ? json(r.offset->z) : json(nullptr) } };
			return json{ { "on", s.On() }, { "applied", s.Applied() }, { "requested", requested },
				{ "lastEnd", CameraOrbit::EndReasonName(s.LastEnd()) }, { "session", s.Session() }, { "revision", s.Revision() } };
		}
	}
	namespace
	{
		bool Truthy(const json& a_v)
		{
			if (a_v.is_boolean())
				return a_v.get<bool>();
			if (a_v.is_string()) {
				const auto s = a_v.get<std::string>();
				return s == "true" || s == "1";
			}
			if (a_v.is_number())
				return a_v.get<double>() != 0.0;
			return false;
		}

		bool BooleanArgument(const json& a_object, const char* a_name, bool a_default)
		{
			if (!a_object.contains(a_name))
				return a_default;
			if (!a_object[a_name].is_boolean())
				throw ToolError(400, std::format("'{}' must be a boolean", a_name));
			return a_object[a_name].get<bool>();
		}

		// A time-scale lease is owned by whoever set it, so an unrelated caller cannot renew or
		// release it (see TimeScaleControl).
		std::string LeaseOwner(const ToolContext& a_ctx)
		{
			return a_ctx.clientId.empty() ? std::string("rest:anonymous") : "mcp:" + a_ctx.clientId;
		}

		json GameHandler(const json& a_args, const ToolContext& a_ctx);

		// Console `save` runs the whole save synchronously inside the GFx console
		// drain, off the engine's sanctioned save point: a worker can block in
		// SkyrimVM::Freeze on the main thread's VM lock while the main thread waits
		// for that worker. Reroute save/load to the `game` tool, which queues named
		// saves through SKSE and keeps the save-name lookup and load checks together.
		std::optional<json> RedirectConsoleSaveLoad(const std::string& a_command, const ToolContext& a_ctx)
		{
			const auto  sp = a_command.find(' ');
			std::string verb = a_command.substr(0, sp);
			std::transform(verb.begin(), verb.end(), verb.begin(),
				[](unsigned char c) { return static_cast<char>((c >= 'A' && c <= 'Z') ? c + 0x20 : c); });
			const bool isSave = (verb == "save" || verb == "savegame");
			const bool isLoad = (verb == "load" || verb == "loadgame");
			if (!isSave && !isLoad)
				return std::nullopt;

			std::string name = (sp == std::string::npos) ? std::string{} : a_command.substr(sp + 1);
			if (const auto b = name.find_first_not_of(" \t"); b != std::string::npos)
				name = name.substr(b, name.find_last_not_of(" \t") - b + 1);
			else
				name.clear();
			if (name.size() >= 2 && name.front() == '"' && name.back() == '"')
				name = name.substr(1, name.size() - 2);
			if (name.empty())
				throw ToolError(400, std::format("console '{}' requires a save name (it is rerouted to the `game` tool)", verb));

			json out = GameHandler(json{ { "action", isSave ? "save" : "load" }, { "name", name } }, a_ctx);
			out["redirected"] = "game";
			return out;
		}

		// console: run a Skyrim console command; optionally fence + capture its output.
		json ConsoleHandler(const json& a_args, const ToolContext& a_ctx)
		{
			const std::string action = a_args.value("action", std::string("exec"));
			const bool        capture = a_args.contains("capture") && Truthy(a_args["capture"]);
			std::int64_t      maxLines = 200;
			if (action == "read" || capture) {
				try {
					maxLines = ParseBoundedIntegerArgument(a_args, "maxLines", 200, 1, static_cast<std::int64_t>(ConsoleLogCapture::PrintCollector::kMaxLines));
				} catch (const std::invalid_argument&) {
					throw ToolError(400, std::format("console: 'maxLines' must be an integer 1..{}", ConsoleLogCapture::PrintCollector::kMaxLines));
				}
			}

			if (action == "read") {
				return MainThread::RunAndWait([maxLines]() -> json {
					const auto r = ConsoleLogCapture::ReadFenced(static_cast<std::size_t>(maxLines));
					json       arr = json::array();
					for (const auto& l : r.lines)
						arr.push_back(l);
					return json{
						{ "markersFound", r.sawBegin && r.sawEnd },
						{ "sawBegin", r.sawBegin },
						{ "sawEnd", r.sawEnd },
						{ "count", arr.size() },
						{ "lines", std::move(arr) },
						{ "source", r.source },
						{ "lossPossible", r.lossPossible },
						{ "diag", json{
									  { "consoleLogNull", r.consoleLogNull },
									  { "bufferEmpty", r.bufferEmpty },
									  { "bufferLen", r.bufferLen },
									  { "bufferHasBegin", r.bufferHasBegin },
									  { "lastMessage", r.lastMessage },
									  { "lastMessageHasBegin", r.lastMessageHasBegin },
									  { "consoleMenuExists", r.consoleMenuExists },
									  { "consoleMenuOpen", r.consoleMenuOpen },
									  { "consoleMode", r.consoleMode },
									  { "printHooked", r.printHooked },
									  { "printLines", r.printLines },
									  { "printBytes", r.printBytes },
									  { "printDropped", r.printDropped },
									  { "ringLines", r.ringLines },
									  { "samples", r.samples },
									  { "ticks", r.ticks },
									  { "engineFrames", r.engineFrames },
									  { "timedOut", r.timedOut },
								  } },
					};
				});
			}
			if (action != "exec")
				throw ToolError(400, std::format("unknown action '{}'", action));

			const std::string command = a_args.value("command", std::string{});
			if (command.empty())
				throw ToolError(400, "missing required parameter 'command'");

			if (auto redirected = RedirectConsoleSaveLoad(command, a_ctx))
				return *std::move(redirected);

			auto* task = SKSE::GetTaskInterface();
			if (!task)
				throw ToolError(500, "SKSE TaskInterface unavailable");

			const bool                  opened = ConsoleLogCapture::IsCellJump(command) && PausedConsole::Open(command);
			const SKSE::stl::scope_exit close([opened]() {
				if (opened)
					PausedConsole::CloseAfterTravel();
			});

			// A `coc <cell>` is a reproducible entry point for a later recording — note the
			// cell so the recording manifest can capture "how to get here".
			std::string cocCell;
			if (command.size() > 4 && StartsWithNoCase(command, "coc ")) {
				std::string cell = command.substr(4);
				if (const auto nb = cell.find_first_not_of(' '); nb != std::string::npos) {
					cell = cell.substr(nb);
					if (const auto sp = cell.find(' '); sp != std::string::npos)
						cell = cell.substr(0, sp);
					cocCell = std::move(cell);
				}
			}

			const auto noteEntry = [&cocCell]() {
				if (!cocCell.empty())
					Recording::NoteCocEntry(cocCell);
			};

			if (!capture) {
				noteEntry();
				task->AddTask([command = ToGame(command)]() { RE::Console::ExecuteCommand(command.c_str()); });
				return json{ { "queued", true }, { "command", command }, { "capturing", false } };
			}
			// The output comes back with the exec, saving the 'read' round trip; it is this capture's
			// own, copied before another capture could start. No snapshot (source "none") = no lines.
			ConsoleLogCapture::Result r;
			const bool                completed = ConsoleLogCapture::RunFencedCapture(command, &r, static_cast<std::size_t>(maxLines));
			noteEntry();  // a refused capture throws, and its command never ran
			json out{ { "queued", false }, { "command", command }, { "capturing", true }, { "completed", completed } };
			if (r.source != "none") {
				out["lines"] = r.lines;
				out["lossPossible"] = r.lossPossible;
			}
			return out;
		}

		namespace fs = std::filesystem;

		// Resolve the saves directory: explicit `dir` arg wins (escape hatch for exotic
		// setups); else <My Games game folder> / sLocalSavePath (read from the INI; the
		// 's' prefix guarantees a string), supporting an absolute setting. Running
		// in-process means MO2/USVFS-virtualized saves resolve correctly. Caveat:
		// bUseMyGamesDirectory=0 (saves under the install dir) isn't handled — pass `dir`.
		fs::path ResolveSaveDir(const json& a_args)
		{
			if (const std::string dirArg = a_args.value("dir", std::string{}); !dirArg.empty()) {
				if (FilesLogic::IsNetworkPath(dirArg))
					throw ToolError(400, "game: 'dir' must be a local folder, not a network path");
				return dirArg;
			}
			const auto logDir = SKSE::log::log_directory();
			if (!logDir)
				throw ToolError(500, "save directory unavailable (no log dir)");
			fs::path local = "Saves";  // default sLocalSavePath
			if (auto* ini = RE::INISettingCollection::GetSingleton()) {
				if (auto* s = ini->GetSetting("sLocalSavePath:General")) {
					if (const char* sp = s->GetString(); sp && *sp)
						local = sp;
				}
			}
			return local.is_absolute() ? local : (logDir->parent_path() / local);
		}

		// .ess save stems in `a_dir` with mtime, newest first. CommonLib doesn't expose
		// the game's save-entry array, so we enumerate the directory ourselves (the stem
		// is exactly the name `load` takes).
		struct SaveEntry
		{
			std::string        name;
			fs::file_time_type mtime;
		};
		std::vector<SaveEntry> EnumerateSaves(const fs::path& a_dir)
		{
			std::vector<SaveEntry> out;
			std::error_code        ec;
			for (const auto& e : fs::directory_iterator(a_dir, ec)) {
				if (e.path().extension() == ".ess")
					out.push_back({ Utf8(e.path().stem()), e.last_write_time(ec) });
			}
			std::sort(out.begin(), out.end(), [](const SaveEntry& a, const SaveEntry& b) { return a.mtime > b.mtime; });
			return out;
		}

		// Appended to load responses: a queued load is async AND may be gated by a
		// content-mismatch modal, so a bare {queued:true} would mislead a caller.
		constexpr const char* kLoadNote =
			"async — watch lifecycle 'postLoadGame' (its loaded field says whether it worked) / inspect playerLoaded for completion. "
			"A content-mismatch MessageBoxMenu (Yes/No) may gate it; check `menu` action=list.";

		// game setTimeScale: how long to wait for the engine to actually reach the requested speed
		// (the reconciler applies it on the next main-thread frame, and the engine then ramps).
		constexpr int kScaleApplyTimeoutMs = 2000;
		constexpr int kScaleMaxWaitMs = 30000;
		constexpr int kScalePollMs = 5;

		// A Pascal-style string in the .ess header: uint16 length + that many raw (non-UTF16,
		// despite the community name "wstring") bytes.
		std::optional<std::string> ReadPString(std::ifstream& a_in)
		{
			std::uint16_t len = 0;
			if (!a_in.read(reinterpret_cast<char*>(&len), sizeof(len)))
				return std::nullopt;
			std::string s(len, '\0');
			if (len > 0 && !a_in.read(s.data(), len))
				return std::nullopt;
			return s;
		}

		template <class T>
		std::optional<T> ReadPod(std::ifstream& a_in)
		{
			T value{};
			if (!a_in.read(reinterpret_cast<char*>(&value), sizeof(value)))
				return std::nullopt;
			return value;
		}

		struct EssHeader
		{
			std::string   characterName, location, playTime, race;
			std::uint32_t level = 0, saveNumber = 0, shotWidth = 0, shotHeight = 0;
			float         curExp = 0.0f, requiredExp = 0.0f;
			std::uint64_t fileTime = 0;
		};

		// Reads the fixed-layout header every Skyrim SE .ess starts with — the same bytes the
		// vanilla Load menu reads to show name/level/location without loading anything. Verified
		// byte-for-byte against a live save; stops right after shotHeight (screenshot pixels,
		// plugin list, and the (possibly compressed) form data that follow are never read).
		std::optional<EssHeader> ReadEssHeader(const fs::path& a_path)
		{
			std::ifstream in(a_path, std::ios::binary);
			if (!in)
				return std::nullopt;
			char magic[13];
			if (!in.read(magic, sizeof(magic)) || std::string_view(magic, sizeof(magic)) != "TESV_SAVEGAME")
				return std::nullopt;
			if (!ReadPod<std::uint32_t>(in) || !ReadPod<std::uint32_t>(in))  // headerSize, version — unused
				return std::nullopt;
			EssHeader  h;
			const auto saveNumber = ReadPod<std::uint32_t>(in);
			const auto name = ReadPString(in);
			const auto level = ReadPod<std::uint32_t>(in);
			const auto location = ReadPString(in);
			const auto playTime = ReadPString(in);
			const auto race = ReadPString(in);
			const auto sex = ReadPod<std::uint16_t>(in);
			const auto curExp = ReadPod<float>(in);
			const auto requiredExp = ReadPod<float>(in);
			const auto fileTime = ReadPod<std::uint64_t>(in);
			const auto shotWidth = ReadPod<std::uint32_t>(in);
			const auto shotHeight = ReadPod<std::uint32_t>(in);
			if (!saveNumber || !name || !level || !location || !playTime || !race || !sex || !curExp || !requiredExp || !fileTime || !shotWidth || !shotHeight)
				return std::nullopt;
			h.saveNumber = *saveNumber;
			h.characterName = *name;
			h.level = *level;
			h.location = *location;
			h.playTime = *playTime;
			h.race = *race;
			h.curExp = *curExp;
			h.requiredExp = *requiredExp;
			h.fileTime = *fileTime;
			h.shotWidth = *shotWidth;
			h.shotHeight = *shotHeight;
			return h;
		}

		// FILETIME is 100ns ticks since 1601-01-01; unix epoch is 11644473600s later.
		std::int64_t FileTimeToUnix(std::uint64_t a_ft)
		{
			return static_cast<std::int64_t>(a_ft / 10'000'000ULL) - 11644473600LL;
		}

		// Enriches `a_saves` (parallel to `a_entries`) by reading each save's own .ess header —
		// pure file I/O, no engine call, so it works in every game state including the main menu
		// before anything has ever loaded (BGSSaveLoadManager's API does not: it crashed reading
		// saveGameList from a pristine main menu, and gave WRONG data — the save's own filename as
		// "location" — for custom-named saves, once a session existed to call it safely at all).
		void AttachSaveDetail(const fs::path& a_dir, const std::vector<SaveEntry>& a_entries, json& a_saves, json& a_out)
		{
			bool any = false;
			for (size_t i = 0; i < a_entries.size(); ++i) {
				const auto header = ReadEssHeader(a_dir / (a_entries[i].name + ".ess"));
				if (!header)
					continue;
				any = true;
				// saveType isn't stored in the header; infer it from the filename the same way
				// the game names its own saves (unambiguous prefixes only, else "save").
				const std::string lower = ToLower(a_entries[i].name);
				const char*       saveType = lower.starts_with("autosave") ? "autosave" : lower.starts_with("quicksave") ? "quicksave" :
				                                                                                                           "save";
				a_saves[i]["meta"] = json{
					{ "characterName", header->characterName },
					{ "location", header->location },
					{ "playTime", header->playTime },
					{ "race", header->race },
					{ "level", header->level },
					{ "experience", json{ { "current", header->curExp }, { "required", header->requiredExp } } },
					{ "saveNumber", header->saveNumber },
					{ "saveType", saveType },
					{ "screenshot", json{ { "width", header->shotWidth }, { "height", header->shotHeight } } },
					{ "fileTimeUnix", header->fileTime ? json(FileTimeToUnix(header->fileTime)) : json(nullptr) },
				};
			}
			a_out["metaAvailable"] = any;
			if (any)
				a_out["metaNote"] = nullptr;
			else if (a_entries.empty())
				a_out["metaNote"] = "no saves matched 'filter'/'limit' — nothing to read";
			else
				a_out["metaNote"] = "none of the matched saves' .ess headers could be read";
		}

		// Pending until the main thread starts the delete; Abandoned when the caller timed out first, so a late task is a no-op.
		struct DeleteJob
		{
			enum : int
			{
				kPending,
				kStarted,
				kAbandoned
			};
			std::atomic<int>                 state{ kPending };
			std::promise<SaveDelete::Result> result;
		};

		// game: programmatic save / load / list. Named saves use SKSE's Game.SaveGame
		// request; loads use BGSSaveLoadManager. loadLast gives a settled real-save
		// state for testing WITHOUT coc's heavy new-game init. Both are async — see kLoadNote.
		json GameHandler(const json& a_args, const ToolContext& a_ctx)
		{
			const std::string action = a_args.value("action", std::string{});

			if (action == "list") {
				const fs::path saveDir = ResolveSaveDir(a_args);
				auto           entries = EnumerateSaves(saveDir);  // already newest-first by mtime
				if (const std::string filter = a_args.value("filter", std::string{}); !filter.empty()) {
					std::erase_if(entries, [&](const SaveEntry& s) { return !ContainsNoCase(s.name, filter); });
				}
				const size_t matched = entries.size();  // post-filter, pre-limit — see count/truncated below
				if (a_args.contains("limit")) {
					const int limit = a_args["limit"].get<int>();
					if (limit <= 0)
						throw ToolError(400, std::format("invalid limit '{}' (must be > 0)", limit));
					if (static_cast<size_t>(limit) < entries.size())
						entries.resize(limit);
				}
				json saves = json::array();
				for (const auto& s : entries) {
					const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(s.mtime);
					saves.push_back(json{ { "name", s.name },
						{ "mtimeUnix", std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count() } });
				}
				// {count, returned, truncated} mirrors inspect's inventory/refs/quests convention:
				// count is post-filter (how many exist), returned is post-limit (what's in `saves`).
				json out{ { "dir", saveDir.string() }, { "count", matched }, { "returned", saves.size() },
					{ "truncated", matched > saves.size() },
					{ "note", "sorted newest-first; saves[0] is the most recent (loadLast uses it). Pass 'limit' to cap the count." } };
				if (a_args.value("detail", false))
					AttachSaveDetail(saveDir, entries, saves, out);
				SavePluginCheck::AddToList(a_args, saveDir, ".ess", saves);
				out["saves"] = std::move(saves);
				return out;
			}

			if (action == "advanceTime") {
				constexpr double kMaxAbsHours = 100000.0;  // matches the 'wait'/'sleep' tools' cap
				const double     hours = a_args.value("hours", 0.0);
				if (hours == 0.0)
					throw ToolError(400, "game advanceTime: 'hours' must be non-zero");
				if (std::fabs(hours) > kMaxAbsHours)
					throw ToolError(400, std::format("game advanceTime: 'hours' must be within +/-{}", kMaxAbsHours));
				return MainThread::RunAndWait([hours]() -> json {
					auto* cal = RE::Calendar::GetSingleton();
					if (!cal || !cal->gameHour || !cal->gameDaysPassed)
						throw ToolError(503, "Calendar unavailable (no loaded world?)");

					// gameHour and gameDaysPassed are independent engine-advanced accumulators,
					// not derived from each other, so both are updated here to stay consistent.
					const double     hoursPerDay = static_cast<double>(RE::Calendar::GetHoursPerDay());
					const double     totalHours = static_cast<double>(cal->gameHour->value) + hours;
					const auto       dayDelta = static_cast<std::int32_t>(std::floor(totalHours / hoursPerDay));
					double           newHour = totalHours - static_cast<double>(dayDelta) * hoursPerDay;
					constexpr double kHourEpsilon = 0.01;  // stays under the engine's own day-rollover check
					if (newHour >= hoursPerDay - kHourEpsilon)
						newHour = hoursPerDay - kHourEpsilon;
					cal->gameHour->value = static_cast<float>(newHour);

					if (dayDelta != 0) {
						cal->gameDaysPassed->value += static_cast<float>(dayDelta);
						// gameDay/gameMonth/gameYear are separate globals the engine advances on its
						// own rollover as gameHour crosses hoursPerDay; since that crossing was
						// absorbed above instead of left for the engine to see, walk them by hand so
						// Calendar.GetMonth/GetYear don't go stale after a multi-day jump.
						if (cal->gameDay && cal->gameMonth && cal->gameYear) {
							auto day = static_cast<std::int32_t>(cal->gameDay->value);
							auto month = static_cast<std::int32_t>(cal->gameMonth->value);  // 0-11
							auto year = static_cast<std::int32_t>(cal->gameYear->value);
							for (auto remaining = dayDelta; remaining > 0; --remaining) {
								if (day < RE::Calendar::DAYS_IN_MONTH[month]) {
									++day;
								} else {
									day = 1;
									if (++month == 12) {
										month = 0;
										++year;
									}
								}
							}
							for (auto remaining = dayDelta; remaining < 0; ++remaining) {
								if (day > 1) {
									--day;
								} else {
									if (month-- == 0) {
										month = 11;
										--year;
									}
									day = RE::Calendar::DAYS_IN_MONTH[month];
								}
							}
							cal->gameDay->value = static_cast<float>(day);
							cal->gameMonth->value = static_cast<float>(month);
							cal->gameYear->value = static_cast<float>(year);
						}
					}

					return json{
						{ "gameHour", cal->gameHour->value },
						{ "daysPassed", cal->gameDaysPassed->value },
						{ "day", cal->gameDay ? cal->gameDay->value : 0.0f },
						{ "month", cal->gameMonth ? cal->gameMonth->value : 0.0f },
						{ "year", cal->gameYear ? cal->gameYear->value : 0.0f },
					};
				});
			}

			if (action == "getTimeScale")
				return TimeScaleControl::Status();

			if (action == "getAlwaysActive" || action == "setAlwaysActive") {
				std::optional<bool> enabled;
				if (action == "setAlwaysActive") {
					const auto enabledArg = a_args.find("enabled");
					if (enabledArg == a_args.end() || !enabledArg->is_boolean())
						throw ToolError(400, "game setAlwaysActive: 'enabled' is required (boolean)");
					enabled = enabledArg->get<bool>();
				}
				return MainThread::RunAndWait([enabled]() -> json {
					if (enabled && !BackgroundRun::SetAlwaysActive(*enabled))
						throw ToolError(503, "bAlwaysActive:General is not available in this runtime");
					const auto current = BackgroundRun::AlwaysActive();
					return json{ { "alwaysActive", current ? json(*current) : json(nullptr) }, { "windowFocused", BackgroundRun::WindowFocused() } };
				});
			}

			if (action == "getDifficulty" || action == "setDifficulty") {
				std::optional<int> level;
				if (action == "setDifficulty") {
					const auto levelArg = a_args.find("level");
					if (levelArg == a_args.end())
						throw ToolError(400, "game setDifficulty: 'level' is required (0-5 or Novice|Apprentice|Adept|Expert|Master|Legendary)");
					level = DifficultyLogic::ParseLevel(*levelArg);
					if (!level)
						throw ToolError(400, std::format("game setDifficulty: invalid level '{}' (0-5 or Novice|Apprentice|Adept|Expert|Master|Legendary)", levelArg->dump()));
				}
				return MainThread::RunAndWait([level]() -> json {
					auto* pc = RE::PlayerCharacter::GetSingleton();
					if (!pc)
						throw ToolError(503, "PlayerCharacter unavailable (no loaded world?)");
					auto& state = pc->GetGameStatsData();
					if (level) {
						state.difficulty = *level;
						if (auto* setting = RE::GetINISetting("iDifficulty:GamePlay"))
							setting->data.i = *level;
					}
					return json{ { "level", state.difficulty }, { "name", DifficultyLogic::LevelName(state.difficulty) } };
				});
			}

			if (action == "setTimeScale") {
				const auto scaleArg = a_args.find("scale");
				const bool freeze = BooleanArgument(a_args, "freeze", false);
				if (scaleArg == a_args.end() && !freeze)
					throw ToolError(400, "game setTimeScale: 'scale' is required (or freeze:true, which means scale 0)");
				if (scaleArg != a_args.end() && !scaleArg->is_number())
					throw ToolError(400, std::format("game setTimeScale: invalid scale '{}' (must be a number)", scaleArg->dump()));

				const auto validation = TimeScaleControl::Validate(
					scaleArg != a_args.end() ? scaleArg->get<double>() : TimeScaleControl::kFreezeScale,
					freeze, BooleanArgument(a_args, "allowHigh", false));
				if (!validation.accepted)
					throw ToolError(400, std::format("game setTimeScale: {}", validation.error));

				std::int64_t holdMs = TimeScaleControl::kDefaultLeaseMs;
				if (const auto holdArg = a_args.find("holdMs"); holdArg != a_args.end()) {
					if (!holdArg->is_number_integer())
						throw ToolError(400, std::format("game setTimeScale: invalid holdMs '{}' (must be a positive integer)", holdArg->dump()));
					holdMs = holdArg->get<std::int64_t>();
					if (holdMs <= 0 || holdMs > TimeScaleControl::kMaximumLeaseMs)
						throw ToolError(400, std::format("game setTimeScale: 'holdMs' must be 1..{}", TimeScaleControl::kMaximumLeaseMs));
				}

				int waitMs = kScaleApplyTimeoutMs;
				if (const auto waitArg = a_args.find("waitMs"); waitArg != a_args.end()) {
					if (!waitArg->is_number_integer() || waitArg->get<std::int64_t>() < 0 || waitArg->get<std::int64_t>() > kScaleMaxWaitMs)
						throw ToolError(400, std::format("game setTimeScale: 'waitMs' must be an integer 0..{}", kScaleMaxWaitMs));
					waitMs = waitArg->get<int>();
				}

				const bool requireReached = BooleanArgument(a_args, "requireReached", false);

				const auto                        admitStart = std::chrono::steady_clock::now();
				const TimeScaleControl::SetResult set = TimeScaleControl::Set(validation.value, holdMs,
					LeaseOwner(a_ctx), BooleanArgument(a_args, "allowTimeScale", false));
				const auto                        admitted = std::chrono::steady_clock::now();
				if (!set.ok)
					throw ToolError(409, std::format("game setTimeScale: {}", set.error));

				// Admission (which samples the engine on the main thread) is reported apart from
				// convergence; waitMs bounds only the wait for this request to settle.
				const auto deadline = admitted + std::chrono::milliseconds(waitMs);
				while (!TimeScaleControl::IsTerminal(TimeScaleControl::StateOf(set.generation)) &&
					   std::chrono::steady_clock::now() < deadline)
					std::this_thread::sleep_for(std::chrono::milliseconds(kScalePollMs));
				const auto waited = std::chrono::steady_clock::now();

				json       out = TimeScaleControl::RequestStatus(set.generation);
				const auto state = out.value("state", std::string{});
				const bool reached = state == "reached";
				out["reached"] = reached;
				out["applied"] = reached || state == "written";
				out["admissionMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(admitted - admitStart).count();
				out["waitedMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(waited - admitted).count();
				if (!reached) {
					const std::string note = std::format("request {} is '{}' after {}ms: the engine is at {} (requested {})", set.generation, state,
						waitMs, out.value("effective", 0.0), validation.value);
					if (requireReached)
						throw ToolError(504, std::format("game setTimeScale: {}", note));
					out["note"] = note + (state == "written" ? "; the engine ramps toward a new scale, poll getTimeScale or pass a longer waitMs" : "");
				}
				return out;
			}

			auto* task = SKSE::GetTaskInterface();
			if (!task)
				throw ToolError(500, "SKSE TaskInterface unavailable");

			if (action == "loadLast") {
				// BGSSaveLoadManager::LoadMostRecentSaveGame() is a silent no-op from the
				// Main Menu (verified live), so resolve the newest .ess ourselves and load
				// it by name — the named path works from the menu.
				const fs::path saveDir = ResolveSaveDir(a_args);
				const auto     saves = EnumerateSaves(saveDir);
				if (saves.empty())
					throw ToolError(404, std::format("no .ess saves in {}", saveDir.string()));
				const std::string name = saves.front().name;
				json              pluginCheck = SavePluginCheck::BeforeLoad(a_args, saveDir, name, ".ess");
				Recording::NoteLoadEntry(name);  // reproducible entry point for a later recording
				task->AddTask([name = ToGame(name)]() {
					if (auto* m = RE::BGSSaveLoadManager::GetSingleton())
						m->Load(name.c_str(), false);
				});
				logs::info("devbench: game loadLast -> '{}'", name);
				return json{ { "queued", true }, { "action", action }, { "name", name }, { "pluginCheck", std::move(pluginCheck) }, { "note", kLoadNote } };
			}
			if (action == "save" || action == "load") {
				const std::string name = a_args.value("name", a_args.value("save", std::string{}));
				if (name.empty())
					throw ToolError(400, std::format("action '{}' requires a 'name'", action));
				const bool isSave = (action == "save");
				auto       file = name;
				json       pluginCheck;
				if (!isSave) {
					// Validate the save exists rather than silently queueing a no-op load
					// (a bare {queued:true} on a bad name is a cold-start trap for agents).
					const fs::path saveDir = ResolveSaveDir(a_args);
					const auto     saves = EnumerateSaves(saveDir);
					const auto     it = std::find_if(saves.begin(), saves.end(),
						[&](const SaveEntry& s) { return s.name == name; });
					if (it == saves.end())
						throw ToolError(404, std::format("save '{}' not found in {} — use action='list' for valid names", name, saveDir.string()));
					file = it->name;
					pluginCheck = SavePluginCheck::BeforeLoad(a_args, saveDir, file, ".ess");
					Recording::NoteLoadEntry(name);  // reproducible entry point for a later recording
				}
				if (isSave) {
					// SKSE tasks can run on worker threads. Synchronous Save can deadlock
					// against the main thread's VM lock, so use SKSE's save request.
					Papyrus::QueueCall(json{ { "script", "Game" }, { "function", "SaveGame" }, { "args", json::array({ name }) } });
				} else {
					task->AddTask([file = ToGame(file)]() {
						auto* m = RE::BGSSaveLoadManager::GetSingleton();
						if (!m)
							return;
						m->Load(file.c_str(), false);
					});
				}
				logs::info("devbench: game {} '{}'", action, name);
				json out{ { "queued", true }, { "action", action }, { "name", name } };
				if (!isSave) {
					out["pluginCheck"] = std::move(pluginCheck);
					out["note"] = kLoadNote;
				}
				return out;
			}
			if (action == "delete") {
				// The engine deletes from its own saves directory, so a 'dir' override would validate one file and delete another.
				if (a_args.contains("dir"))
					throw ToolError(400, "action 'delete' does not take 'dir'");
				const std::string stem = SaveDelete::Stem(a_args.value("name", std::string{}));
				if (stem.empty())
					throw ToolError(400, "action 'delete' requires a 'name'");
				const fs::path           saveDir = ResolveSaveDir(a_args);
				const auto               saves = EnumerateSaves(saveDir);
				std::vector<std::string> matches;
				for (const auto& s : saves)
					if (EqualsNoCase(s.name, stem))
						matches.push_back(s.name);
				if (matches.empty())
					throw ToolError(404, std::format("save '{}' not found in {} — use action='list' for valid names", stem, saveDir.string()));
				if (matches.size() > 1)
					throw ToolError(409, std::format("'{}' matches {} saves that differ only by case; use the exact name", stem, matches.size()));
				const std::string target = matches.front();

				auto job = std::make_shared<DeleteJob>();
				auto result = job->result.get_future();
				task->AddTask([job, target]() {
					int expected = DeleteJob::kPending;
					if (!job->state.compare_exchange_strong(expected, DeleteJob::kStarted))
						return;  // the caller already gave up; deleting now would be unreported
					job->result.set_value(SaveDelete::Delete(ToGame(target)));
				});
				if (result.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
					int expected = DeleteJob::kPending;
					if (job->state.compare_exchange_strong(expected, DeleteJob::kAbandoned))
						throw ToolError(504, "game delete did not start within 5s and was cancelled; nothing was deleted");
					result.wait();  // already started on the main thread, so it finishes shortly
				}
				switch (result.get()) {
				case SaveDelete::Result::kDeleted:
					logs::info("devbench: game delete '{}'", target);
					return json{ { "deleted", true }, { "action", action }, { "name", target } };
				case SaveDelete::Result::kUnsupported:
					throw ToolError(501, "game delete is not supported on VR");
				default:
					throw ToolError(409, std::format("engine save list has no entry for '{}'", target));
				}
			}
			throw ToolError(400, std::format("unknown action '{}' (list|save|load|loadLast|delete|advanceTime|getTimeScale|setTimeScale|getDifficulty|setDifficulty|getAlwaysActive|setAlwaysActive)", action));
		}

		using FormLookup::LookupFormArg;

		// menu: detect/answer menus. 'list' = open menus + messageBoxOpen (tracked live from
		// MenuOpenCloseEvent) + consumer-registered handler names; 'describe' = the active
		// MessageBoxMenu's body + buttons, or (with 'name') a registered handler's descriptor;
		// 'accept' = select a button by index (answers + dismisses); 'open' = show a menu by name
		// (kShow); 'close' = hide a menu by name (kHide); 'invoke' = dispatch to a consumer-registered
		// menu handler (C-ABI RegisterMenuHandler). open/close are symmetric UI-queue ops; describe/
		// accept use CommonLib's RE'd MessageBoxMenu accessors (GetCurrentMessageBoxData /
		// SelectOption) on the main thread — no detour.
		json MenuHandler(const json& a_args, const ToolContext& a_ctx)
		{
			const std::string action = a_args.value("action", std::string("list"));

			if (action == "list") {
				json open = json::array();
				bool messageBox = false;
				for (const auto& m : GetOpenMenus()) {
					if (m == RE::MessageBoxMenu::MENU_NAME)
						messageBox = true;
					open.push_back(m);
				}
				// `registered` = menus a consumer mod exposed via the C-ABI RegisterMenuHandler,
				// invocable with action='invoke' (kept under this one tool, not separate tools).
				return json{
					{ "openMenus", std::move(open) },
					{ "messageBoxOpen", messageBox },
					{ "registered", ToolExtensions::Keys("menu") },
				};
			}

			if (action == "invoke") {
				// Dispatch to a consumer-registered menu handler (see C-ABI RegisterMenuHandler).
				// The handler receives the full args object and runs under the same contract as a
				// tool handler; we just route by `name` so mod menus share the one `menu` tool.
				const std::string name = a_args.value("name", std::string{});
				if (name.empty())
					throw ToolError(400, "action 'invoke' requires a 'name' (a registered menu — see menu list .registered)");
				auto entry = ToolExtensions::Find("menu", name);
				if (!entry)
					throw ToolError(404, std::format("no handler registered for menu '{}' (see menu list .registered)", name));
				return entry->handler(a_ctx.rawArgs ? *a_ctx.rawArgs : a_args, a_ctx);
			}

			if (action == "open") {
				// Show a menu by name via the UI message queue (kShow) — the mirror of 'close'.
				// kShow instantiates the registered menu via its factory if no instance exists
				// yet, so this opens hub menus (TweenMenu, "Journal Menu", MagicMenu, MapMenu,
				// StatsMenu, InventoryMenu, FavoritesMenu) from a plain name. Context menus
				// (ContainerMenu/BarterMenu/BookMenu) need a target ref and won't open this way.
				// Marshalled to the main thread.
				const std::string name = a_args.value("name", std::string{});
				if (name.empty())
					throw ToolError(400, "action 'open' requires a 'name' (menu to show)");
				// 'open' is engine menus only. A registered (mod) menu isn't an engine menu — point at
				// 'invoke' so the first wrong guess names the right call instead of silently no-op'ing.
				if (ToolExtensions::Find("menu", name))
					throw ToolError(400, std::format("'{}' is a registered (mod) menu — use action='invoke', name='{}' (not 'open')", name, name));
				auto* task = SKSE::GetTaskInterface();
				if (!task)
					throw ToolError(500, "SKSE TaskInterface unavailable");
				task->AddTask([name]() {
					if (auto* q = RE::UIMessageQueue::GetSingleton())
						q->AddMessage(name.c_str(), RE::UI_MESSAGE_TYPE::kShow, nullptr);
				});
				return json{ { "queued", true }, { "action", "open" }, { "name", name } };
			}

			if (action == "readBook") {
				// BookMenu needs the book itself, so 'open' cannot show it: a world reference opens through
				// OpenMenuFromReference and an inventory book through OpenMenuFromBaseForm.
				const std::string arg = a_args.value("formId", std::string{});
				if (arg.empty())
					throw ToolError(400, "action 'readBook' requires a 'formId' (a book form or a reference to one)");
				const bool activate = a_args.value("activate", false);
				return MainThread::RunAndWait([arg, activate]() -> json {
					auto* form = LookupFormArg(arg);
					if (!form)
						throw ToolError(404, std::format("no form for '{}'", arg));
					auto* player = RE::PlayerCharacter::GetSingleton();
					if (!player)
						throw ToolError(409, "player is not loaded");
					auto* ref = form->As<RE::TESObjectREFR>();
					auto* base = ref ? ref->GetBaseObject() : form;
					auto* book = base ? base->As<RE::TESObjectBOOK>() : nullptr;
					if (!book)
						throw ToolError(400, std::format("'{}' is not a book or a reference to one", arg));
					if (activate) {
						if (!ref)
							throw ToolError(400, "readBook 'activate' needs a reference to a book; an inventory book has no entry point outside the InventoryMenu");
						// The player's own activation: TESObjectBOOK::Activate, so a hook on its BookMenu call site fires.
						const bool activated = ref->ActivateRef(player, 0, nullptr, 1, false);
						return json{ { "action", "readBook" }, { "queued", true }, { "formId", std::format("{:08X}", book->GetFormID()) }, { "viaRef", true }, { "viaActivate", true }, { "activated", activated } };
					}
					if (ref) {
						RE::BookMenu::OpenMenuFromReference(ref);
					} else {
						RE::BookMenu::OpenMenuFromBaseForm(book);
					}
					return json{ { "action", "readBook" }, { "queued", true }, { "formId", std::format("{:08X}", book->GetFormID()) }, { "viaRef", ref != nullptr } };
				});
			}

			if (action == "close") {
				// Dismiss a menu by name via the UI message queue (kHide). For a modal
				// MessageBoxMenu this cancels/closes it — unblocking automated flows (e.g.
				// new-game popups). Marshalled to the main thread.
				const std::string name = a_args.value("name", std::string{});
				if (name.empty())
					throw ToolError(400, "action 'close' requires a 'name' (menu to hide)");
				auto* task = SKSE::GetTaskInterface();
				if (!task)
					throw ToolError(500, "SKSE TaskInterface unavailable");
				task->AddTask([name]() {
					if (auto* q = RE::UIMessageQueue::GetSingleton())
						q->AddMessage(name.c_str(), RE::UI_MESSAGE_TYPE::kHide, nullptr);
				});
				return json{ { "queued", true }, { "action", "close" }, { "name", name } };
			}

			if (action == "autoDismiss") {
				if (a_args.contains("names")) {
					if (!a_args["names"].is_array())
						throw ToolError(400, "'names' must be an array of menu names");
					std::vector<std::string> names;
					for (const auto& n : a_args["names"])
						names.push_back(n.get<std::string>());
					ModalWatch::SetAutoDismiss(names);
				}
				return json{ { "autoDismiss", ModalWatch::AutoDismiss() } };
			}

			if (action == "describe") {
				// With a `name`, report a consumer-registered menu's descriptor (what `invoke`
				// accepts). Without one, fall back to the active MessageBoxMenu (the original use).
				if (const std::string name = a_args.value("name", std::string{}); !name.empty()) {
					auto entry = ToolExtensions::Find("menu", name);
					if (!entry)
						throw ToolError(404, std::format("no handler registered for menu '{}' (see menu list .registered)", name));
					return json{ { "registered", true }, { "name", name }, { "descriptor", entry->descriptor } };
				}
				// Read the active MessageBoxMenu (body + buttons) via CommonLib's RE'd
				// GetCurrentMessageBoxData() — on the main thread (touches the live UI queue).
				return MainThread::RunAndWait([]() -> json {
					auto* data = RE::MessageBoxMenu::GetCurrentMessageBoxData();
					if (!data)
						return json{ { "messageBoxOpen", false } };
					json buttons = json::array();
					for (const auto& b : data->buttonText)
						buttons.push_back(b.c_str() ? std::string(b.c_str()) : std::string{});
					return json{
						{ "messageBoxOpen", true },
						{ "bodyText", data->bodyText.c_str() ? std::string(data->bodyText.c_str()) : std::string{} },
						{ "buttons", std::move(buttons) },
						{ "cancelIndex", data->cancelButtonIndex },
					};
				});
			}

			if (action == "accept") {
				// With matchBody, verify the active modal's body contains it and answer its non-cancel
				// option (won't confirm an unrelated dialog); else answer by button index (default 0).
				if (const std::string matchBody = a_args.value("matchBody", std::string{}); !matchBody.empty()) {
					return MainThread::RunAndWait([matchBody]() -> json {
						auto* data = RE::MessageBoxMenu::GetCurrentMessageBoxData();
						if (!data)
							return json{ { "accepted", false }, { "reason", "no active MessageBoxMenu" } };
						if (!data->bodyText.c_str() || !ContainsNoCase(FromGame(data->bodyText.c_str()), matchBody))
							return json{ { "accepted", false }, { "reason", "body did not match matchBody" } };
						// Non-cancel button, but never out of range: fall back to 0 on a one-button box.
						const int pick = (data->cancelButtonIndex == 0 && data->buttonText.size() > 1) ? 1 : 0;
						RE::MessageBoxMenu::SelectOption(pick);
						return json{ { "accepted", true }, { "index", pick } };
					});
				}
				// Answer the active MessageBoxMenu by button index (default 0) via CommonLib's
				// SelectOption() — runs the modal's callback and dismisses it; no detour.
				const int index = a_args.value("index", 0);
				auto*     task = SKSE::GetTaskInterface();
				if (!task)
					throw ToolError(500, "SKSE TaskInterface unavailable");
				task->AddTask([index]() { RE::MessageBoxMenu::SelectOption(index); });
				return json{ { "queued", true }, { "action", "accept" }, { "index", index } };
			}

			if (action == "choose")
				return MenuEntries::Choose(a_args);

			throw ToolError(400, std::format("unknown action '{}' (list|choose|open|close|describe|accept|invoke|readBook)", action));
		}

		constexpr long long kMaxWaitHours = 100000;
		// A wait advances one AdvanceSleepWaitTick() per frame, so the cap bounds how
		// long the call blocks (20000 ticks = ~6 min at 60 fps).
		constexpr long long kMaxWaitTicks = 20000;

		// StartWaiting/StartSleeping's synchronous autosave (bSaveOnWait/bSaveOnRest) deadlocks
		// the VR main thread when triggered from here instead of the real Wait menu -- fixed by
		// suppressing the pref for the call and restoring it after.
		class ScopedAutoSaveSuppress
		{
		public:
			explicit ScopedAutoSaveSuppress(const char* a_prefName)
			{
				if (auto* coll = RE::INIPrefSettingCollection::GetSingleton())
					m_setting = coll->GetSetting(a_prefName);
				if (m_setting) {
					m_original = m_setting->GetBool();
					m_setting->SetBool(false);
				}
			}
			~ScopedAutoSaveSuppress()
			{
				if (m_setting)
					m_setting->SetBool(m_original);
			}
			ScopedAutoSaveSuppress(const ScopedAutoSaveSuppress&) = delete;
			ScopedAutoSaveSuppress& operator=(const ScopedAutoSaveSuppress&) = delete;

		private:
			RE::Setting* m_setting = nullptr;
			bool         m_original = false;
		};

		// SKSE loads plugins on the game's main thread. A task runs there only in a paused frame; in a running one it runs on
		// a job thread, beside the frame's other jobs.
		const auto g_mainThreadId = ::GetCurrentThreadId();

		constexpr auto kWaitStepTimeout = std::chrono::seconds(30);

		std::uint32_t& SleepSeconds(RE::PlayerCharacter* a_player)
		{
			return REL::Module::IsVR() ? a_player->GetVRInfoRuntimeData()->sleepSeconds : a_player->GetInfoRuntimeData().sleepSeconds;
		}

		// Pauses the game for a wait as an open menu with kPausesGame does, from the frame after the next task drain on.
		// Posted both ways: the count stays balanced and is released on every way out, a load included.
		class ScopedWaitPause
		{
		public:
			ScopedWaitPause()
			{
				MainThread::Post([]() { ++RE::UI::GetSingleton()->numPausesGame; });
			}
			~ScopedWaitPause()
			{
				MainThread::Post([]() {
					// After an error the wait still runs, and the engine would go on with it in running frames.
					if (auto* pc = RE::PlayerCharacter::GetSingleton(); pc && SleepSeconds(pc) != 0) {
						using StopSleepOrWait = void(RE::PlayerCharacter*, bool a_levelUp);
						static REL::Relocation<StopSleepOrWait> stop{ RELOCATION_ID(39346, 40417) };
						stop(pc, false);
					}
					// The engine sends this when the last pausing menu closes; one that closed during the wait was not the last.
					auto* ui = RE::UI::GetSingleton();
					if (--ui->numPausesGame == 0) {
						const RE::MenuModeChangeEvent event{ RE::SleepWaitMenu::MENU_NAME, RE::MenuModeChangeEvent::Mode::kHidden };
						ui->GetEventSource<RE::MenuModeChangeEvent>()->SendEvent(&event);
					}
				});
			}
			ScopedWaitPause(const ScopedWaitPause&) = delete;
			ScopedWaitPause& operator=(const ScopedWaitPause&) = delete;
		};

		json WaitOrSleepHandler(const json& a_args, bool a_sleep)
		{
			const auto            it = a_args.find("hours");
			constexpr const char* kHoursHint = "'hours' must be a positive integer of GAME-time hours (use `wait` with 'ms' or 'until' for real time)";
			if (it == a_args.end() || !it->is_number_integer())
				throw ToolError(400, kHoursHint);
			const long long hours = it->get<long long>();
			if (hours <= 0)
				throw ToolError(400, kHoursHint);
			if (hours > kMaxWaitHours)
				throw ToolError(400, std::format("'hours' must be <= {}", kMaxWaitHours));

			static std::mutex running;  // a second wait would overwrite the first one's hours
			std::lock_guard   lock(running);
			const json        check = MainThread::RunAndWait([hours]() -> json {
				auto* pc = RE::PlayerCharacter::GetSingleton();
				if (!pc)
					return json{ { "completed", false }, { "reason", "no PlayerCharacter" } };
				if (!pc->CanSleepWait(nullptr))
					return json{ { "completed", false }, { "reason", "blocked (see the in-game HUD message just shown)" } };

				using namespace RE::literals;
				std::int32_t secondsPerTick = "iSecondsToSleepPerUpdate"_gs.value_or(900);
				if (secondsPerTick <= 0)
					secondsPerTick = 900;
				const long long ticks = (hours * 3600 + secondsPerTick - 1) / secondsPerTick;
				if (ticks > kMaxWaitTicks)
					throw ToolError(400, std::format("'hours' needs {} ticks at the current {}s/tick rate (> {} limit)", ticks, secondsPerTick, kMaxWaitTicks));
				return json{ { "ticks", ticks } };
			});
			if (!check.contains("ticks"))
				return check;

			// Start and tick only in paused frames, as SleepWaitMenu does. In a running frame each marker a far
			// patrolling actor passes queues a task with a reference to it; an actor with hours to catch up on passes
			// 1024 in one tick, its 10-bit refcount wraps and the engine frees it alive.
			ScopedWaitPause pause;
			const long long maxPolls = check["ticks"].get<long long>() * 2 + 200;
			json            left;  // seconds to go, null until the wait has started
			for (long long polls = 0; polls < maxPolls; ++polls) {
				const json step = MainThread::RunAndWait([hours, a_sleep, left]() -> json {
					auto* pc = RE::PlayerCharacter::GetSingleton();
					if (!pc || ::GetCurrentThreadId() != g_mainThreadId)
						return json{ { "left", left }, { "done", false } };
					const std::uint32_t& seconds = SleepSeconds(pc);
					if (left.is_null()) {
						ScopedAutoSaveSuppress noAutoSave(a_sleep ? "bSaveOnRest" : "bSaveOnWait");
						if (a_sleep)
							pc->StartSleeping(static_cast<std::int32_t>(hours));
						else
							pc->StartWaiting(static_cast<std::int32_t>(hours));
					} else if (seconds != 0 && seconds == left.get<std::uint32_t>()) {
						pc->AdvanceSleepWaitTick();  // unless the engine has: its free camera update ticks in paused frames too
					}
					// Survival Mode's level-up after a sleep keeps `sleeping` set until its menu closes, and a running
					// frame before that menu opens would tick once more.
					const bool settled = !pc->GetPlayerFlags().sleeping || RE::UI::GetSingleton()->numPausesGame > 1;
					return json{ { "left", seconds }, { "done", seconds == 0 && settled } };
				},
					kWaitStepTimeout);
				if (step["done"].get<bool>())
					return json{ { "completed", true }, { "hours", hours } };
				left = step["left"];
				std::this_thread::sleep_for(std::chrono::milliseconds(5));  // so the next step meets the next frame's task drain
			}
			throw ToolError(504, std::format("wait still running after {} polls", maxPolls));
		}

		// Identify a placed reference — the form's identity plus its base object and position.
		// Actors get a live combat snapshot (health, stamina, attack state, level, hostility) so 'refs formType=Actor'
		// is an actual check on the NPCs in the scene, not just their names.
		json IdentifyRef(RE::TESObjectREFR* a_ref)
		{
			if (!a_ref)
				return nullptr;
			json j = IdentifyForm(a_ref);
			if (!j.contains("name")) {
				if (auto* actor = a_ref->As<RE::Actor>())
					if (const char* n = actor->GetDisplayFullName(); n && *n)
						j["name"] = n;
			}
			if (auto* base = a_ref->GetBaseObject()) {
				j["base"] = IdentifyForm(base);
				if (auto* model = base->As<RE::TESModel>(); model && model->GetModel() && *model->GetModel())
					j["model"] = model->GetModel();
			}
			const auto p = a_ref->GetPosition();
			j["position"] = json::array({ p.x, p.y, p.z });
			const auto r = a_ref->GetAngle();
			j["rotation"] = json::array({ r.x, r.y, r.z });
			if (auto* cell = a_ref->GetParentCell())
				j["cell"] = IdentifyForm(cell);
			const auto bMin = a_ref->GetBoundMin();
			const auto bMax = a_ref->GetBoundMax();
			if (bMin != RE::NiPoint3{} || bMax != RE::NiPoint3{}) {
				j["bounds"] = json{
					{ "min", json::array({ bMin.x, bMin.y, bMin.z }) },
					{ "max", json::array({ bMax.x, bMax.y, bMax.z }) },
				};
			}

			if (auto* actor = a_ref->As<RE::Actor>()) {
				json a{ { "level", actor->GetLevel() }, { "alive", !actor->IsDead() }, { "loaded3D", actor->Is3DLoaded() } };
				if (auto* avo = actor->AsActorValueOwner()) {
					a["health"] = avo->GetActorValue(RE::ActorValue::kHealth);
					a["healthMax"] = avo->GetPermanentActorValue(RE::ActorValue::kHealth);
					a["stamina"] = avo->GetActorValue(RE::ActorValue::kStamina);
					a["staminaMax"] = avo->GetPermanentActorValue(RE::ActorValue::kStamina);
				}
				// The console's GetAttackState: 0 none, 1 draw, 2 swing, 3 hit, 4 next attack, 5 follow-through, 6 bash, 8-13 bow.
				if (auto* state = actor->AsActorState())
					a["attackState"] = static_cast<int>(state->GetAttackState());
				if (auto* pc = RE::PlayerCharacter::GetSingleton(); pc && actor != pc)
					a["hostileToPlayer"] = actor->IsHostileToActor(pc);
				a["playerTeammate"] = actor->IsPlayerTeammate();
				j["actor"] = std::move(a);
			}
			return j;
		}

		// Where a reference's bounds land on the picture; null while it has no 3D or a hidden one, as editor markers have.
		json ScreenOf(const RE::TESObjectREFR* a_ref, const ScreenBounds::WorldToCam& a_camera)
		{
			const auto* root = a_ref->Get3D();
			if (!root || root->GetAppCulled())
				return nullptr;
			const auto  vec = [](const RE::NiPoint3& a_v) { return ScreenBounds::Vec3{ a_v.x, a_v.y, a_v.z }; };
			const auto& m = root->world.rotate.entry;
			const auto  corners = ScreenBounds::Corners(vec(a_ref->GetBoundMin()), vec(a_ref->GetBoundMax()),
				{ { { m[0][0], m[0][1], m[0][2] }, { m[1][0], m[1][1], m[1][2] }, { m[2][0], m[2][1], m[2][2] } } },
				root->world.scale, vec(root->world.translate));
			const auto  screen = ScreenBounds::Project(a_camera, corners);
			if (!screen)
				return json{ { "inFrame", false } };
			return ViewAssetsLogic::ScreenJson(screen);
		}

		// ---- lights: which NiLights hang under a reference's 3D, and whether the renderer uses them ----

		// One read's limits: graph nodes visited, parent links walked (paths and owners), lights emitted.
		constexpr std::size_t kLightNodeBudget = 50000;
		constexpr std::size_t kLightParentStepBudget = 100000;
		constexpr std::size_t kLightPathDepth = 64;
		constexpr std::size_t kLightOwnerDepth = 256;

		constexpr const char* kLightObservation =
			"inScene reads the world ShadowSceneNode's activeLights / activeShadowLights at the moment of this read: "
			"'active' or 'shadow' means the renderer is lighting with that NiLight this frame, not that it visibly "
			"lights anything; false means it is in neither list";

		// NiLight -> "active" / "shadow" for every light the world ShadowSceneNode is lighting with.
		using ActiveLightIndex = std::unordered_map<const RE::NiLight*, const char*>;

		ActiveLightIndex IndexActiveLights()
		{
			ActiveLightIndex index;
			auto*            ssn = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			if (!ssn)
				return index;
			auto& data = ssn->GetRuntimeData();
			for (const auto& bl : data.activeLights)
				if (bl && bl->light)
					index.emplace(bl->light.get(), "active");
			for (const auto& bl : data.activeShadowLights)
				if (bl && bl->light)
					index[bl->light.get()] = "shadow";
			return index;
		}

		// "NPC Root [Root] > ... > MagicRight" from a_root (or the top of the graph) down to the
		// light's parent node; at most kLightPathDepth names, each step charged to a_budget. A path
		// cut short starts with "... ".
		std::string NodePath(const RE::NiAVObject* a_object, const RE::NiAVObject* a_root, InspectLogic::TraversalBudget& a_budget)
		{
			std::vector<std::string> names;
			bool                     cut = false;
			for (const RE::NiAVObject* n = a_object->parent; n; n = n->parent) {
				if (names.size() >= kLightPathDepth || !a_budget.StepParent()) {
					cut = true;
					break;
				}
				names.emplace_back(n->name.c_str() ? n->name.c_str() : "");
				if (n == a_root)
					break;
			}
			std::string path;
			for (auto it = names.rbegin(); it != names.rend(); ++it)
				path += (path.empty() ? "" : " > ") + (it->empty() ? std::string("(unnamed)") : *it);
			return cut ? "... " + path : path;
		}

		// The reference whose 3D this object hangs under, from the nearest ancestor that carries one;
		// nullptr when none is found within kLightOwnerDepth steps or the budget.
		RE::TESObjectREFR* OwnerOf(const RE::NiAVObject* a_object, InspectLogic::TraversalBudget& a_budget)
		{
			std::size_t depth = 0;
			for (const RE::NiAVObject* n = a_object; n; n = n->parent) {
				if (depth++ >= kLightOwnerDepth || !a_budget.StepParent())
					return nullptr;
				if (auto* ref = n->GetUserData())
					return ref;
			}
			return nullptr;
		}

		json DescribeLight(const RE::NiLight* a_light, const RE::NiAVObject* a_root, const ActiveLightIndex& a_active, InspectLogic::TraversalBudget& a_budget)
		{
			const auto& data = a_light->GetLightRuntimeData();
			const auto  pos = a_light->world.translate;
			const auto  scene = a_active.find(a_light);
			json        j{
				{ "name", a_light->name.c_str() ? a_light->name.c_str() : "" },
				{ "type", a_light->GetRTTI() && a_light->GetRTTI()->GetName() ? a_light->GetRTTI()->GetName() : "" },
				{ "path", NodePath(a_light, a_root, a_budget) },
				{ "diffuse", json::array({ data.diffuse.red, data.diffuse.green, data.diffuse.blue }) },
				{ "radius", data.radius.x },
				{ "fade", data.fade },
				{ "fadeAmount", a_light->fadeAmount },
				{ "appCulled", a_light->GetAppCulled() },
				{ "inScene", scene != a_active.end() ? json(scene->second) : json(false) },
				{ "position", json::array({ pos.x, pos.y, pos.z }) },
			};
			return j;
		}

		// Every node under a_root in graph order whose name contains a_filter, each charged to a_budget.
		json NodesUnder(const RE::NiAVObject* a_root, const std::string& a_filter, InspectLogic::TraversalBudget& a_budget)
		{
			struct Entry
			{
				const RE::NiAVObject* object;
				const char*           parent;
				std::size_t           depth;
			};
			json                                      out = json::array();
			std::vector<Entry>                        stack;
			std::unordered_set<const RE::NiAVObject*> visited;
			if (a_root)
				stack.push_back({ a_root, nullptr, 0 });
			while (!stack.empty()) {
				const auto [object, parent, depth] = stack.back();
				stack.pop_back();
				if (!object || !visited.insert(object).second)
					continue;
				if (!a_budget.VisitNode())
					break;
				const char* name = object->name.c_str();
				if (ContainsNoCase(name ? name : "", a_filter)) {
					if (!a_budget.Emit())
						break;
					const auto* rtti = object->GetRTTI();
					out.push_back({ { "name", name ? name : "" },
						{ "type", rtti ? rtti->GetName() : "" },
						{ "culled", object->GetAppCulled() },
						{ "depth", depth },
						{ "parent", parent ? json(parent) : json(nullptr) } });
				}
				if (auto* node = const_cast<RE::NiAVObject*>(object)->AsNode()) {
					auto& children = node->GetChildren();
					// free_idx(), not size(): size() skips null slots, so indexing up to it misses the children after one.
					for (auto i = children.free_idx(); i > 0; --i)
						if (const auto& child = children[i - 1])
							stack.push_back({ child.get(), name ? name : "", depth + 1 });
				}
			}
			return out;
		}

		// A node reached twice (a shared child) is read once; every node is charged to a_budget.
		json LightsUnder(const RE::NiAVObject* a_root, const ActiveLightIndex& a_active, InspectLogic::TraversalBudget& a_budget,
			std::unordered_set<const RE::NiAVObject*>& a_visited)
		{
			json                               out = json::array();
			std::vector<const RE::NiAVObject*> stack;
			if (a_root)
				stack.push_back(a_root);
			while (!stack.empty()) {
				const RE::NiAVObject* object = stack.back();
				stack.pop_back();
				if (!object || !a_visited.insert(object).second)
					continue;
				if (!a_budget.VisitNode())
					break;
				if (const auto* light = netimmerse_cast<const RE::NiLight*>(object)) {
					if (!a_budget.Emit())
						break;
					out.push_back(DescribeLight(light, a_root, a_active, a_budget));
				}
				if (auto* node = const_cast<RE::NiAVObject*>(object)->AsNode()) {
					auto& children = node->GetChildren();
					for (auto i = children.free_idx(); i > 0; --i)
						if (const auto& child = children[i - 1])
							stack.push_back(child.get());
				}
			}
			return out;
		}

		// Every NiLight under a_root, each node charged to a_budget.
		void CollectLightObjects(const RE::NiAVObject* a_root, std::vector<const RE::NiLight*>& a_out, InspectLogic::TraversalBudget& a_budget)
		{
			std::vector<const RE::NiAVObject*> stack;
			if (a_root)
				stack.push_back(a_root);
			while (!stack.empty()) {
				const RE::NiAVObject* object = stack.back();
				stack.pop_back();
				if (!object)
					continue;
				if (!a_budget.VisitNode())
					return;
				if (const auto* light = netimmerse_cast<const RE::NiLight*>(object))
					a_out.push_back(light);
				if (auto* node = const_cast<RE::NiAVObject*>(object)->AsNode()) {
					auto& children = node->GetChildren();
					for (auto i = children.free_idx(); i > 0; --i)
						if (const auto& child = children[i - 1])
							stack.push_back(child.get());
				}
			}
		}

		json LightsCoverage(const InspectLogic::TraversalBudget& a_budget)
		{
			json by = json::array();
			for (const auto& b : a_budget.TruncatedBy())
				by.push_back(b);
			return json{
				{ "truncated", a_budget.Truncated() },
				{ "truncatedBy", std::move(by) },
				{ "nodesVisited", a_budget.Nodes() },
				{ "nodeBudget", a_budget.MaxNodes() },
				{ "parentSteps", a_budget.ParentSteps() },
				{ "parentStepBudget", a_budget.MaxParentSteps() },
				{ "lightsEmitted", a_budget.Output() },
				{ "outputBudget", a_budget.MaxOutput() },
			};
		}

		// ---- hands: one main-thread snapshot of what each hand holds and what its caster shows ----

		const char* WeaponStateName(RE::WEAPON_STATE a_state)
		{
			switch (a_state) {
			case RE::WEAPON_STATE::kSheathed:
				return "sheathed";
			case RE::WEAPON_STATE::kWantToDraw:
				return "wantToDraw";
			case RE::WEAPON_STATE::kDrawing:
				return "drawing";
			case RE::WEAPON_STATE::kDrawn:
				return "drawn";
			case RE::WEAPON_STATE::kWantToSheathe:
				return "wantToSheathe";
			case RE::WEAPON_STATE::kSheathing:
				return "sheathing";
			default:
				return "unknown";
			}
		}

		const char* CasterStateName(RE::MagicCaster::State a_state)
		{
			switch (a_state) {
			case RE::MagicCaster::State::kNone:
				return "none";
			case RE::MagicCaster::State::kReady:
				return "ready";
			case RE::MagicCaster::State::kCharging:
				return "charging";
			case RE::MagicCaster::State::kCasting:
				return "casting";
			default:
				return "other";
			}
		}

		RE::ActorMagicCaster* HandCaster(RE::Actor* a_actor, bool a_left)
		{
			return a_actor->GetActorRuntimeData().magicCasters[a_left ? RE::Actor::SlotTypes::kLeftHand : RE::Actor::SlotTypes::kRightHand];
		}

		// Whether a_art is the casting art of one of the spell's effects.
		bool SpellUsesArt(const RE::SpellItem* a_spell, const RE::BGSArtObject* a_art)
		{
			for (const auto* effect : a_spell->effects)
				if (effect && effect->baseEffect && effect->baseEffect->data.castingArt == a_art)
					return true;
			return false;
		}

		json DescribeHand(RE::Actor* a_actor, bool a_left, InspectLogic::HandObservation& a_obs, const ActiveLightIndex* a_active,
			InspectLogic::TraversalBudget* a_budget)
		{
			auto* equipped = a_actor->GetEquippedObject(a_left);
			auto* spell = equipped ? equipped->As<RE::SpellItem>() : nullptr;
			a_obs.holdsSpell = spell != nullptr;
			json j{ { "equipped", IdentifyForm(equipped) } };
			if (a_active && a_budget) {
				// Lights hung on what the hand holds (a weapon or staff light, an enchantment light), from both 3D trees.
				// Each entry says which scene list it is in; that is not proof it is visible.
				const char*                     nodeName = a_left ? "SHIELD" : "WEAPON";
				json                            held = json::array();
				std::vector<HeldLights::Search> searches;
				std::vector<HeldLights::Entry>  entries;
				auto*                           thirdRoot = a_actor->Get3D(false);
				for (const bool firstPerson : { false, true }) {
					auto* root = firstPerson ? a_actor->Get3D(true) : thirdRoot;
					// Only the player has a separate first-person tree; an NPC's Get3D(true) returns its third-person
					// root, which would list each of its lights twice.
					if (firstPerson && (!root || root == thirdRoot))
						continue;
					HeldLights::Search search{ firstPerson ? "firstPerson" : "thirdPerson", nodeName };
					search.rootLoaded = root != nullptr;
					auto* node = root ? root->GetObjectByName(nodeName) : nullptr;
					search.nodeFound = node != nullptr;
					searches.push_back(search);
					if (!node)
						continue;
					std::vector<const RE::NiLight*> lights;
					CollectLightObjects(node, lights, *a_budget);
					for (const auto* light : lights) {
						if (!a_budget->Emit())
							break;  // the read's output limit covers held lights too; a refusal leaves the search incomplete
						const auto scene = a_active->find(light);
						entries.push_back({ reinterpret_cast<std::uintptr_t>(light), HeldLights::MembershipOf(scene == a_active->end() ? nullptr : scene->second) });
						json entry = DescribeLight(light, node, *a_active, *a_budget);
						entry["view"] = search.view;
						entry["lightId"] = std::format("{:X}", reinterpret_cast<std::uintptr_t>(light));
						held.push_back(std::move(entry));
					}
				}
				j["heldLights"] = std::move(held);
				j.update(HeldLights::SummaryFields(searches, HeldLights::Summarize(searches, entries), a_budget->Truncated()));
			}
			auto* caster = HandCaster(a_actor, a_left);
			a_obs.casterPresent = caster != nullptr;
			if (!caster) {
				j["caster"] = nullptr;
				return j;
			}
			// The engine's attach sequence: an equip clears the attached flag and names the art to attach
			// (castingArt), a clone task loads it, then the clone is recorded and the flag set again.
			const RE::NiNode* attached = caster->castingArtData.attachedArt.get();
			a_obs.artAttached = caster->flags.any(RE::ActorMagicCaster::Flags::kCastingArtAttached);
			a_obs.artLoading = caster->cloneTask.get() != nullptr;
			a_obs.artPending = caster->castingArt != nullptr;
			a_obs.artNodePresent = attached != nullptr;
			if (spell && caster->castingArt)
				a_obs.pendingMatchesEquipped = SpellUsesArt(spell, caster->castingArt);
			json c{
				{ "state", CasterStateName(caster->state.get()) },
				{ "stateValue", caster->state.underlying() },
				{ "currentSpell", IdentifyForm(caster->currentSpell) },
				{ "castingArt", IdentifyForm(caster->castingArt) },
				{ "castingArtPending", a_obs.artPending },
				{ "pendingArtMatchesEquipped", a_obs.pendingMatchesEquipped ? json(*a_obs.pendingMatchesEquipped) : json(nullptr) },
				{ "castingArtLoading", a_obs.artLoading },
				{ "castingArtAttached", a_obs.artAttached },
				{ "attachedArtNode", attached && attached->name.c_str() ? json(attached->name.c_str()) : json(nullptr) },
				{ "magicNode", caster->magicNode && caster->magicNode->name.c_str() ? json(caster->magicNode->name.c_str()) : json(nullptr) },
			};
			// The hand light the engine gives a readied spell (its magic effect's casting light).
			if (a_active && a_budget && caster->light && caster->light->light)
				c["light"] = DescribeLight(caster->light->light.get(), nullptr, *a_active, *a_budget);
			else
				c["light"] = nullptr;
			j["caster"] = std::move(c);
			return j;
		}

		struct HandsSnapshot
		{
			InspectLogic::HandsObservation observation;
			json                           report;
		};

		// Main thread. The JSON and the waitUntil predicates are built from the same reads.
		HandsSnapshot SnapshotHands(RE::Actor* a_actor, const ActiveLightIndex* a_active, InspectLogic::TraversalBudget* a_budget)
		{
			HandsSnapshot snap;
			snap.report["left"] = DescribeHand(a_actor, true, snap.observation.left, a_active, a_budget);
			snap.report["right"] = DescribeHand(a_actor, false, snap.observation.right, a_active, a_budget);
			if (auto* state = a_actor->AsActorState()) {
				const auto weaponState = state->GetWeaponState();
				snap.observation.settledDrawn = weaponState == RE::WEAPON_STATE::kDrawn;
				snap.report["weaponDrawn"] = state->IsWeaponDrawn();
				snap.report["weaponState"] = WeaponStateName(weaponState);
				snap.report["weaponSettledDrawn"] = snap.observation.settledDrawn;
			} else {
				snap.report["weaponDrawn"] = nullptr;
				snap.report["weaponState"] = nullptr;
				snap.report["weaponSettledDrawn"] = nullptr;
			}
			snap.report["castingArtReady"] = InspectLogic::ArtAttachedOrNoSpell(snap.observation.left) &&
			                                 InspectLogic::ArtAttachedOrNoSpell(snap.observation.right);
			snap.report["handsReady"] = InspectLogic::HandsReady(snap.observation);
			return snap;
		}

		json DescribeHands(RE::Actor* a_actor, const ActiveLightIndex& a_active, InspectLogic::TraversalBudget& a_budget)
		{
			return SnapshotHands(a_actor, &a_active, &a_budget).report;
		}

		int InspectLimit(const json& a_args, const char* a_kind)
		{
			const auto it = a_args.find("limit");
			if (it == a_args.end())
				return 100;
			if (!it->is_number_integer() || it->get<std::int64_t>() < 0 || it->get<std::int64_t>() > std::numeric_limits<int>::max())
				throw ToolError(400, std::format("inspect {}: 'limit' must be an integer 0..{}", a_kind, std::numeric_limits<int>::max()));
			return it->get<int>();
		}

		// Normalize a form-type filter to a substring needle. The engine's type strings are 4-char
		// codes (ACHR, NPC_, CONT, WEAP); map common friendly names ('actor', 'weapon') onto them so
		// a substring match works (a longer friendly name like "weapon" never matches "weap"
		// otherwise). A raw code or prefix ('ACH') still matches. Shared by 'refs' and 'inventory'.
		std::string FormTypeNeedle(std::string a_filter)
		{
			a_filter = ToLower(a_filter);
			static const std::unordered_map<std::string, std::string> kAlias{
				{ "actor", "achr" }, { "npc", "npc_" }, { "container", "cont" },
				{ "door", "door" }, { "weapon", "weap" }, { "armor", "armo" },
				{ "book", "book" }, { "ingredient", "ingr" }, { "potion", "alch" },
				{ "misc", "misc" }, { "light", "ligh" }, { "furniture", "furn" },
				{ "activator", "acti" }, { "flora", "flor" }, { "tree", "tree" },
				{ "static", "stat" }, { "key", "keym" }, { "scroll", "scrl" },
				{ "ammo", "ammo" }, { "soulgem", "slgm" }
			};
			if (auto it = kAlias.find(a_filter); it != kAlias.end())
				return it->second;
			return a_filter;
		}

		// inspect: read live game state. The value-returning primitive — each read runs on the
		// main thread and its result is returned synchronously, EXCEPT kind=health, which is
		// answered off-thread for liveness (it must not depend on the main thread it reports on).
		// Built-in kinds: state | health | vm | scene | refs; a consumer-registered kind (C-ABI
		// RegisterToolExtension "inspect") is dispatched too, and 'extensions' lists those.
		json InspectHandler(const json& a_args, const ToolContext& a_ctx)
		{
			const std::string kind = a_args.value("kind", std::string("state"));

			// The one inspect kind answered WITHOUT RunAndWait: it probes the main thread's
			// responsiveness, so it must not depend on it (mirrors GET /api/health).
			// lastLifecycle is REST-only — MCP clients get lifecycle via notifications.
			if (kind == "health") {
				json out{
					{ "frame", game::CurrentFrame() },
					{ "lastTaskFrame", MainThread::LastCompletedFrame() },
					{ "pendingTasks", MainThread::PendingTasks() },
				};
				out.update(InstanceIdentity());  // pid, port, exe, vr
				return out;
			}

			if (kind == "state") {
				json       out = MainThread::RunAndWait([]() -> json {
					auto*      pc = RE::PlayerCharacter::GetSingleton();
					const bool loaded = pc && pc->Get3D() != nullptr;
					const auto alwaysActive = BackgroundRun::AlwaysActive();
					return json{
						{ "plugin", "devbench" },
						{ "version", DEVBENCH_VERSION_STRING },
						{ "playerLoaded", loaded },
						{ "frame", game::CurrentFrame() },
						{ "alwaysActive", alwaysActive ? json(*alwaysActive) : json(nullptr) },
					};
				});
				const bool focused = BackgroundRun::WindowFocused();
				out["windowFocused"] = focused;
				const auto alwaysActive = out["alwaysActive"].is_boolean() ? std::optional<bool>(out["alwaysActive"].get<bool>()) : std::nullopt;
				if (auto warning = InspectLogic::BackgroundWarning(focused, alwaysActive); !warning.empty())
					out["warning"] = std::move(warning);
				// pid/port/exe/vr identify which instance answered — with multiple games on
				// adjacent auto-iterated ports, a caller can confirm it's talking to the
				// intended one instead of silently misattaching. Shared with /api/health.
				out.update(InstanceIdentity());
				return out;
			}

			// vm: Papyrus VM health — how loaded the script engine is (spot script lag).
			if (kind == "vm") {
				return MainThread::RunAndWait([]() -> json {
					auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
					if (!vm)
						return json{ { "available", false } };
					std::size_t types = 0;
					{
						RE::BSSpinLockGuard l(vm->typeInfoLock);
						types = vm->objectTypeMap.size();
					}
					std::size_t running = 0;
					{
						RE::BSSpinLockGuard l(vm->runningStacksLock);
						running = vm->allRunningStacks.size();
					}
					return json{
						{ "available", true },
						{ "loadedTypes", types },
						{ "attachedScripts", vm->scriptCount },
						{ "arrays", vm->arrayCount },
						{ "runningStacks", running },
						{ "frozenStacks", vm->frozenStacksCount },
						{ "overstressed", vm->overstressed },
					};
				});
			}

			// scene: the player's live context — cell/worldspace/location, position, time, weather.
			if (kind == "scene") {
				return MainThread::RunAndWait([]() -> json {
					auto* pc = RE::PlayerCharacter::GetSingleton();
					if (!pc || !pc->Get3D())
						return json{ { "playerLoaded", false } };
					json j{ { "playerLoaded", true } };
					if (auto* cell = pc->GetParentCell())
						j["cell"] = IdentifyForm(cell);
					if (auto* ws = pc->GetWorldspace())
						j["worldspace"] = IdentifyForm(ws);
					if (auto* loc = pc->GetCurrentLocation())
						j["location"] = IdentifyForm(loc);
					const auto p = pc->GetPosition();
					j["position"] = json::array({ p.x, p.y, p.z });
					if (auto* cal = RE::Calendar::GetSingleton()) {
						j["gameHour"] = cal->GetHour();
						j["daysPassed"] = cal->GetDaysPassed();
					}
					if (auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather)
						j["weather"] = IdentifyForm(sky->currentWeather);
					return j;
				});
			}

			// mods: the active load order — the environment fingerprint a repro/CI run pins against.
			// Full (ESM/ESP) and light (ESL/.esl, FE slot) plugins are separate index spaces, so they
			// are reported separately with their load-order index. Uses the TESDataHandler accessors
			// (not the raw collection) so VR's ESL redirection is handled.
			if (kind == "mods") {
				return MainThread::RunAndWait([]() -> json {
					auto* dh = RE::TESDataHandler::GetSingleton();
					if (!dh)
						throw ToolError(503, "TESDataHandler unavailable (no data loaded?)");
					auto enumerate = [](const RE::TESFile* const* files, std::size_t count, bool light) {
						json arr = json::array();
						for (std::size_t i = 0; i < count; ++i) {
							const auto* f = files[i];
							if (!f)
								continue;
							arr.push_back(json{
								{ "index", light ? f->GetSmallFileCompileIndex() : f->GetCompileIndex() },
								{ "name", std::string(f->GetFilename()) },
							});
						}
						return arr;
					};
					const std::uint8_t  full = dh->GetLoadedModCount();
					const std::uint16_t light = dh->GetLoadedLightModCount();
					return json{
						{ "count", full },
						{ "lightCount", light },
						{ "total", static_cast<int>(full) + static_cast<int>(light) },
						{ "plugins", enumerate(dh->GetLoadedMods(), full, false) },
						{ "lightPlugins", enumerate(dh->GetLoadedLightMods(), light, true) },
					};
				});
			}

			// player: a deep snapshot of the player actor (0x14) beyond the generic refs shape — the
			// stats a gameplay test reads constantly. Core actor values report current vs permanent
			// (max), so a test can assert damage/restore without a second call.
			if (kind == "player") {
				return MainThread::RunAndWait([]() -> json {
					auto* pc = RE::PlayerCharacter::GetSingleton();
					if (!pc || !pc->Get3D())
						return json{ { "playerLoaded", false } };
					json j{
						{ "playerLoaded", true },
						{ "level", pc->GetLevel() },
						{ "gold", pc->GetGoldAmount() },
					};
					if (const char* n = pc->GetName(); n && *n)
						j["name"] = FromGame(n);
					if (auto* base = pc->GetActorBase()) {
						switch (base->GetSex()) {
						case RE::SEX::kMale:
							j["sex"] = "male";
							break;
						case RE::SEX::kFemale:
							j["sex"] = "female";
							break;
						default:
							j["sex"] = "none";
							break;
						}
					}
					if (auto* race = pc->GetRace())
						j["race"] = IdentifyForm(race);
					if (auto* avo = pc->AsActorValueOwner()) {
						auto av = [&](RE::ActorValue a) {
							return json{
								{ "current", avo->GetActorValue(a) },
								{ "max", avo->GetPermanentActorValue(a) },
							};
						};
						j["actorValues"] = json{
							{ "health", av(RE::ActorValue::kHealth) },
							{ "magicka", av(RE::ActorValue::kMagicka) },
							{ "stamina", av(RE::ActorValue::kStamina) },
							{ "carryWeight", av(RE::ActorValue::kCarryWeight) },
						};
					}
					j["equipped"] = json{
						{ "right", IdentifyForm(pc->GetEquippedObject(false)) },
						{ "left", IdentifyForm(pc->GetEquippedObject(true)) },
						{ "ammo", IdentifyForm(pc->GetCurrentAmmo()) },
					};
					const auto                    active = IndexActiveLights();
					InspectLogic::TraversalBudget budget(kLightNodeBudget, kLightParentStepBudget, kLightNodeBudget);
					j["hands"] = DescribeHands(pc, active, budget);
					return j;
				});
			}

			// inventory: items held by the player (default) or any container ref ('formId'). Each item
			// is the form's identity plus count, equipped/worn, and value/weight when the base carries
			// them. Optional 'formType' substring filter and 'limit' (default 100), mirroring 'refs'.
			if (kind == "inventory") {
				const std::string formId = a_args.value("formId", std::string{});
				const std::string typeFilter = a_args.value("formType", std::string{});
				const int         limit = InspectLimit(a_args, "inventory");
				return MainThread::RunAndWait([=]() -> json {
					RE::TESObjectREFR* owner = nullptr;
					if (formId.empty()) {
						owner = RE::PlayerCharacter::GetSingleton();
					} else {
						RE::TESForm* f = LookupFormArg(formId);
						owner = f ? f->As<RE::TESObjectREFR>() : nullptr;
					}
					if (!owner)
						throw ToolError(404, "inspect inventory: owner ref not found");

					const std::string needle = FormTypeNeedle(typeFilter);
					auto              inv = owner->GetInventory();
					json              items = json::array();
					int               total = 0;
					for (auto& [obj, entry] : inv) {
						if (!obj || entry.first <= 0)
							continue;
						if (!needle.empty()) {
							const std::string t = ToLower(RE::FormTypeToString(obj->GetFormType()));
							if (t.find(needle) == std::string::npos)
								continue;
						}
						++total;
						if (static_cast<int>(items.size()) >= limit)
							continue;
						json item = IdentifyForm(obj);
						item["count"] = entry.first;
						if (auto* v = obj->As<RE::TESValueForm>())
							item["value"] = v->value;
						if (auto* w = obj->As<RE::TESWeightForm>())
							item["weight"] = w->weight;
						if (entry.second)
							item["equipped"] = entry.second->IsWorn();
						items.push_back(std::move(item));
					}
					return json{
						{ "owner", IdentifyForm(owner) },
						{ "count", total },
						{ "returned", static_cast<int>(items.size()) },
						{ "truncated", total > static_cast<int>(items.size()) },
						{ "items", std::move(items) },
					};
				});
			}

			// quests: the journal — quests that are running or completed, each with its current stage
			// and non-dormant objectives. 'active' marks the player's tracked quest. 'limit' default 100.
			if (kind == "quests") {
				const int limit = InspectLimit(a_args, "quests");
				return MainThread::RunAndWait([=]() -> json {
					auto* dh = RE::TESDataHandler::GetSingleton();
					if (!dh)
						throw ToolError(503, "TESDataHandler unavailable (no data loaded?)");
					auto objState = [](RE::QUEST_OBJECTIVE_STATE s) -> const char* {
						switch (s) {
						case RE::QUEST_OBJECTIVE_STATE::kDisplayed:
							return "displayed";
						case RE::QUEST_OBJECTIVE_STATE::kCompleted:
						case RE::QUEST_OBJECTIVE_STATE::kCompletedDisplayed:
							return "completed";
						case RE::QUEST_OBJECTIVE_STATE::kFailed:
						case RE::QUEST_OBJECTIVE_STATE::kFailedDisplayed:
							return "failed";
						default:
							return "dormant";
						}
					};
					json quests = json::array();
					int  total = 0;
					for (auto* q : dh->GetFormArray<RE::TESQuest>()) {
						if (!q || !(q->IsRunning() || q->IsCompleted()))
							continue;
						// Skip system/dialogue/scene quests (type kNone) — the journal only shows
						// player-facing quests, which carry a category type (MainQuest, Misc, …).
						if (q->GetType() == RE::QUEST_DATA::Type::kNone)
							continue;
						json objs = json::array();
						for (auto* obj : q->objectives) {
							if (!obj || obj->state.get() == RE::QUEST_OBJECTIVE_STATE::kDormant)
								continue;
							objs.push_back(json{
								{ "index", obj->index },
								{ "text", std::string(obj->displayText.c_str() ? obj->displayText.c_str() : "") },
								{ "state", objState(obj->state.get()) },
							});
						}
						// Require actual journal progress — drops radiant/encounter controllers (e.g.
						// "Skooma Dealer") that sit at stage 0 with no objectives while "running".
						const bool inJournal = q->GetCurrentStageID() > 0 || !objs.empty() || q->IsCompleted();
						if (!inJournal)
							continue;
						++total;
						if (static_cast<int>(quests.size()) >= limit)
							continue;
						json jq = IdentifyForm(q);
						jq["stage"] = q->GetCurrentStageID();
						jq["type"] = static_cast<int>(q->GetType());
						jq["active"] = q->IsActive();
						jq["completed"] = q->IsCompleted();
						jq["objectives"] = std::move(objs);
						quests.push_back(std::move(jq));
					}
					return json{
						{ "count", total },
						{ "returned", static_cast<int>(quests.size()) },
						{ "truncated", total > static_cast<int>(quests.size()) },
						{ "quests", std::move(quests) },
					};
				});
			}

			// effects: active magic effects on the player (default) or any actor ('formId') — what
			// buff/debuff/combat state is live. Each effect is its source spell + base effect setting
			// with magnitude, duration, and elapsed seconds. Iterate via MagicTarget::VisitActiveEffects
			// (the engine's own traversal) rather than walking GetActiveEffectList() by hand — the
			// latter CTDs in multi-runtime builds (Actor's override is SE/AE-only; the cross-runtime
			// path needs the visitor, which also handles VR's snapshot + locking).
			if (kind == "effects") {
				const std::string formId = a_args.value("formId", std::string{});
				return MainThread::RunAndWait([=]() -> json {
					RE::Actor* actor = nullptr;
					if (formId.empty()) {
						actor = RE::PlayerCharacter::GetSingleton();
					} else {
						RE::TESForm* f = LookupFormArg(formId);
						actor = f ? f->As<RE::Actor>() : nullptr;
					}
					if (!actor)
						throw ToolError(404, "inspect effects: actor not found");

					json effects = json::array();
					// Reach MagicTarget via AsMagicTarget() (runtime-versioned cast), not the implicit
					// Actor→MagicTarget upcast: in multi-runtime builds the compile-time base offset is
					// wrong, so calling through `actor->` reads a bad subobject — that's what CTD'd the
					// original walk. Then use each runtime's documented path: GetActiveEffectList() is
					// the native list on SE/AE; on VR that's a limited shim (CLib notes the caveats),
					// where VisitActiveEffects() is the robust traversal. VisitActiveEffects is empty on
					// SE/AE (it's the VR pattern), so branch by runtime rather than pick one for both.
					auto append = [&](RE::ActiveEffect* ae) {
						if (!ae)
							return;
						json e{
							{ "magnitude", ae->magnitude },
							{ "duration", ae->duration },
							{ "elapsed", ae->elapsedSeconds },
						};
						if (ae->spell)
							e["spell"] = IdentifyForm(ae->spell);
						if (auto* base = ae->GetBaseObject())
							e["effect"] = IdentifyForm(base);
						effects.push_back(std::move(e));
					};
					if (auto* mt = actor->AsMagicTarget()) {
						if (REL::Module::IsVR()) {
							mt->VisitActiveEffects([&](RE::ActiveEffect* ae) {
								append(ae);
								return RE::BSContainer::ForEachResult::kContinue;
							});
						} else if (auto* list = mt->GetActiveEffectList()) {
							for (auto* ae : *list)
								append(ae);
						}
					}
					return json{
						{ "target", IdentifyForm(actor) },
						{ "count", static_cast<int>(effects.size()) },
						{ "activeEffects", std::move(effects) },
					};
				});
			}

			// refs: consolidated form identification. One of three sources, one identify shape:
			//   'formId'      → that one form (a placed ref gets base + position)
			//   'selected'    → the console-selected / crosshair ref (set via prid/click)
			//   else enumerate the loaded references in the grid (on-screen or not), with optional
			//                   'formType' filter, 'radius' (from player), and 'limit' (default 100).
			// lights: every NiLight under a reference's 3D (default the player, both 3rd- and
			// 1st-person), or scope='scene' for every light the renderer is using, nearest first.
			if (kind == "nodes") {
				const std::string formId = a_args.value("formId", std::string{});
				const std::string filter = a_args.value("filter", std::string{});
				std::size_t       limit = 100;
				if (const auto it = a_args.find("limit"); it != a_args.end()) {
					if (!it->is_number_integer() || it->get<std::int64_t>() < 0 || it->get<std::int64_t>() > static_cast<std::int64_t>(kLightNodeBudget))
						throw ToolError(400, std::format("inspect nodes: 'limit' must be an integer 0..{}", kLightNodeBudget));
					limit = it->get<std::size_t>();
				}
				return MainThread::RunAndWait([=]() -> json {
					RE::TESObjectREFR* ref = nullptr;
					if (!formId.empty()) {
						RE::TESForm* f = LookupFormArg(formId);
						ref = f ? f->As<RE::TESObjectREFR>() : nullptr;
					} else {
						ref = RE::PlayerCharacter::GetSingleton();
					}
					if (!ref)
						throw ToolError(404, "inspect nodes: reference not found");
					auto* root = ref->Get3D();
					if (!root)
						throw ToolError(409, "inspect nodes: the reference has no loaded 3D");
					InspectLogic::TraversalBudget budget(kLightNodeBudget, kLightParentStepBudget, limit);
					json                          nodes = NodesUnder(root, filter, budget);
					return json{ { "ref", IdentifyRef(ref) }, { "returned", nodes.size() }, { "truncated", budget.Truncated() }, { "coverage", LightsCoverage(budget) }, { "nodes", std::move(nodes) } };
				});
			}

			// budget: the engine's [BudgetCaps] scene counters for one reference's 3D or the player's cell.
			if (kind == "budget") {
				const std::string scopeArg = a_args.value("scope", std::string{});
				const auto        scope = SceneBudgetLogic::ParseScope(scopeArg);
				if (!scope)
					throw ToolError(400, std::format("inspect budget: unknown scope '{}' (ref|cell)", scopeArg));
				const std::string sortArg = a_args.value("sort", std::string{});
				const auto        sort = SceneBudgetLogic::ParseSortSlot(sortArg);
				if (!sort)
					throw ToolError(400, std::format("inspect budget: unknown sort '{}' (a counted slot, e.g. triangles)", sortArg));
				const std::string formId = a_args.value("formId", std::string{});
				const bool        selected = a_args.value("selected", false);
				std::size_t       limit = 20;
				if (const auto it = a_args.find("limit"); it != a_args.end()) {
					if (!it->is_number_integer() || it->get<std::int64_t>() < 0 || it->get<std::int64_t>() > static_cast<std::int64_t>(kLightNodeBudget))
						throw ToolError(400, std::format("inspect budget: 'limit' must be an integer 0..{}", kLightNodeBudget));
					limit = it->get<std::size_t>();
				}
				return MainThread::RunAndWait([=]() -> json {
					const auto& slots = SceneBudgetLogic::MeasuredSlots();
					auto*       pc = RE::PlayerCharacter::GetSingleton();
					const auto  active = IndexActiveLights();
					const auto  isActiveLight = [&active](const RE::NiLight* a_light) { return active.contains(a_light); };
					if (*scope == SceneBudgetLogic::Scope::kCell) {
						auto* cell = pc ? pc->GetParentCell() : nullptr;
						if (!cell)
							throw ToolError(409, "inspect budget: the player is in no cell");
						const bool                              interior = cell->IsInteriorCell();
						const auto                              limits = SceneBudget::ReadLimits(interior);
						std::vector<SceneBudgetLogic::RefTotal> refs;
						std::vector<RE::TESObjectREFR*>         refPtrs;
						SceneBudgetLogic::Counts                total{};
						SceneBudget::Traversal                  traversal;
						cell->ForEachReference([&](RE::TESObjectREFR* r) {
							if (auto* root = r ? r->Get3D() : nullptr) {
								SceneBudgetLogic::RefTotal entry;
								entry.counts = SceneBudget::Walk(root, isActiveLight, traversal);
								entry.label = std::format("{:08X}", r->GetFormID());
								entry.index = refPtrs.size();
								SceneBudgetLogic::Add(total, entry.counts);
								refs.push_back(std::move(entry));
								refPtrs.push_back(r);
							}
							return RE::BSContainer::ForEachResult::kContinue;
						});
						SceneBudgetLogic::OrderByCost(refs, *sort);
						json top = json::array();
						for (const auto& e : refs) {
							if (top.size() >= limit)
								break;
							top.push_back(json{ { "ref", IdentifyRef(refPtrs[e.index]) }, { "counts", SceneBudgetLogic::ToJson(e.counts, slots) },
								{ "estimatedMs", SceneBudgetLogic::EstimatedMs(e.counts, limits) } });
						}
						return json{
							{ "scope", "cell" },
							{ "cell", IdentifyForm(cell) },
							{ "interior", interior },
							{ "budget", SceneBudgetLogic::Assess(total, slots, limits, SceneBudget::ReadMaxMs()) },
							{ "loadedRefs", refs.size() },
							{ "nodesVisited", traversal.visited },
							{ "complete", traversal.complete },
							{ "counts", SceneBudgetLogic::ToJson(total, slots) },
							{ "sort", SceneBudgetLogic::SlotName(*sort) },
							{ "returned", top.size() },
							{ "truncated", refs.size() > top.size() },
							{ "refs", std::move(top) },
						};
					}

					RE::TESObjectREFR* ref = nullptr;
					if (selected)
						ref = RE::Console::GetSelectedRef().get();
					else if (!formId.empty()) {
						RE::TESForm* f = LookupFormArg(formId);
						ref = f ? f->As<RE::TESObjectREFR>() : nullptr;
					} else
						ref = pc;
					if (!ref)
						throw ToolError(404, "inspect budget: reference not found");
					auto* root = ref->Get3D();
					if (!root)
						throw ToolError(409, "inspect budget: the reference has no loaded 3D");
					SceneBudget::Traversal traversal;
					const auto             own = SceneBudget::Walk(root, isActiveLight, traversal);
					json                   out{ { "scope", "ref" }, { "ref", IdentifyRef(ref) }, { "nodesVisited", traversal.visited }, { "complete", traversal.complete },
						{ "counts", SceneBudgetLogic::ToJson(own, slots) },
						{ "estimatedMs", SceneBudgetLogic::EstimatedMs(own, SceneBudget::ReadLimits(false)) } };
					return out;
				});
			}

			if (kind == "lights") {
				const std::string formId = a_args.value("formId", std::string{});
				const bool        selected = a_args.value("selected", false);
				const std::string scopeArg = a_args.value("scope", std::string{});
				const auto        scope = InspectLogic::ParseLightsScope(scopeArg);
				if (!scope)
					throw ToolError(400, std::format("inspect lights: unknown scope '{}' (ref|scene)", scopeArg));
				double radius = 0.0;
				if (const auto it = a_args.find("radius"); it != a_args.end()) {
					if (!it->is_number() || it->get<double>() < 0.0)
						throw ToolError(400, "inspect lights: 'radius' must be a number >= 0");
					radius = it->get<double>();
				}
				std::size_t limit = 100;
				if (const auto it = a_args.find("limit"); it != a_args.end()) {
					if (!it->is_number_integer() || it->get<std::int64_t>() < 0 || it->get<std::int64_t>() > static_cast<std::int64_t>(kLightNodeBudget))
						throw ToolError(400, std::format("inspect lights: 'limit' must be an integer 0..{}", kLightNodeBudget));
					limit = it->get<std::size_t>();
				}
				return MainThread::RunAndWait([=]() -> json {
					const auto active = IndexActiveLights();
					auto*      pc = RE::PlayerCharacter::GetSingleton();

					if (*scope == InspectLogic::LightsScope::kScene) {
						const bool havePosition = pc && pc->Get3D();
						if (radius > 0.0 && !havePosition)
							throw ToolError(409, "inspect lights: 'radius' needs the player's position, which is not available (no player 3D)");
						const RE::NiPoint3 origin = havePosition ? pc->GetPosition() : RE::NiPoint3{};

						// The scene list is already bounded by the renderer; the budget covers the
						// parent walks for paths and owners.
						InspectLogic::TraversalBudget         budget(kLightNodeBudget, kLightParentStepBudget, kLightNodeBudget);
						std::vector<const RE::NiLight*>       lights;
						std::vector<InspectLogic::SceneEntry> entries;
						for (const auto& entry : active) {
							const RE::NiLight*   light = entry.first;
							std::optional<float> distance;
							if (havePosition)
								distance = origin.GetDistance(light->world.translate);
							if (radius > 0.0 && *distance > radius)
								continue;
							const auto pos = light->world.translate;
							entries.push_back({ distance, light->name.c_str() ? light->name.c_str() : "", {}, pos.x, pos.y, pos.z, lights.size() });
							lights.push_back(light);
						}
						InspectLogic::OrderScene(entries);
						json out = json::array();
						for (const auto& e : entries) {
							if (out.size() >= limit)
								break;
							if (!budget.Emit())
								break;
							const RE::NiLight* light = lights[e.index];
							json               j = DescribeLight(light, nullptr, active, budget);
							j["distance"] = e.distance ? json(*e.distance) : json(nullptr);
							j["owner"] = IdentifyRef(OwnerOf(light, budget));
							out.push_back(std::move(j));
						}
						const bool limited = entries.size() > out.size();
						json       coverage = LightsCoverage(budget);
						coverage["truncated"] = coverage["truncated"].get<bool>() || limited;
						if (limited && !budget.Truncated())
							coverage["truncatedBy"].push_back("limit");
						return json{
							{ "scope", "scene" },
							{ "observation", kLightObservation },
							{ "playerPosition", havePosition },
							{ "count", entries.size() },
							{ "returned", out.size() },
							{ "truncated", coverage["truncated"] },
							{ "coverage", std::move(coverage) },
							{ "lights", std::move(out) },
						};
					}

					RE::TESObjectREFR* ref = nullptr;
					if (selected) {
						ref = RE::Console::GetSelectedRef().get();
					} else if (!formId.empty()) {
						RE::TESForm* f = LookupFormArg(formId);
						ref = f ? f->As<RE::TESObjectREFR>() : nullptr;
					} else {
						ref = pc;
					}
					if (!ref)
						throw ToolError(404, "inspect lights: reference not found");

					// One budget for the whole read. The visited set dedupes only the first- and third-person
					// graphs and their shared children; the hand search re-walks WEAPON/SHIELD and charges those
					// nodes again.
					InspectLogic::TraversalBudget             budget(kLightNodeBudget, kLightParentStepBudget, limit);
					std::unordered_set<const RE::NiAVObject*> visited;
					json                                      out{ { "scope", "ref" }, { "ref", IdentifyRef(ref) }, { "observation", kLightObservation }, { "sceneActiveLights", active.size() } };
					if (auto* actor = ref->As<RE::Actor>(); actor && actor == pc) {
						out["thirdPerson"] = LightsUnder(pc->Get3D(false), active, budget, visited);
						out["firstPerson"] = LightsUnder(pc->Get3D(true), active, budget, visited);
					} else {
						out["lights"] = LightsUnder(ref->Get3D(), active, budget, visited);
					}
					if (auto* actor = ref->As<RE::Actor>())
						out["hands"] = DescribeHands(actor, active, budget);
					out["coverage"] = LightsCoverage(budget);
					out["truncated"] = budget.Truncated();
					return out;
				});
			}

			if (kind == "refs") {
				const std::string formId = a_args.value("formId", std::string{});
				const bool        selected = a_args.value("selected", false);
				const std::string typeFilter = a_args.value("formType", std::string{});
				const std::string modelFilter = a_args.value("model", std::string{});
				const double      radius = a_args.value("radius", 0.0);
				const int         limit = InspectLimit(a_args, "refs");
				const bool        onScreen = a_args.value("onScreen", false);
				if (radius < 0.0)
					throw ToolError(400, "inspect refs: 'radius' must be >= 0 (0 scans the whole loaded grid)");
				return MainThread::RunAndWait([=]() -> json {
					const auto camera = onScreen ? std::optional(ViewAssets::WorldCamera()) : std::nullopt;
					const auto identify = [&](RE::TESObjectREFR* r) {
						json j = IdentifyRef(r);
						if (camera && r)
							j["screen"] = ScreenOf(r, *camera);
						return j;
					};

					if (!formId.empty()) {
						RE::TESForm* f = LookupFormArg(formId);
						json         one = (f && f->As<RE::TESObjectREFR>()) ? identify(f->As<RE::TESObjectREFR>()) : IdentifyForm(f);
						return json{ { "count", f ? 1 : 0 }, { "refs", f ? json::array({ one }) : json::array() } };
					}

					if (selected) {
						auto sel = RE::Console::GetSelectedRef();
						return json{
							{ "source", "selected" },
							{ "count", sel ? 1 : 0 },
							{ "refs", sel ? json::array({ identify(sel.get()) }) : json::array() },
						};
					}

					auto* tes = RE::TES::GetSingleton();
					if (!tes)
						throw ToolError(503, "TES unavailable (no loaded world?)");
					// Friendly type names ('Actor', 'weapon') map onto the engine's 4-char codes;
					// raw codes/prefixes still substring-match. Shared with 'inventory'.
					std::string needle = FormTypeNeedle(typeFilter);
					json        refs = json::array();
					int         total = 0;
					auto        cb = [&](RE::TESObjectREFR* r) {
						if (r && r->GetFormID() != 0) {
							if (!needle.empty()) {
								const std::string t = ToLower(RE::FormTypeToString(r->GetFormType()));
								const std::string bt = r->GetBaseObject() ? ToLower(RE::FormTypeToString(r->GetBaseObject()->GetFormType())) : std::string{};
								if (t.find(needle) == std::string::npos && bt.find(needle) == std::string::npos)
									return RE::BSContainer::ForEachResult::kContinue;
							}
							if (!modelFilter.empty()) {
								auto*       model = r->GetBaseObject() ? r->GetBaseObject()->As<RE::TESModel>() : nullptr;
								const char* path = model ? model->GetModel() : nullptr;
								if (!path || !ContainsNoCase(path, modelFilter))
									return RE::BSContainer::ForEachResult::kContinue;
							}
							json screen = camera ? ScreenOf(r, *camera) : json{};
							if (camera && !(screen.is_object() && screen["inFrame"].get<bool>()))
								return RE::BSContainer::ForEachResult::kContinue;
							++total;
							if (static_cast<int>(refs.size()) < limit) {
								refs.push_back(IdentifyRef(r));
								if (camera)
									refs.back()["screen"] = std::move(screen);
							}
						}
						return RE::BSContainer::ForEachResult::kContinue;
					};
					auto* pc = RE::PlayerCharacter::GetSingleton();
					if (radius > 0.0 && pc)
						tes->ForEachReferenceInRange(pc, static_cast<float>(radius), cb);
					else
						tes->ForEachReference(cb);
					return json{
						{ "count", total },
						{ "returned", static_cast<int>(refs.size()) },
						{ "truncated", total > static_cast<int>(refs.size()) },
						{ "refs", std::move(refs) },
					};
				});
			}

			if (kind == "ray")
				return RayCast::Handle(a_args);
			if (kind == "assets")
				return ViewAssets::Handle(a_args);

			// 'registrants': who has requested the C-ABI interface, and what they registered
			// through it — the human/agent-facing view of the ledger HostApi keeps. `capabilities`
			// is the same ToolExtensions::Keys() data the capture-provider gate reads, surfaced
			// here so a person can see why a gate failed without reading source. Consumers and
			// registrations are NOT joined by plugin name — the C-ABI interface has no per-call
			// caller identity, so guessing which consumer owns which registration would be a
			// confident lie; both lists are returned side by side instead.
			if (kind == "registrants") {
				json consumers = json::array();
				for (const auto& c : HostApi::Consumers())
					consumers.push_back(json{ { "name", c.name }, { "atEpoch", c.atEpoch }, { "atFrame", c.atFrame } });

				json registrations = json::array();
				for (const auto& r : HostApi::Registrations())
					registrations.push_back(json{
						{ "kind", r.kind }, { "name", r.name },
						{ "atEpoch", r.atEpoch }, { "atFrame", r.atFrame }, { "replaced", r.replaced } });

				json capabilities = json::object();
				for (const char* base : { "capture", "inspect", "menu" }) {
					json keys = json::array();
					for (const auto& k : ToolExtensions::Keys(base))
						keys.push_back(k);
					capabilities[base] = std::move(keys);
				}

				return json{
					{ "consumers", std::move(consumers) },
					{ "registrations", std::move(registrations) },
					{ "capabilities", std::move(capabilities) },
				};
			}

			// 'screenshots': list image files sitting in the vanilla screenshot directories,
			// independent of the `capture` tool — lets a human/agent confirm where THIS install
			// actually writes before relying on the capture tool's native fallback.
			if (kind == "screenshots")
				return Capture::ListScreenshots(a_args);

			if (kind == "draws") {
				if (auto provider = ToolExtensions::Find("inspect", "draws"))
					return DrawStatsLogic::WithSource(provider->handler(a_args, a_ctx), DrawStatsLogic::ProviderSource(provider->descriptor));
				const bool doReset = BooleanArgument(a_args, "reset", false);
				return MainThread::RunAndWait([doReset]() { return DrawStatsLogic::WithSource(DrawStats::Read(doReset), DrawStatsLogic::kOwnSource); });
			}

			// 'extensions' lists consumer-registered inspect kinds (C-ABI RegisterToolExtension).
			if (kind == "extensions") {
				json out = json::array();
				for (const auto& k : ToolExtensions::Keys("inspect")) {
					json e{ { "kind", k } };
					if (auto entry = ToolExtensions::Find("inspect", k))
						e["descriptor"] = entry->descriptor;
					out.push_back(std::move(e));
				}
				return json{ { "extensions", std::move(out) } };
			}

			// A consumer-registered inspect kind — route to its handler (receives the full args).
			if (auto entry = ToolExtensions::Find("inspect", kind))
				return entry->handler(a_ctx.rawArgs ? *a_ctx.rawArgs : a_args, a_ctx);

			throw ToolError(400, std::format("unknown kind '{}' (state|vm|scene|mods|player|inventory|quests|effects|refs|ray|assets|lights|nodes|budget|draws|registrants|screenshots|extensions, or a registered kind — see inspect kind=extensions)", kind));
		}

		// camera: read or set the player camera point of view, so a recording can capture the
		// POV (first/third/vanity) and a replay restore it — what's rendered differs by POV.
		// action='get' returns the live POV synchronously; 'setPov' queues the switch onto the
		// main thread (PlayerCamera state changes must run there). Uses CommonLib's runtime-
		// correct helpers, not the raw CameraState enum (which shifts between SE and VR).
		json CameraHandler(const json& a_args, const ToolContext&)
		{
			const std::string action = a_args.value("action", std::string("get"));

			if (action == "get") {
				return MainThread::RunAndWait([]() -> json {
					auto* cam = RE::PlayerCamera::GetSingleton();
					if (!cam)
						return json{ { "pov", nullptr } };
					std::string pov = "other";
					if (cam->IsInFirstPerson())
						pov = "first";
					else if (cam->IsInThirdPerson())
						pov = "third";
					else if (cam->currentState && cam->currentState->id == RE::CameraState::kAutoVanity)
						pov = "vanity";  // kAutoVanity=1 is identical in SE/VR layouts
					json out{ { "pov", pov }, { "freeCam", cam->IsInFreeCameraMode() },
						{ "freeCamOwned", FreeCamera::IsOwned() },
						{ "stateId", cam->currentState ? json(static_cast<std::uint32_t>(cam->currentState->id)) : json(nullptr) },
						{ "freeCamBackend", REL::Module::IsVR() ? "vr-state" : "engine" } };
					if (cam->IsInThirdPerson() && !REL::Module::IsVR()) {  // VR's ThirdPersonState layout is not mapped
						if (auto* tps = static_cast<RE::ThirdPersonState*>(cam->currentState.get())) {
							out["thirdPersonState"] = json{
								{ "targetYaw", tps->targetYaw },
								{ "currentYaw", tps->currentYaw },
								{ "targetZoomOffset", tps->targetZoomOffset },
								{ "currentZoomOffset", tps->currentZoomOffset },
								{ "posOffsetExpected", json::array({ tps->posOffsetExpected.x, tps->posOffsetExpected.y, tps->posOffsetExpected.z }) },
								{ "posOffsetActual", json::array({ tps->posOffsetActual.x, tps->posOffsetActual.y, tps->posOffsetActual.z }) },
								{ "freeRotation", json::array({ tps->freeRotation.x, tps->freeRotation.y }) },
								{ "freeRotationEnabled", tps->freeRotationEnabled },
							};
						}
					}
					out["orbit"] = OrbitJson();
					out["worldFov"] = cam->GetRuntimeData2().worldFOV;
					if (const auto* ui = RE::UI::GetSingleton())
						out["showMenus"] = ui->IsShowingMenus();
					if (cam->cameraRoot) {
						const auto& t = cam->cameraRoot->world.translate;
						out["camX"] = t.x;
						out["camY"] = t.y;
						out["camZ"] = t.z;
						if (RE::NiPoint3 e; cam->cameraRoot->world.rotate.ToEulerAnglesXYZ(e)) {
							out["camPitch"] = e.x;
							out["camYaw"] = e.z;
							out["camAngles"] = "worldEuler";
						}
					}
					if (const auto native = FreeCamera::OwnedAngles()) {
						out["camPitch"] = native->pitch;
						out["camYaw"] = native->yaw;
						out["camAngles"] = "freeCameraState";
					}
					return out;
				});
			}
			// Both runtimes complete on the main thread and read back the same tick (see
			// FreeCamera::SetEnabled/Drive) rather than queuing a fire-and-forget toggle.
			if (action == "freecam") {
				const bool on = a_args.value("on", true);
				const auto session = FreeCamera::CurrentSession();
				return MainThread::RunAndWait([on, session]() {
					const bool orbitEnded = on && CameraOrbit::State().On();
					FreeCamera::SetEnabled(on, session);
					return json{ { "queued", false }, { "action", "freecam" }, { "on", on }, { "freeCam", on }, { "orbitEnded", orbitEnded } };
				});
			}

			// drive: set the free camera's world transform — the exact-viewpoint replay primitive.
			// Must already be in free cam (see freecam). rotation pitch/yaw use the free-cam
			// convention; the recording captures world Euler angles which the recipe maps here.
			if (action == "drive") {
				const float x = a_args.value("x", 0.0f), y = a_args.value("y", 0.0f), z = a_args.value("z", 0.0f);
				const float pitch = a_args.value("pitch", 0.0f), yaw = a_args.value("yaw", 0.0f);
				if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(pitch) || !std::isfinite(yaw))
					throw ToolError(400, "camera drive requires finite coordinates and angles");
				const auto session = FreeCamera::CurrentSession();
				return MainThread::RunAndWait([x, y, z, pitch, yaw, session]() {
					FreeCamera::Drive(x, y, z, pitch, yaw, session);
					return json{ { "queued", false }, { "action", "drive" } };
				});
			}

			if (action == "frame") {
				const std::string target = a_args.value("formId", std::string{});
				if (target.empty())
					throw ToolError(400, "camera frame requires 'formId' (FormID, EditorID or bare hex FormID of a placed reference)");
				const std::string sideName = a_args.value("side", std::string("front"));
				const auto        side = CameraFrame::ParseSide(sideName);
				if (!side)
					throw ToolError(400, "camera frame 'side' must be front | back | left | right | top | bottom");
				auto number = [&](const char* a_key) -> std::optional<double> {
					if (!a_args.contains(a_key))
						return std::nullopt;
					if (!a_args[a_key].is_number() || !std::isfinite(a_args[a_key].get<double>()))
						throw ToolError(400, std::format("camera frame '{}' must be a finite number", a_key));
					return a_args[a_key].get<double>();
				};
				CameraFrame::Options opts;
				opts.side = *side;
				if (const auto v = number("aroundDeg"))
					opts.aroundRad = *v * CameraFrame::kDegToRad;
				if (const auto v = number("distance"))
					opts.distance = *v;
				if (const auto v = number("distanceScale"))
					opts.distanceScale = *v;
				if (const auto v = number("eyeHeight"))
					opts.eyeFraction = *v;
				if (const auto v = number("pitchDeg"))
					opts.pitchRad = *v * CameraFrame::kDegToRad;
				if (const auto problem = CameraFrame::Validate(opts))
					throw ToolError(400, std::format("camera frame {}", *problem));
				const auto session = FreeCamera::CurrentSession();
				return MainThread::RunAndWait([target, sideName, opts, session]() -> json {
					auto* form = LookupFormArg(target);
					auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
					if (!ref)
						throw ToolError(404, std::format("camera frame: '{}' is not a placed reference", target));
					const auto          position = ref->GetPosition();
					const auto          boundMin = ref->GetBoundMin();
					const auto          boundMax = ref->GetBoundMax();
					CameraFrame::Target place;
					place.x = position.x;
					place.y = position.y;
					place.z = position.z;
					place.heading = ref->GetAngle().z;
					place.boundMinZ = boundMin.z;
					place.boundMaxZ = boundMax.z;
					const CameraFrame::Pose pose = CameraFrame::Frame(place, opts);
					FreeCamera::Drive(static_cast<float>(pose.x), static_cast<float>(pose.y), static_cast<float>(pose.z),
						static_cast<float>(pose.pitch), static_cast<float>(pose.yaw), session);
					return json{
						{ "queued", false },
						{ "action", "frame" },
						{ "side", sideName },
						{ "target", IdentifyForm(ref) },
						{ "pose", json{ { "x", pose.x }, { "y", pose.y }, { "z", pose.z }, { "pitch", pose.pitch }, { "yaw", pose.yaw } } },
					};
				});
			}

			// orbit: hold the gameplay third-person camera round the player. yawDeg 0 is behind, 180 in front; pitchDeg tilts
			// (positive looks down; omitted leaves the tilt); zoom is the game's zoom offset in [-1, 1] (omitted keeps it);
			// right / up offset the camera (omitted keeps the game's own). No free camera is involved, so gameplay input still
			// reaches the player. on=false hands the camera back.
			if (action == "orbit") {
				if (a_args.contains("on") && !a_args["on"].is_boolean())
					throw ToolError(400, "camera orbit 'on' must be a boolean");
				const bool on = a_args.value("on", true);
				if (!on) {
					return MainThread::RunAndWait([]() -> json {
						const bool wasOn = CameraOrbit::End(CameraOrbit::EndReason::kRequested);
						return json{ { "action", "orbit" }, { "on", false }, { "wasOn", wasOn }, { "orbit", OrbitJson() } };
					});
				}
				for (const char* key : { "yawDeg", "pitchDeg", "zoom", "right", "up" })
					if (a_args.contains(key) && !a_args[key].is_number())
						throw ToolError(400, std::format("camera orbit '{}' must be a number", key));
				const float yaw = a_args.value("yawDeg", 180.0f);
				const float pitch = a_args.value("pitchDeg", 0.0f);
				const float zoom = a_args.value("zoom", 0.0f);
				const float right = a_args.value("right", 0.0f), up = a_args.value("up", 0.0f);
				if (!std::isfinite(yaw) || !std::isfinite(pitch) || !std::isfinite(zoom) || !std::isfinite(right) || !std::isfinite(up))
					throw ToolError(400, "camera orbit requires finite yawDeg / pitchDeg / zoom / right / up");
				if (zoom < -1.0f || zoom > 1.0f)
					throw ToolError(400, "camera orbit 'zoom' must be within [-1, 1]");
				if (pitch < -89.0f || pitch > 89.0f)
					throw ToolError(400, "camera orbit 'pitchDeg' must be within [-89, 89]");
				constexpr float      kDeg = 3.14159265f / 180.0f;
				CameraOrbit::Request request;
				request.yawRad = yaw * kDeg;
				if (a_args.contains("pitchDeg"))
					request.pitchRad = pitch * kDeg;
				if (a_args.contains("zoom"))
					request.zoom = zoom;
				if (a_args.contains("right") || a_args.contains("up"))
					request.offset = CameraOrbit::Vec3{ right, 0.0f, up };
				const auto session = CameraOrbit::CurrentSession();
				return MainThread::RunAndWait([request, session]() -> json {
					auto* cam = RE::PlayerCamera::GetSingleton();
					if (!cam)
						throw ToolError(500, "PlayerCamera unavailable");
					switch (CameraOrbit::Enable(request, session)) {
					case CameraOrbit::Admission::kStaleSession:
						throw ToolError(409, "camera orbit was requested before a load or new game; request it again");
					case CameraOrbit::Admission::kLoading:
						throw ToolError(409, "camera orbit is unavailable while the game is loading");
					case CameraOrbit::Admission::kFreeCamera:
						throw ToolError(409, "camera orbit holds the third-person camera; leave the free camera first");
					case CameraOrbit::Admission::kUnsupportedRuntime:
						throw ToolError(501, "camera orbit is not available on VR yet");
					default:
						break;
					}
					if (!cam->IsInThirdPerson())
						cam->ForceThirdPerson();
					return json{ { "action", "orbit" }, { "on", true }, { "thirdPerson", cam->IsInThirdPerson() }, { "orbit", OrbitJson() } };
				});
			}

			if (action != "setPov")
				throw ToolError(400, std::format("unknown action '{}' (get|setPov|freecam|drive|orbit)", action));

			const std::string pov = a_args.value("pov", std::string{});
			if (pov != "first" && pov != "third" && pov != "vanity")
				throw ToolError(400, std::format("invalid pov '{}' (first|third|vanity)", pov));
			// Apply and read back on the SAME main-thread tick (not fire-and-forget), so the
			// result reflects reality, not a queue promise Skyrim's idle-vanity timer may revert.
			return MainThread::RunAndWait([pov]() -> json {
				auto* cam = RE::PlayerCamera::GetSingleton();
				if (!cam)
					throw ToolError(500, "PlayerCamera unavailable");
				const bool orbitEnded = CameraOrbit::End(CameraOrbit::EndReason::kPov);
				if (pov == "first")
					cam->ForceFirstPerson();
				else if (pov == "third")
					cam->ForceThirdPerson();
				else  // vanity has no Force* helper; push the state by its (runtime-mapped) enum
					cam->PushCameraState(RE::CameraState::kAutoVanity);
				std::string applied = "other";
				if (cam->IsInFirstPerson())
					applied = "first";
				else if (cam->IsInThirdPerson())
					applied = "third";
				else if (cam->currentState && cam->currentState->id == RE::CameraState::kAutoVanity)
					applied = "vanity";
				return json{ { "action", "setPov" }, { "requestedPov", pov }, { "pov", applied }, { "orbitEnded", orbitEnded } };
			});
		}

		// ---- scenario: server-side timed replay of a step list -------------------
		// Runs on the listener thread, so it may sleep/poll directly and marshal each
		// action to the main thread. Steps are one of: { "tool", "args" } (dispatch a
		// registered tool — so any tool, incl. consumer-registered ones, is replayable),
		// { "pose": [x,y,z,yawDeg,pitchDeg], "wait": ms } (a compact trajectory sample —
		// expands to player.setpos/setangle; recordings use it to avoid five console steps
		// per frame), { "wait": ms } (fixed pacing), { "waitFor": ... } (block on a Skyrim
		// EVENT), or { "waitUntil": cond } (poll live state). Prefer waitFor over wait: it keys
		// off the real signal (e.g. a load is done when lifecycle:postLoadGame fires).

		using namespace std::chrono;

		bool IsLifecycleName(const std::string& a_s)
		{
			return a_s == "dataLoaded" || a_s == "newGame" || a_s == "preLoadGame" ||
			       a_s == "postLoadGame" || a_s == "saveGame" || a_s == "deleteGame";
		}

		// Every key/value in `a_match` present and equal in `a_payload` (subset match).
		bool PayloadMatches(const json& a_payload, const json& a_match)
		{
			if (!a_match.is_object())
				return true;
			for (const auto& [k, v] : a_match.items()) {
				if (!a_payload.contains(k) || a_payload[k] != v)
					return false;
			}
			return true;
		}

		struct WaitForSpec
		{
			std::string topic;
			json        match;
		};

		// Normalize a step's "waitFor" into {topic, match}. String shorthands: a
		// lifecycle event name → {lifecycle,{event}}; "menuOpened"/"menuClosed" (with the
		// step's "name") → {menu,{name,opening}}. An object is {topic, match} verbatim.
		WaitForSpec ParseWaitFor(const json& a_step)
		{
			const json& wf = a_step["waitFor"];
			WaitForSpec spec;
			if (wf.is_string()) {
				const std::string s = wf.get<std::string>();
				if (IsLifecycleName(s)) {
					spec.topic = "lifecycle";
					spec.match = json{ { "event", s } };
				} else if (s == "menuOpened" || s == "menuClosed") {
					spec.topic = "menu";
					spec.match = json{ { "name", a_step.value("name", std::string{}) }, { "opening", s == "menuOpened" } };
				} else {
					throw ToolError(400, std::format("unknown waitFor shorthand '{}'", s));
				}
			} else if (wf.is_object()) {
				spec.topic = wf.value("topic", std::string{});
				spec.match = wf.value("match", json::object());
				if (spec.topic.empty())
					throw ToolError(400, "waitFor object requires a 'topic'");
			} else {
				throw ToolError(400, "waitFor must be a string shorthand or {topic, match}");
			}
			return spec;
		}

		std::string JoinNames(const std::vector<std::string>& a_names)
		{
			std::string out;
			for (size_t i = 0; i < a_names.size(); ++i)
				out += (i ? ", " : "") + a_names[i];
			return out;
		}

		// Summarizes a scenario transcript's `capture` steps into a flat, per-checkpoint rollup
		// — {id, ok, path, inconclusive, inconclusiveReason?, ssim?, threshold?, passed?} — so a
		// caller doesn't have to filter the full step transcript (which can run into the hundreds
		// for a multi-checkpoint recording; a live test with 3 checkpoints produced 467 steps) to
		// answer "did my checkpoints pass." Every field devbench already computed per capture; this
		// just collects them where a caller — an LLM in particular — can find them in one place
		// without re-deriving anything.
		json SummarizeCheckpoints(const json& a_scenarioResult)
		{
			json out = json::array();
			for (const auto& r : a_scenarioResult.value("results", json::array())) {
				if (r.value("kind", std::string{}) != "tool" || r.value("tool", std::string{}) != "capture")
					continue;
				if (!r.value("ok", false) || !r.contains("result"))
					continue;
				const json& cap = r["result"];
				if (!cap.contains("checkpointId"))
					continue;
				json entry{
					{ "id", cap.value("checkpointId", std::string{}) },
					{ "ok", cap.value("ok", false) },
					{ "path", cap.value("path", std::string{}) },
					{ "inconclusive", cap.value("inconclusive", false) },
				};
				if (cap.contains("inconclusiveReason"))
					entry["inconclusiveReason"] = cap["inconclusiveReason"];
				if (cap.contains("ssim")) {
					entry["ssim"] = cap["ssim"];
					entry["threshold"] = cap["threshold"];
					entry["passed"] = cap["passed"];
				}
				out.push_back(std::move(entry));
			}
			return out;
		}

		// Open menus that would make a replay meaningless — they pause the sim, are modal, or grab the
		// cursor into menu-mode (inventory/dialogue/lockpick/messagebox). Always-open menus (HUD/cursor)
		// and the console (SKSE task exec still runs) never block. Reads live UI flags on the main thread.
		std::vector<std::string> BlockingMenus(milliseconds a_stallLimit = milliseconds(1000))
		{
			try {
				const json names = MainThread::RunAndWait([]() -> json {
					json out = json::array();
					if (auto* ui = RE::UI::GetSingleton())
						for (const auto& name : GetOpenMenus()) {
							if (name == RE::Console::MENU_NAME)
								continue;
							const auto menu = ui->GetMenu(name);
							auto*      m = menu.get();
							if (!m || m->AlwaysOpen())
								continue;
							if (m->PausesGame() || m->Modal() || m->UsesCursor() || m->FreezeFramePause())
								out.push_back(name);
						}
					return out;
				},
					a_stallLimit);
				return names.get<std::vector<std::string>>();
			} catch (const ToolError&) {
				// A pausing menu froze the frame counter → RunAndWait 504; that IS blocked. Name it from
				// the tracked set instead (no marshal); "<paused>" if only benign names remain.
				std::vector<std::string> out;
				for (const auto& n : GetOpenMenus())
					if (n != "HUD Menu" && n != "Cursor Menu" && n != RE::Console::MENU_NAME)
						out.push_back(n);
				if (out.empty())
					out.emplace_back("<paused>");
				return out;
			}
		}

		// Answer an active MessageBoxMenu whose body contains a_matchBody with its NON-cancel option
		// (never a blind SelectOption(0)). Returns true if it answered one; no-op otherwise.
		bool AcceptModalIfMatch(const std::string& a_matchBody)
		{
			try {
				return MainThread::RunAndWait([&a_matchBody]() -> json {
					auto* data = RE::MessageBoxMenu::GetCurrentMessageBoxData();
					if (!data || !data->bodyText.c_str() || !ContainsNoCase(FromGame(data->bodyText.c_str()), a_matchBody))
						return false;
					RE::MessageBoxMenu::SelectOption((data->cancelButtonIndex == 0 && data->buttonText.size() > 1) ? 1 : 0);
					return true;
				},
					milliseconds(1000))
				    .get<bool>();
			} catch (const ToolError&) {
				return false;
			}
		}

		// Cancel the active MessageBoxMenu via its cancel option — the safe way to clear a blocking modal.
		void CancelActiveModal()
		{
			try {
				MainThread::RunAndWait([]() -> json {
					if (auto* data = RE::MessageBoxMenu::GetCurrentMessageBoxData())
						RE::MessageBoxMenu::SelectOption(data->cancelButtonIndex);
					return true;
				},
					milliseconds(1000));
			} catch (const ToolError&) {
			}
		}

		constexpr int  kModalCloseChecks = 20;
		constexpr auto kModalCloseInterval = milliseconds(50);

		// Cancels an open modal, never affirms it. The modal closes on a later frame, so this polls
		// instead of re-checking once.
		std::vector<std::string> BlockingMenusAfterClosingModals(bool a_closeModals)
		{
			auto blocking = BlockingMenus();
			if (blocking.empty() || !a_closeModals)
				return blocking;
			const bool allModal = std::all_of(blocking.begin(), blocking.end(),
				[](const std::string& n) { return n == RE::MessageBoxMenu::MENU_NAME; });
			if (!allModal)
				return blocking;
			CancelActiveModal();
			for (int i = 0; i < kModalCloseChecks; ++i) {
				blocking = BlockingMenus();
				if (blocking.empty())
					break;
				std::this_thread::sleep_for(kModalCloseInterval);
			}
			return blocking;
		}

		// Live-state conditions for waitUntil. playerLoaded marshals to the main thread;
		// a mid-load stall (RunAndWait 504) just means "not yet" → keep polling. Menu
		// conditions read the thread-safe tracked set (no marshal).
		bool CheckState(const std::string& a_cond, milliseconds a_stallLimit = milliseconds(2000))
		{
			if (a_cond == "playerLoaded") {
				try {
					const json r = MainThread::RunAndWait([]() -> json {
						auto* pc = RE::PlayerCharacter::GetSingleton();
						return pc && pc->Get3D() != nullptr;
					},
						a_stallLimit);
					return r.get<bool>();
				} catch (const ToolError&) {
					return false;  // main thread stalled mid-load — condition not met yet
				}
			}
			if (a_cond == "noModal") {
				for (const auto& m : GetOpenMenus())
					if (m == RE::MessageBoxMenu::MENU_NAME)
						return false;
				return true;
			}
			if (a_cond == "weaponDrawn" || a_cond == "handsReady" || a_cond == "castingArtLeft" || a_cond == "castingArtRight") {
				try {
					const json r = MainThread::RunAndWait([a_cond]() -> json {
						auto* pc = RE::PlayerCharacter::GetSingleton();
						if (!pc || !pc->Get3D())
							return false;
						const auto snap = SnapshotHands(pc, nullptr, nullptr);
						if (a_cond == "weaponDrawn")
							return snap.observation.settledDrawn;
						if (a_cond == "handsReady")
							return InspectLogic::HandsReady(snap.observation);
						const auto& hand = a_cond == "castingArtLeft" ? snap.observation.left : snap.observation.right;
						return hand.casterPresent && hand.artAttached;
					},
						a_stallLimit);
					return r.get<bool>();
				} catch (const ToolError&) {
					return false;
				}
			}
			if (a_cond == "noMenu")
				return GetOpenMenus().empty();
			if (a_cond == "noBlockingMenu")
				return BlockingMenus(std::min(a_stallLimit, milliseconds(1000))).empty();
			throw ToolError(400, std::format("unknown waitUntil condition '{}' (playerLoaded|noModal|noMenu|noBlockingMenu|weaponDrawn|handsReady|castingArtLeft|castingArtRight)", a_cond));
		}

		constexpr long long kMaxRealWaitMs = 25000;  // under the bridge's 30 s request timeout
		constexpr long long kDefaultUntilTimeoutMs = 10000;
		constexpr long long kStallLimitMs = 2000;
		constexpr auto      kUntilPollInterval = milliseconds(100);

		json RealTimeWait(const json& a_args)
		{
			const auto start = steady_clock::now();
			const auto elapsedMs = [&] { return duration_cast<milliseconds>(steady_clock::now() - start).count(); };

			if (a_args.contains("ms")) {
				const json& ms = a_args["ms"];
				if (!ms.is_number_integer() || ms.get<long long>() < 0 || ms.get<long long>() > kMaxRealWaitMs)
					throw ToolError(400, std::format("'ms' must be an integer 0..{}", kMaxRealWaitMs));
				std::this_thread::sleep_for(milliseconds(ms.get<long long>()));
				return json{ { "completed", true }, { "waitedMs", elapsedMs() } };
			}

			const std::string until = a_args.value("until", std::string{});
			long long         timeoutMs = kDefaultUntilTimeoutMs;
			if (a_args.contains("timeoutMs")) {
				const json& t = a_args["timeoutMs"];
				if (!t.is_number_integer() || t.get<long long>() < 0 || t.get<long long>() > kMaxRealWaitMs)
					throw ToolError(400, std::format("'timeoutMs' must be an integer 0..{}", kMaxRealWaitMs));
				timeoutMs = t.get<long long>();
			}
			const auto remainingMs = [&] { return std::max(timeoutMs - elapsedMs(), 1LL); };
			while (!CheckState(until, milliseconds(std::min(kStallLimitMs, remainingMs())))) {
				if (elapsedMs() >= timeoutMs)
					return json{ { "completed", false }, { "reason", "timeout" }, { "until", until }, { "waitedMs", elapsedMs() } };
				std::this_thread::sleep_for(std::min(kUntilPollInterval, milliseconds(remainingMs())));
			}
			return json{ { "completed", true }, { "until", until }, { "waitedMs", elapsedMs() } };
		}

		// Caller must already know a_args["runId"] is present. A bare get<uint64_t>() on a
		// negative or non-numeric value throws json::type_error deep inside a handler — this
		// gives a clean 400 naming the actual bad value instead.
		uint64_t ParseRunId(const json& a_args)
		{
			const json& v = a_args["runId"];
			if (!v.is_number_unsigned() && !(v.is_number_integer() && v.get<int64_t>() >= 0))
				throw ToolError(400, std::format("invalid runId '{}' (must be a non-negative integer)", v.dump()));
			return v.get<uint64_t>();
		}

		std::atomic<uint64_t> g_activeReplayRunId{ 0 };

		// Returns 0 on success, else the runId of the replay already in flight.
		uint64_t ClaimActiveReplay(uint64_t a_runId)
		{
			uint64_t active = 0;
			return g_activeReplayRunId.compare_exchange_strong(active, a_runId) ? 0 : active;
		}

		void ReleaseActiveReplay(uint64_t a_runId)
		{
			g_activeReplayRunId.compare_exchange_strong(a_runId, 0);
		}

		struct ActiveReplayClaim
		{
			uint64_t id;
			bool     armed = true;
			~ActiveReplayClaim()
			{
				if (armed)
					ReleaseActiveReplay(id);
			}
		};

		// Tracks in-flight/completed async runs — record{action:"replay"} (async by default) and
		// scenario{action:"run", async:true} share this registry and its runId space, so a runId
		// from either polls correctly via either tool's action="status". Entries are pruned once
		// the retention cap is hit so a caller that never polls a finished run doesn't leak state.
		class RunRegistry
		{
		public:
			static RunRegistry& Get()
			{
				static RunRegistry inst;
				return inst;
			}

			uint64_t NextId() { return ++m_seq; }

			void Start(uint64_t a_runId)
			{
				std::lock_guard lock(m_mtx);
				m_runs.emplace(a_runId, State{});
				Prune();
			}

			// `st.ok` reflects the result's own "ok" field when present (a scenario/replay run
			// that completed without throwing but failed an assertion has result.ok=false — that
			// must not be reported as a top-level ok:true) rather than just "didn't throw".
			void Finish(uint64_t a_runId, json a_result)
			{
				std::lock_guard lock(m_mtx);
				State&          st = m_runs[a_runId];
				st.done = true;
				st.ok = a_result.is_object() ? a_result.value("ok", true) : true;
				st.result = std::move(a_result);
				st.hasResult = true;
			}

			void Fail(uint64_t a_runId, std::string a_error)
			{
				std::lock_guard lock(m_mtx);
				State&          st = m_runs[a_runId];
				st.done = true;
				st.ok = false;
				st.error = std::move(a_error);
			}

			// hasResult (Finish, even with ok:false — a failed assertion, not a thrown exception)
			// vs error-only (Fail — the run itself threw) are distinct outcomes; conflating them
			// on `ok` alone would discard the actual transcript for a failed-but-completed run.
			std::optional<json> Status(uint64_t a_runId)
			{
				std::lock_guard lock(m_mtx);
				const auto      it = m_runs.find(a_runId);
				if (it == m_runs.end())
					return std::nullopt;
				const State& st = it->second;
				if (!st.done)
					return json{ { "runId", a_runId }, { "done", false } };
				json out{ { "runId", a_runId }, { "done", true }, { "ok", st.ok } };
				out[st.hasResult ? "result" : "error"] = st.hasResult ? st.result : json(st.error);
				return out;
			}

			/// Every retained run, oldest first, without transcripts.
			json List()
			{
				std::lock_guard lock(m_mtx);
				json            out = json::array();
				for (const auto& [id, st] : m_runs) {
					json entry{ { "runId", id }, { "done", st.done } };
					if (st.done)
						entry["ok"] = st.ok;
					out.push_back(std::move(entry));
				}
				return out;
			}

		private:
			struct State
			{
				bool        done = false;
				bool        ok = false;
				bool        hasResult = false;
				json        result;
				std::string error;
			};

			// runId is a monotonic counter, so the smallest key is the oldest run. Never erase an
			// in-flight (!done) one — Finish/Fail would recreate it via operator[], and a poll in
			// between would 404 on a run that's actually still executing.
			void Prune()
			{
				constexpr size_t kRetention = 128;  // shared by two tools now; headroom over the old 64
				for (auto it = m_runs.begin(); m_runs.size() > kRetention && it != m_runs.end();)
					it = it->second.done ? m_runs.erase(it) : std::next(it);
			}

			std::atomic<uint64_t>     m_seq{ 0 };
			std::mutex                m_mtx;
			std::map<uint64_t, State> m_runs;
		};

		/// Which steps of a scenario run hold the recorder's replay mark.
		enum class ReplayMarking
		{
			TrajectorySpan,  // the run's pose / player.setpos span only (ScenarioPolicy::TrajectorySpan)
			WholeRun,        // record.replay: its injected input and VR stream must not be re-captured either
		};

		struct ScenarioRunOptions
		{
			ReplayMarking                    replayMarking = ReplayMarking::TrajectorySpan;
			std::function<void(std::size_t)> beforeStep;  // called with each step's index right before it runs
		};

		/// Execute a scenario step list and return its complete transcript.
		json ScenarioHandler(const json& a_args, const ToolContext& a_ctx,
			const ToolRegistry& a_registry, EventBus& a_events, const ScenarioRunOptions& a_options = {})
		{
			if (!a_args.contains("steps") || !a_args["steps"].is_array())
				throw ToolError(400, "scenario requires a 'steps' array");
			const json& steps = a_args["steps"];

			int repeat = a_args.value("repeat", 1);
			if (repeat < 1)
				repeat = 1;
			if (repeat > 1000)
				throw ToolError(400, "repeat capped at 1000");
			const bool continueOnError = a_args.value("continueOnError", false);

			// Correlates this run's scenario.step / replay.* events: concurrent runs
			// interleave on the bus, and the id keys them apart. Both callers (the
			// scenario tool wrapper and record.replay) always supply one.
			const uint64_t runId = a_args.value("runId", static_cast<uint64_t>(0));

			json       results = json::array();
			const auto t0 = steady_clock::now();
			bool       anyFailure = false;
			bool       aborted = false;

			// While the player is teleported along a trajectory, a recording running beside it must
			// not re-sample the path: the issued setpos commands (seen by the console hook) carry it.
			Recording::ReplayMark                         replayMark;
			const std::optional<ScenarioPolicy::StepSpan> trajectorySpan = ScenarioPolicy::TrajectorySpan(steps);
			const bool                                    markWholeRun = a_options.replayMarking == ReplayMarking::WholeRun;
			if (markWholeRun)
				replayMark.Engage();

			Recording::ReplayDriver::Playback playback(steps, a_args.value("smoothPose", false));

			for (int rep = 0; rep < repeat && !aborted; ++rep) {
				playback.Finish();
				// Per-repetition, not per-run: a scene mismatch on rep N must not poison rep N+1's
				// captures if rep N+1's own scene assert succeeds.
				bool runSceneMismatch = false;
				// A waitFor right after a waitFor resumes from the event the previous one matched.
				ScenarioPolicy::WaitForChain waitChain;
				for (size_t i = 0; i < steps.size() && !aborted; ++i) {
					// Taken by every step: only a waitFor branch that runs and matches sets it again.
					const std::optional<uint64_t> prevWaitForSince = waitChain.Take();
					if (a_options.beforeStep)
						a_options.beforeStep(i);
					const json& step = steps[i];
					json        r{ { "index", i } };
					if (!markWholeRun && trajectorySpan && i >= trajectorySpan->first && i <= trajectorySpan->last) {
						if (ScenarioPolicy::HoldsReplayMark(step))
							replayMark.Engage();
						else
							replayMark.Release();
					}
					if (repeat > 1)
						r["repeat"] = rep;
					const auto stepStart = steady_clock::now();
					bool       stepFailed = false;

					// Progress marker BEFORE the step runs: a poller reading
					// GET /api/events can follow a blocking run, and when a
					// step wedges the game the last event names the culprit
					// (every synchronous surface 504s in that state).
					// Trajectory replays run tens of thousands of setpos/wait
					// steps; sample those so they don't flood the event ring,
					// but always mark gate steps and the first of a pass.
					const bool routineStep = step.contains("tool") || step.contains("wait") || step.contains("pose");
					if (!routineStep || i == 0 || (i % 100) == 0) {
						json prog{ { "runId", runId }, { "index", static_cast<int>(i) }, { "total", static_cast<int>(steps.size()) } };
						if (repeat > 1)
							prog["repeat"] = rep;
						for (const char* kind : { "pose", "tool", "wait", "waitFor", "waitUntil", "assert" })
							if (step.contains(kind)) {
								prog["kind"] = kind;
								break;
							}
						if (step.contains("tool") && step["tool"].is_string())
							prog["tool"] = step["tool"].get<std::string>();
						a_events.Publish("scenario.step", std::move(prog));
					}

					try {
						if (playback.Handle(step)) {
							r["kind"] = "pose";
							r["ok"] = true;
							if (step.contains("wait") && !playback.Sleep(step["wait"].get<long>()))
								throw ToolError(504, "replay wait stalled — the main thread did not advance game time within the wall-clock backstop");
						} else if (step.contains("pose")) {
							// Compact trajectory sample [x, y, z, yawDeg, pitchDeg] → the same
							// player.setpos/setangle commands v1 stored as five steps (Recording::BuildScenario).
							const json& p = step["pose"];
							r["kind"] = "pose";
							if (!p.is_array() || p.size() < 5)
								throw ToolError(400, "pose step needs [x, y, z, yawDeg, pitchDeg]");
							ToolContext stepCtx = a_ctx;
							stepCtx.internal = true;
							bool poseOk = true;
							for (int k = 0; k < 5 && poseOk; ++k) {
								const double v = p.at(k).get<double>();
								std::string  cmd;
								switch (k) {
								case 0:
									cmd = std::format("player.setpos x {:.2f}", v);
									break;
								case 1:
									cmd = std::format("player.setpos y {:.2f}", v);
									break;
								case 2:
									cmd = std::format("player.setpos z {:.2f}", v);
									break;
								case 3:
									cmd = std::format("player.setangle z {:.2f}", v);
									break;
								default:
									cmd = std::format("player.setangle x {:.2f}", v);
									break;  // pitch
								}
								// A failed setpos/setangle must fail the step, not replay a broken
								// trajectory as ok (Invoke reports failure via ToolResult, never throws).
								if (const ToolResult tr = a_registry.Invoke("console", json{ { "action", "exec" }, { "command", cmd } }, stepCtx); !tr.ok) {
									r["ok"] = false;
									r["errorCode"] = tr.errorCode;
									r["error"] = std::format("pose cmd '{}' failed: {}", cmd, tr.errorMessage);
									stepFailed = true;
									poseOk = false;
								}
							}
							if (poseOk) {
								r["ok"] = true;
								if (step.contains("wait") && !playback.Sleep(step["wait"].get<long>()))
									throw ToolError(504, "replay wait stalled — the main thread did not advance game time within the wall-clock backstop");
							}
						} else if (step.contains("wait")) {
							const long ms = step["wait"].get<long>();
							r["kind"] = "wait";
							r["ms"] = ms;
							if (!playback.Sleep(ms))
								throw ToolError(504, "replay wait stalled — the main thread did not advance game time within the wall-clock backstop");
							r["ok"] = true;
						} else if (step.contains("waitFor")) {
							const WaitForSpec spec = ParseWaitFor(step);
							const long        timeoutMs = step.value("timeoutMs", static_cast<long>(60000));
							const long        pollMs = step.value("pollMs", static_cast<long>(100));
							r["kind"] = "waitFor";
							r["topic"] = spec.topic;
							r["match"] = spec.match;
							// Optional: auto-answer a matching modal each poll (e.g. the content-mismatch
							// box a restore raises before postLoadGame can fire).
							const std::string acceptBody = step.value("acceptModal", json::object()).value("matchBody", std::string{});
							// Only events published after this step begins (or after the previous waitFor's match) count.
							uint64_t   since = prevWaitForSince.value_or(a_events.HeadSeq());
							bool       satisfied = false;
							const auto deadline = steady_clock::now() + milliseconds(timeoutMs);
							while (steady_clock::now() < deadline) {
								for (const auto& ev : a_events.Since(since)) {
									since = ev.seq;
									if (ev.topic == spec.topic && PayloadMatches(ev.payload, spec.match)) {
										satisfied = true;
										break;
									}
								}
								if (satisfied)
									break;
								if (!acceptBody.empty())
									AcceptModalIfMatch(acceptBody);
								std::this_thread::sleep_for(milliseconds(pollMs));
							}
							r["satisfied"] = satisfied;
							if (satisfied)
								waitChain.Matched(since);
							else {
								r["timedOut"] = true;
								stepFailed = true;
							}
						} else if (step.contains("waitUntil")) {
							const std::string cond = step["waitUntil"].get<std::string>();
							const long        timeoutMs = step.value("timeoutMs", static_cast<long>(30000));
							const long        pollMs = step.value("pollMs", static_cast<long>(250));
							r["kind"] = "waitUntil";
							r["cond"] = cond;
							bool       satisfied = false;
							const auto deadline = steady_clock::now() + milliseconds(timeoutMs);
							do {
								if (CheckState(cond)) {
									satisfied = true;
									break;
								}
								std::this_thread::sleep_for(milliseconds(pollMs));
							} while (steady_clock::now() < deadline);
							r["satisfied"] = satisfied;
							if (!satisfied) {
								r["timedOut"] = true;
								stepFailed = true;
							}
						} else if (step.contains("tool")) {
							const std::string tool = step["tool"].get<std::string>();
							json              args = step.value("args", json::object());  // non-const: run-scoped injection below
							r["kind"] = "tool";
							r["tool"] = tool;
							if (step.contains("label"))
								r["label"] = step["label"];
							if (tool == "capture") {
								// Context the static step list can't carry — a checkpoint's capture step
								// doesn't know its own runId or whether an earlier scene assert this
								// repetition failed. Reaches the transcript via the tool's RESULT (which
								// Capture::Handle echoes these back into), not via these mutated args.
								args["runId"] = runId;
								if (repeat > 1)
									args["repeat"] = rep;
								if (runSceneMismatch)
									args["sceneMismatch"] = true;
							}
							ToolContext stepCtx = a_ctx;
							stepCtx.internal = true;  // scenario-driven — don't log each step (replay logs a summary)
							const ToolResult tr = a_registry.Invoke(tool, args, stepCtx);
							const bool       embeddedFailure =
								tr.ok && ScenarioPolicy::IsEmbeddedToolFailure(tr.value);
							r["ok"] = tr.ok && !embeddedFailure;
							if (tr.ok && !embeddedFailure) {
								r["result"] = tr.value;
							} else if (embeddedFailure) {
								// Keep the complete domain receipt while making fail-fast honor it.
								r["result"] = tr.value;
								r["errorCode"] = ScenarioPolicy::EmbeddedToolErrorCode(tr.value);
								r["error"] = ScenarioPolicy::EmbeddedToolErrorMessage(tr.value);
								stepFailed = true;
							} else {
								r["errorCode"] = tr.errorCode;
								r["error"] = tr.errorMessage;
								stepFailed = true;
							}
						} else if (step.contains("assert")) {
							const std::string what = step["assert"].get<std::string>();
							r["kind"] = "assert";
							r["assert"] = what;
							if (what == "noBlockingMenu") {
								// Fail (409) if a menu/modal would eat the trajectory; name the offenders.
								const auto blocking = BlockingMenusAfterClosingModals(step.value("closeModals", false));
								r["ok"] = blocking.empty();
								if (!blocking.empty()) {
									r["openMenus"] = blocking;
									r["errorCode"] = 409;
									r["error"] = std::format("replay blocked: menu(s) open would eat the trajectory: [{}] — close them (menu {{action:'close'|'accept'}}) then retry, or pass closeMenus:true", JoinNames(blocking));
									stepFailed = true;
								}
							} else if (what == "scene") {
								const bool          interior = step.value("interior", false);
								const std::uint32_t wsWant = step.value("worldspaceFormID", 0u);
								const std::uint32_t cellWant = step.value("cellFormID", 0u);
								const long          timeoutMs = step.value("timeoutMs", static_cast<long>(10000));
								// soft (consumer forced a looser coupling): a mismatch is reported, not fatal.
								const bool soft = step.value("soft", false);
								// The scene may still be loading right after a restore — poll until the
								// player is loaded, read the current worldspace/cell, compare the coarse id.
								json       check;
								bool       ready = false;
								const auto deadline = steady_clock::now() + milliseconds(timeoutMs);
								do {
									try {
										check = MainThread::RunAndWait([interior, wsWant, cellWant]() -> json {
											auto* pc = RE::PlayerCharacter::GetSingleton();
											if (!pc || pc->Get3D() == nullptr)
												return json{ { "ready", false } };
											std::uint32_t curWs = 0, curCell = 0;
											if (auto* ws = pc->GetWorldspace())
												curWs = ws->GetFormID();
											if (auto* cell = pc->GetParentCell())
												curCell = cell->GetFormID();
											const bool ok = interior ? (curCell == cellWant) : (curWs == wsWant);
											return json{ { "ready", true }, { "ok", ok }, { "worldspaceFormID", curWs }, { "cellFormID", curCell } };
										},
											milliseconds(2000));
									} catch (const ToolError&) {
										check = json{ { "ready", false } };  // main thread stalled mid-load — keep polling
									}
									if (check.value("ready", false)) {
										ready = true;
										break;
									}
									std::this_thread::sleep_for(milliseconds(250));
								} while (steady_clock::now() < deadline);

								if (!ready) {
									// soft: don't fail the run, just note we couldn't confirm the scene.
									// An unconfirmed scene is as unusable a golden reference as a mismatched
									// one — a capture step after this must know not to trust it either.
									runSceneMismatch = true;
									r["ok"] = soft;
									r["sceneConfirmed"] = false;
									(soft ? r["warning"] : r["error"]) = "scene assert: player never finished loading";
									if (!soft) {
										r["errorCode"] = 504;
										stepFailed = true;
									}
								} else if (!check.value("ok", false)) {
									const std::string   wantEid = interior ? step.value("cell", std::string{}) : step.value("worldspace", std::string{});
									const std::uint32_t cur = interior ? check.value("cellFormID", 0u) : check.value("worldspaceFormID", 0u);
									const std::string   msg = std::format("scene mismatch: recorded {} '{}' (0x{:X}), currently in 0x{:X}{}",
										interior ? "cell" : "worldspace", wantEid, interior ? cellWant : wsWant, cur,
										soft ? " — forced, proceeding" : " — aborting replay");
									r["sceneMismatch"] = true;
									runSceneMismatch = true;
									r["worldspaceFormID"] = check.value("worldspaceFormID", 0u);
									r["cellFormID"] = check.value("cellFormID", 0u);
									// soft: a forced consumer accepted that the scene may not match — warn, don't abort.
									r["ok"] = soft;
									(soft ? r["warning"] : r["error"]) = msg;
									if (!soft) {
										r["errorCode"] = 409;
										stepFailed = true;
									}
								} else {
									r["ok"] = true;
									r["worldspaceFormID"] = check.value("worldspaceFormID", 0u);
									r["cellFormID"] = check.value("cellFormID", 0u);
								}
							} else {
								throw ToolError(400, std::format("unknown assert '{}' (scene|noBlockingMenu)", what));
							}
						} else {
							throw ToolError(400, std::format("step {} has none of wait/waitFor/waitUntil/tool/assert", i));
						}
					} catch (const ToolError& e) {
						if (!r.contains("kind"))
							r["kind"] = "error";
						r["ok"] = false;
						r["errorCode"] = e.code;
						r["error"] = e.what();
						stepFailed = true;
					} catch (const std::exception& e) {
						// A malformed step (e.g. non-numeric "wait") throws outside ToolError —
						// catch it here too so it fails this step, not the whole (possibly
						// detached-thread) run.
						if (!r.contains("kind"))
							r["kind"] = "error";
						r["ok"] = false;
						r["errorCode"] = 500;
						r["error"] = e.what();
						stepFailed = true;
					}

					r["elapsedMs"] = duration_cast<milliseconds>(steady_clock::now() - stepStart).count();
					results.push_back(std::move(r));
					if (!markWholeRun && trajectorySpan && i == trajectorySpan->last)
						replayMark.Release();

					if (stepFailed) {
						anyFailure = true;
						if (!continueOnError)
							aborted = true;
					}
				}
			}

			playback.Finish();
			json summary{
				{ "ok", !anyFailure },
				{ "aborted", aborted },
				{ "stepsRun", results.size() },
				{ "elapsedMs", duration_cast<milliseconds>(steady_clock::now() - t0).count() },
				{ "results", std::move(results) },
			};
			if (!playback.Stats().is_null())
				summary["poseDriver"] = playback.Stats();
			return summary;
		}
	}

	namespace
	{
		// A human summary of the registered (mod) extension keys for a base tool, appended to that
		// tool's description so a registered kind/menu is discoverable on the FIRST call (it shows in
		// tools/list) instead of via a separate discovery round-trip. Empty when nothing is registered.
		std::string RegisteredExtensionSummary(std::string_view a_baseTool, std::string_view a_noun)
		{
			const auto keys = ToolExtensions::Keys(a_baseTool);
			if (keys.empty())
				return {};
			std::string s = std::format(" Registered (mod) {}: ", a_noun);
			for (std::size_t i = 0; i < keys.size(); ++i) {
				std::string desc;
				if (auto e = ToolExtensions::Find(a_baseTool, keys[i]))
					desc = e->descriptor.value("description", std::string{});
				s += keys[i];
				if (!desc.empty())
					s += " — " + desc;
				s += (i + 1 < keys.size()) ? "; " : ".";
			}
			return s;
		}

		// inspect/menu descriptors are REBUILT (not frozen at startup) so registered keys appear in
		// tools/list. RegisterCoreTools registers these initially; the ToolExtensions change-listener
		// re-registers them when a mod adds a kind/menu (which also fires tools/list_changed).
		ToolDescriptor BuildInspectDescriptor()
		{
			ToolDescriptor inspect;
			inspect.name = "inspect";
			inspect.description =
				"Read live game/plugin state. Runs on the main thread and returns the value "
				"synchronously (times out if the game is mid-load / not pumping tasks). kinds: "
				"'state' → { plugin, version, vr, playerLoaded, frame, pid, port, exe, windowFocused, alwaysActive "
				"(null when unavailable), warning? } — warning appears when the window is in the background with "
				"bAlwaysActive off, which pauses the engine; pid/port/exe "
				"identify the answering instance, so a multi-instance session (e.g. SE + VR both "
				"running, on adjacent auto-iterated ports) can confirm it's talking to the intended "
				"one; 'vm' → Papyrus VM health "
				"{ loadedTypes, attachedScripts, arrays, runningStacks, frozenStacks, overstressed }; "
				"'scene' → player context { cell, worldspace, location, position, gameHour, daysPassed, "
				"weather }; 'mods' → active load order { count, lightCount, total, plugins:[{index, name}], "
				"lightPlugins:[…] }; 'player' → player snapshot { name, level, sex, gold, race, "
				"actorValues:{health,magicka,stamina,carryWeight each {current,max}}, equipped:{right,left,ammo}, "
				"hands:{weaponDrawn (broad: drawn or about to sheathe), weaponState, weaponSettledDrawn (exactly drawn), "
				"castingArtReady (every spell hand's caster flags its art attached; says nothing about which art), "
				"handsReady (settled drawn, and every spell hand's attach sequence finished: no art pending, no clone task, "
				"the attached flag set and an attached art node recorded; it does not compare the model with the spell and "
				"is not proof a rendered frame shows it), left/right:{equipped, heldLights (every light under the hand's first "
				"WEAPON/SHIELD node in each view, with view, lightId and inScene), heldLightEntriesInScene (entries in the "
				"scene's active/shadow lists - not proof a light is visible), heldLightsUnique, heldLightsUniqueInScene, "
				"heldLightSearch [{view, node, match, rootLoaded, nodeFound}], heldLightSearchComplete (false: an empty list "
				"does not prove the hand holds no light; firstPerson is searched only when the actor has its own first-person 3D), "
				"caster:{state, currentSpell, castingArt (the "
				"art still to attach; null once attached), castingArtPending, pendingArtMatchesEquipped (null when nothing "
				"is pending), castingArtLoading, castingArtAttached, attachedArtNode, light}}} (caster, light and "
				"attachedArtNode null when absent) }; "
				"'lights' → every NiLight under a reference's 3D (default the player: thirdPerson + firstPerson; "
				"or 'formId' / 'selected') as {name, type, path, diffuse, radius, fade, fadeAmount, appCulled, "
				"inScene:'active'|'shadow'|false, position}, plus an actor's hands (each hand's casting light); "
				"scope='scene' instead lists every light the renderer is using, nearest first (ties by name, path, "
				"position), each with its 'owner' reference and 'distance' (null when the player's position is "
				"unknown; 'radius' then refused with 409), ('radius', 'limit'). Every lights read has one budget "
				"for nodes visited, parent steps and lights emitted, reports it under 'coverage' with 'truncated' "
				"and 'truncatedBy', and names its 'observation' source; "
				"'nodes' → the scene-graph nodes under a reference's 3D (default the player; 'formId'), in graph order, as "
				"{ ref, returned, truncated, coverage, nodes:[{name, type, culled, depth, parent}] } ('filter' is a "
				"case-insensitive name substring, 'limit' default 100); use it to find the 'name' that actor setNode takes; "
				"'inventory' → items held by the player (or a container 'formId') { owner, count, items:[{formId, "
				"name, formType, count, value, weight, equipped}] } (filters: 'formType', 'limit'); "
				"'quests' → journal (running/completed) { count, quests:[{formId, name, stage, type, active, "
				"completed, objectives:[{index, text, state}]}] } ('limit'); "
				"'effects' → active magic effects on the player (or an actor 'formId') { target, count, "
				"activeEffects:[{spell, effect, magnitude, duration, elapsed}] }; "
				"'refs' → identify reference(s) sharing one shape { formId, formType, name, "
				"editorId, base, position, rotation, cell, model, bounds } — 'model' is the base "
				"object's mesh (.nif) path when it has one; 'bounds' is { min, max } local extents "
				"for framing a shot; an actor ref also carries actor { level, health, healthMax, "
				"stamina, staminaMax, attackState (the console's GetAttackState: 0 none, 2 swing, 3 hit, "
				"...), hostileToPlayer, playerTeammate, alive, loaded3D } and, when the ref has no name, its "
				"display name; pass 'formId' for one form, 'selected'=true for the "
				"console/crosshair ref (set via prid), or neither to enumerate loaded refs in the grid "
				"(optional 'formType' filter, 'model' substring filter against the base object's mesh path, "
				"'radius' from player, 'limit' default 100); 'model' matches statics and furniture — "
				"actors normally have no base mesh, so list NPCs with 'formType'=Actor. 'onScreen'=true adds screen { inFrame, "
				"share, min, max, nearest } to each ref, and an enumeration keeps only those in the frame: min and max are [x, y] of "
				"the rectangle round its bounds, 0..1 from the top left and beyond that outside the picture (in VR the view between the eyes), share the part of the "
				"picture it covers, nearest its depth in world units. What is less than 1 unit in front of the camera is cut off, so "
				"nearest is never under 1; when nothing is left only inFrame=false is given. Without a "
				"loaded 3D or with a hidden one (an editor marker) screen is null. What stands in front of it is not looked at; 'ray' answers that. "
				"'ray' → casts Havok rays through the loaded world: { count, rays:[{ hit, point, distance, formId, model, skipped, "
				"exhausted }] }, one per 'rays' entry, with the first collision from the ray's start (formId and model are null for a "
				"hit without a reference, e.g. terrain). Hits on 'ignore' references are stepped past, at most 8 per result, and counted "
				"in skipped; exhausted=true means that limit was reached, so what lies beyond is unknown. After an ignored hit a cast "
				"resumes 1 unit further, after a hit listed by 'repeat' 2 units, so a second surface closer than that is missed. Only "
				"collision is seen, not effects, grass or LOD. "
				"'assets' → the meshes and textures the current view draws (in VR the view between the eyes), without changing "
				"anything: { schema, vr, picture, counts, sky, cell, matched, returned, truncated, objects:[{ category (reference | actor | tree | "
				"land | grass | landLod | objectLod | treeLod | water | sky | effect | other), ref, base (each with plugin, where the form "
				"comes from, and lastPlugin, the last to override it), mesh, state, share, drawnShare, behindSeeThrough, screen (as in refs), "
				"shapes:[{ node, shader, feature, solid, state, share, textureSet, textures:[{ slot, path, from, loaded, setPath? }], part? }], "
				"landTextures? }], meshes, textures, plugins (each { total, truncated, items } by share; a plugin has uses), coverage }. An actor's "
				"skin, armor, hair and head parts are separate shapes, named in part. Textures are read from the live materials, so swaps "
				"are included; from says whether the path is the texture's own name or its texture set's, and setPath what the set names when "
				"the material holds something else. state: visible | partly | hidden | tooSmall | sky | unknown, share: the part of the picture "
				"it fills. They come from drawing the real triangles of each shape into a small picture, so 'hidden' is certain, while "
				"'visible' is an upper bound: foliage, glass, smoke and water hide nothing here. Grass, distant trees and "
				"particles are listed with a rectangle but state unknown; coverage.notCovered says what else is missing. 'files' adds where "
				"each file in the meshes and textures summaries is loaded from: file { source (loose | archive | missing | other), archive? }. Objects hidden or too small "
				"are only counted unless 'includeHidden'. The scene is read on the main thread in short steps, the rest takes a second or more off it. "
				"'draws' → what the frames since the counting window began drew, per frame: { frames, seconds, fps, "
				"frameMs (Present to Present), gpu:{timed, framesTimed, framesLost, frameMs}, passes:[{pass (main|sunShadows|spotShadows|"
				"pointShadows), objects, objectsByShader (SetupGeometry calls per BSShader type); shadow passes add renders, "
				"renderCpuMs, accumulateCpuMs, gpuMs, casters, casterSizes:[{atLeast, below, count}] (bound radius / camera "
				"distance); sunShadows adds objectsPerDepthTarget (cascades)}], mainPassTargets:[{label, width, height, "
				"format, arraySize, depth, objects, objectsByShader, gpuMs}] (the main pass by bound render target, the depth "
				"view else the first color view), hooksReplaced } — the first read installs the hooks and returns an empty "
				"window with started=true; 'reset'=true begins a new window after the reading. GPU times are D3D11 timestamp "
				"queries read a few frames late without stalling; frames whose answers are late count as framesLost. A target's "
				"GPU span runs to the next bind, so work issued between binds (compute passes included) counts toward it. "
				"devbench's hooks are installed by the first draws call; a renderer mod that registers inspect key 'draws' "
				"(RegisterToolExtension) answers instead, and devbench's hooks are then never installed or pass every call "
				"through. Every reply names its source: 'devbench', or the provider's descriptor 'source'. "
				"'budget' → how much a scene holds, in the engine's own [BudgetCaps] categories, counted the way its "
				"unused built-in profiler counts them: counts:{ refs (loaded model roots that are not markers), actorRefs, "
				"activeRefs (refs with any animation controller), animatedObjects (distinct base forms among those), "
				"particles (max per particle system), emitters, geometry "
				"(particle systems included), triangles, geometryMemory (vertex bytes), lights (in the renderer's active "
				"lists), decals, havokTriCost (the engine's collision-shape complexity estimate) } over every node, culled "
				"or hidden; complete=false means the node guard stopped the walk early. scope='ref' (default) reads one "
				"reference's 3D (default the player; 'formId' or 'selected'); "
				"scope='cell' sums every loaded reference in the player's cell and lists the costliest under refs "
				"(highest 'sort' first, default triangles; 'limit' default 20). estimatedMs prices the counts with the game's "
				"own [BudgetCaps] per-item ms costs (fMs*), as its profiler would; scope='cell' also returns budget:{ "
				"categories:{ <count>:{ count, cap, overCap, ms } }, estimatedMs, maxMsPerFrame, overMs } against the "
				"cell's caps (the Interior set indoors). Caps and costs are the live INI values; one is left out when the "
				"game lacks its setting. "
				"'registrants' → who has requested the C-ABI interface and what they registered "
				"through it { consumers:[{name,atEpoch,atFrame}], registrations:[{kind,name,atEpoch,"
				"atFrame,replaced}], capabilities:{capture,inspect,menu → [registered keys]} } — "
				"consumers and registrations are reported side by side, not joined, since the C-ABI "
				"has no per-call caller identity. "
				"'screenshots' → image files in the vanilla screenshot directories (game root + "
				"'Screenshots/') { dirs, count, returned, truncated, screenshots:[{file,path,bytes,"
				"mtimeEpoch}] } newest-first (optional 'dir' override, 'limit' default 50) — see also "
				"the `capture` tool, which has its own native fallback using the same directories. "
				"A consumer mod "
				"can add a custom kind via the C-ABI RegisterToolExtension (e.g. load-timing data); "
				"'extensions' lists those registered kinds + descriptors, and kind=<registered> dispatches.";
			inspect.description += RegisteredExtensionSummary("inspect", "kinds");
			inspect.readOnly = true;
			json kinds = json::array({ "state", "health", "vm", "scene", "mods", "player", "inventory", "quests", "effects", "refs", "ray", "assets", "lights", "nodes", "budget", "draws", "registrants", "screenshots", "extensions" });
			for (const auto& k : ToolExtensions::Keys("inspect"))
				if (std::find(kinds.begin(), kinds.end(), json(k)) == kinds.end())
					kinds.push_back(k);
			inspect.inputSchema = json{
				{ "type", "object" },
				{ "properties", json{
									{ "kind", json{ { "type", "string" }, { "enum", kinds }, { "description", "state | health | vm | scene | mods | player | inventory | quests | effects | refs | ray | assets | lights | nodes | budget | draws | registrants | screenshots | extensions (health answers off-thread for liveness+identity; or a registered mod kind — listed here + via kind=extensions)" } } },
									{ "formId", json{ { "type", "string" }, { "description", "refs: identify this form; inventory: the container ref to read (default player); effects: the actor to read (default player); lights/nodes/budget: the reference whose 3D to read (default player) (hex formId, e.g. 0x14, or EditorID)" } } },
									{ "selected", json{ { "type", "boolean" }, { "description", "refs/lights/budget: use the console-selected / crosshair ref instead" } } },
									{ "scope", json{ { "type", "string" }, { "enum", json::array({ "ref", "scene", "cell" }) }, { "description", "lights: 'ref' (default) reads one reference's 3D; 'scene' lists every light the renderer is using, nearest the player first, each with the reference it hangs under; budget: 'ref' (default) or 'cell' (every loaded reference in the player's cell); any other value is refused (400)" } } },
									{ "formType", json{ { "type", "string" }, { "description", "refs/inventory: keep only entries whose type matches (e.g. Actor, Weapon, Potion)" } } },
									{ "model", json{ { "type", "string" }, { "description", "refs enumerate: keep only refs whose base object's mesh path contains this substring (case-insensitive, e.g. 'wrcity01'); matches statics and furniture, not actors" } } },
									{ "radius", json{ { "type", "number" }, { "description", "refs enumerate: only refs within this distance of the player (0 = whole loaded grid); lights scope=scene: only lights within it (0 = no limit)" } } },
									{ "onScreen", json{ { "type", "boolean" }, { "description", "refs: add screen, where the bounds land on the picture; enumerate: keep only refs in the frame" } } },
									{ "limit", json{ { "type", "integer" }, { "description", "refs/inventory/lights/nodes: max entries to return (default 100; lights and nodes: 0..50000); assets: objects, and entries of each summary (default 100; 0..5000); budget scope=cell: refs listed (default 20)" } } },
									{ "includeHidden", json{ { "type", "boolean" }, { "description", "assets: also list the objects and shapes that are hidden or too small to see (default false: only counted)" } } },
									{ "files", json{ { "type", "boolean" }, { "description", "assets: look up whether each file in the meshes and textures summaries is a loose file or in an archive, and which (default true)" } } },
									{ "filter", json{ { "type", "string" }, { "description", "nodes: keep only nodes whose name contains this text (case-insensitive)" } } },
									{ "reset", json{ { "type", "boolean" }, { "description", "draws: begin a new counting window after this reading" } } },
									{ "rays", json{ { "type", "array" }, { "items", json{ { "type", "array" }, { "items", json{ { "type", "number" } } } } }, { "description", "ray: [[fx,fy,fz,tx,ty,tz], ...] in world units, at most 8192 rays, coordinates within +-1e7; with 'around': points [x,y,z]" } } },
									{ "ignore", json{ { "type", "array" }, { "items", json{ { "type", "string" } } }, { "description", "ray: references to step past (FormID or EditorID); one that does not resolve is refused (400)" } } },
									{ "repeat", json{ { "type", "integer" }, { "description", "ray: go on past each hit and list up to this many (1..32, default 1), resuming 2 units past each. Above 1 each ray's result is an array of results (or of values, with 'fields'), shorter or empty when nothing more is hit; rays x repeat is at most 65536" } } },
									{ "around", json{ { "type", "object" }, { "description", "ray: { n, length } casts n (1..64) horizontal rays of that length from each point, the i-th toward 2*pi*i/n clockwise from +y; results are n per point, in that order" } } },
									{ "fields", json{ { "type", "array" }, { "items", json{ { "type", "string" } } }, { "description", "ray: answer with one array per named field instead of one object per ray: hit, blocked (hit or exhausted), distance, z, point, formId, model, skipped, exhausted" } } },
									{ "sort", json{ { "type", "string" }, { "description", "budget scope=cell: the count to rank refs by (default triangles; refs | actorRefs | activeRefs | animatedObjects | particles | emitters | geometry | triangles | geometryMemory | lights | decals | havokTriCost)" } } },
								} },
			};
			ToolExtensions::MergeExtensionArgs(inspect.name, inspect.inputSchema);  // kind=<mod key> gets the full args
			return inspect;
		}

		ToolDescriptor BuildMenuDescriptor()
		{
			ToolDescriptor menu;
			menu.name = "menu";
			menu.description =
				"Inspect, open, answer, or dismiss menus. action='list' returns { openMenus, "
				"messageBoxOpen, registered } tracked live from menu open/close events. 'describe' returns the "
				"active MessageBoxMenu as { messageBoxOpen, bodyText, buttons:[…], cancelIndex } (read "
				"the buttons, then pick one), or with a 'name' the registered menu's descriptor. 'accept' "
				"answers a MessageBoxMenu by button 'index' "
				"(default 0) — runs its callback and dismisses it (this is how you clear a Yes/No modal, "
				"e.g. the content-mismatch dialog gating a load; kHide does NOT). 'open' shows an ENGINE menu by "
				"'name' via the UI queue (kShow) — opens hub menus from a plain name (TweenMenu, "
				"'Journal Menu', MagicMenu, MapMenu, StatsMenu, InventoryMenu, FavoritesMenu); context "
				"menus that need a target ref (ContainerMenu/BarterMenu/BookMenu) won't open this way. "
				"'close' hides a menu by 'name' via the UI queue (kHide). 'readBook' opens the real BookMenu for a "
				"book 'formId' (a book form or a reference to one; 'activate' reads a world reference as the player does). "
				"'choose' presses the entry of the topmost menu (or 'name') whose whole 'text' matches, ignoring case, without "
				"moving through the menu; it answers a message box by button text too. It refuses a greyed-out or ambiguous entry; "
				"for an unknown text the error lists the entries. "
				"'autoDismiss' with 'names' (an array; [] clears) hides those menus the moment they open (e.g. [\"Tutorial Menu\"]); without 'names' it "
				"returns the list; a message box cannot be listed. 'invoke' dispatches to a "
				"consumer-registered (mod) menu by 'name' — NOT 'open' (mod menus aren't engine menus). A mod "
				"exposes its menu via the C-ABI RegisterMenuHandler; 'list' returns those under 'registered'.";
			menu.description += RegisteredExtensionSummary("menu", "menus (invoke with action='invoke', name=<x>)");
			menu.inputSchema = json{
				{ "type", "object" },
				{ "properties", json{
									{ "action", json{ { "type", "string" }, { "enum", json::array({ "list", "choose", "describe", "accept", "open", "close", "invoke", "readBook", "autoDismiss" }) }, { "description", "list | choose | describe | accept | open | close | invoke | readBook | autoDismiss" } } },
									{ "formId", json{ { "type", "string" }, { "description", "readBook: hex FormID or EditorID of a book form (the tool does not check inventory) or of a reference to a book in the world; opens the real BookMenu." } } },
									{ "activate", json{ { "type", "boolean" }, { "description", "readBook: activate the reference as the player does (TESObjectBOOK::Activate) instead of opening the menu directly; needs a reference." } } },
									{ "name", json{ { "type", "string" }, { "description", "open/close: ENGINE menu to show/hide (e.g. TweenMenu). choose: an open menu (default: the topmost with a list); refused while it is behind a modal or pausing menu. invoke/describe: a registered mod menu (see list .registered, or this tool's description)." } } },
									{ "index", json{ { "type", "integer" }, { "description", "accept: 0-based button index to select (default 0). See describe's buttons/cancelIndex. choose: the entry's index, when several entries have the same text." } } },
									{ "text", json{ { "type", "string" }, { "description", "choose: the entry's whole text, any case. A translated entry goes by its key, as the error for an unknown text lists it." } } },
									{ "list", json{ { "type", "string" }, { "description", "choose: only this list, when lists share an entry text (the error names them)." } } },
									{ "names", json{ { "type", "array" }, { "items", json{ { "type", "string" } } }, { "description", "autoDismiss: menu names to hide on open ([] clears; omit to list)." } } },
								} },
			};
			ToolExtensions::MergeExtensionArgs(menu.name, menu.inputSchema);  // invoke name=<mod menu> gets the full args
			return menu;
		}
	}

	void RegisterCoreTools(ToolRegistry& a_registry, EventBus& a_events)
	{
		RegisterInputTool(a_registry, a_events);

		ToolDescriptor console;
		console.name = "console";
		console.description =
			"Run a Skyrim console command. action='exec' (default) queues `command` onto the main "
			"thread (runs next tick). With capture=true it is fenced between marker commands and exec "
			"returns once the output has landed, with the command's output as lines:[...]; "
			"action='read' returns that output again as { markersFound, lines:[...], source, "
			"lossPossible } (plus diag). source='print' (the normal "
			"case) comes from a hook on the console's print function and holds EVERY line printed "
			"between the markers, from the game or any plugin, whether or not the Console menu exists "
			"(lossPossible only past 20000 lines or 4 MiB, counted in diag.printDropped). The fallbacks, used only when that hook could not "
			"be installed (diag.printHooked=false): source='buffer' is complete, including several "
			"lines printed in one frame (e.g. `help`); source='sampler' is used once the Console menu "
			"has been created, when the game stops filling that buffer: it sees one line per frame, so "
			"a command that prints SEVERAL lines in a frame keeps only the last (lossPossible=true). "
			"Both return the most recent 'maxLines' lines (default 200). A second capture while one is "
			"running gets 409. exec then returns { queued:false, completed, lines, lossPossible }, "
			"completed=false meaning the end marker never arrived and `lines` may be incomplete (no "
			"`lines` when the main thread was too busy to take the output; 'read' has none then either); a capture that never sees its "
			"begin marker gets 504 and the command is not run. "
			"`coc`, `cow` and `coe` run inside an open Console menu, which pauses the game as for a typed one; one this call "
			"opened is hidden again after the jump, one that was open is left alone. When it cannot be opened the call fails and its message says the "
			"command was not run. "
			"`save <name>`/`load <name>` are rerouted to the `game` tool's save/load "
			"path and return { redirected:'game' } — saves use SKSE's queued request "
			"to avoid synchronous save deadlocks (SkyrimVM::Freeze vs blocked main loop).";
		console.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "exec", "read" }) }, { "description", "'exec' (default) runs `command`; 'read' returns the last capture's fenced output" } } },
								{ "command", json{ { "type", "string" }, { "description", "the console command, exactly as typed after ~ (required for exec)" } } },
								{ "capture", json{ { "type", "boolean" }, { "description", "exec: fence and capture this command's output; exec returns it as `lines`, and 'read' returns it again" } } },
								{ "maxLines", json{ { "type", "integer" }, { "description", "exec with capture, read: most recent lines to return (default 200, max 20000)" } } },
							} },
		};
		a_registry.Register(std::move(console), &ConsoleHandler);

		ToolDescriptor game;
		game.name = "game";
		game.description =
			"Save/load and list saves. action='list' returns { count, returned, truncated, saves: "
			"[{name, mtimeUnix}, ...] }, sorted newest-first (saves[0] is what 'loadLast' loads) — "
			"count is post-filter (how many matched), returned/saves are post-limit. 'filter' keeps "
			"only names containing a substring (case-insensitive; save names embed the location, "
			"e.g. 'Whiterun'), 'limit' caps how many are returned, 'detail'=true adds a 'meta' "
			"object per matched save (characterName, location, race, level, experience, playTime, saveNumber, "
			"saveType [inferred from the filename], screenshot, fileTimeUnix — read directly from "
			"the save's own .ess header, same bytes the vanilla Load menu shows, so it works even "
			"before anything has loaded) plus top-level metaAvailable/metaNote if none parsed; "
			"'loadLast' loads the most recent save (a settled real-game state — avoids coc's "
			"heavy new-game init); 'load'/'save' take a 'name'. 'delete' (param 'name') removes that save through the engine's own "
			"Delete (SE/AE only, irreversible) and reports the result. All other actions except 'list' are "
			"fire-and-forget; watch lifecycle events / "
			"inspect playerLoaded for completion. 'advanceTime' (param 'hours', non-zero, may be "
			"negative) jumps the calendar directly — no need to fall back to console 'set timescale "
			"to N' and waiting real time — and returns { gameHour, daysPassed, day, month, year } "
			"read back the same tick; runs synchronously on the main thread. 'setTimeScale' (param "
			"'scale', or 'freeze':true for 0) speeds up or slows down the game itself for "
			"'holdMs' (default 60000) — which is what makes a replay or scenario run faster in wall "
			"time — then restores the previous scale; 0.1..3.0, up to 10.0 with 'allowHigh':true, and "
			"every request gets a 'generation' and one terminal snapshot { generation, state, requested, "
			"effective, owner, leased, leaseRemainingMs, reached, applied, admissionMs, waitedMs }. state is "
			"accepted (recorded, not yet handed to the engine), written (the engine has its value but is still "
			"ramping toward it), reached, expired (its lease ran out) or displaced (a later request or a release "
			"replaced it); applied = written or reached. It waits up to 'waitMs' (default 2000, 0..30000) after "
			"admission for reached / expired / displaced; admissionMs and waitedMs are reported apart. A request "
			"that has not reached is an answer, not an error, unless 'requireReached':true (504, the old "
			"behaviour). It is refused (409) while a recording or a capture is "
			"in flight, unless 'allowTimeScale':true. 'getTimeScale' returns { requested, effective, owner, "
			"leased, leaseRemainingMs } without changing anything. 'getDifficulty' returns { level, name } "
			"(0 Novice .. 5 Legendary); 'setDifficulty' (param 'level': 0-5 or the name, any case) sets it "
			"on the loaded player, as the Settings menu would, and returns the same read back. 'getAlwaysActive' / "
			"'setAlwaysActive' (param 'enabled': boolean) read or set the engine's [General] bAlwaysActive live, so the game "
			"keeps running while its window is in the background; the INI file is not changed. Both return "
			"{ alwaysActive, windowFocused }.";
		game.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "list", "save", "load", "loadLast", "delete", "advanceTime", "getTimeScale", "setTimeScale", "getDifficulty", "setDifficulty", "getAlwaysActive", "setAlwaysActive" }) }, { "description", "list | save | load | loadLast | delete | advanceTime | getTimeScale | setTimeScale | getDifficulty | setDifficulty | getAlwaysActive | setAlwaysActive" } } },
								{ "name", json{ { "type", "string" }, { "description", "save file name (required for save/load/delete; from action='list')" } } },
								{ "save", json{ { "type", "string" }, { "description", "alias for name" } } },
								{ "dir", json{ { "type", "string" }, { "description", "list/load/loadLast: override the saves directory (default resolves from sLocalSavePath; delete does not take it)" } } },
								{ "filter", json{ { "type", "string" }, { "description", "list only: case-insensitive substring to match against save names" } } },
								{ "limit", json{ { "type", "integer" }, { "description", "list only: cap the number of saves returned (newest-first); must be > 0 if given" } } },
								{ "detail", json{ { "type", "boolean" }, { "description", "list only: add per-save character/location/level metadata (default false)" } } },
								{ "hours", json{ { "type", "number" }, { "description", "advanceTime: hours to add to the calendar (non-zero; negative rewinds within the current session)" } } },
								{ "scale", json{ { "type", "number" }, { "description", "setTimeScale: game speed multiplier, 0.1..3.0 (0 freezes, and needs freeze:true)" } } },
								{ "holdMs", json{ { "type", "integer" }, { "description", "setTimeScale: how long the scale stays in effect before the previous scale is restored (default 60000, max 3600000)" } } },
								{ "freeze", json{ { "type", "boolean" }, { "description", "setTimeScale: confirm scale 0 (freeze); required with a 0 scale" } } },
								{ "allowHigh", json{ { "type", "boolean" }, { "description", "setTimeScale: permit a scale above 3.0, up to 10.0" } } },
								{ "allowTimeScale", json{ { "type", "boolean" }, { "description", "setTimeScale: change the scale even while a recording or capture is in flight (default false)" } } },
								{ "waitMs", json{ { "type", "integer" }, { "description", "setTimeScale: how long to wait, after admission, for this request to settle (reached, expired or displaced) before answering (default 2000, 0..30000)" } } },
								{ "enabled", json{ { "type", "boolean" }, { "description", "setAlwaysActive: keep the game running while its window is in the background" } } },
								{ "level", json{ { "description", "setDifficulty: 0-5 (Novice, Apprentice, Adept, Expert, Master, Legendary) or the level name, any case" } } },
								{ "requireReached", json{ { "type", "boolean" }, { "description", "setTimeScale: answer 504 when the request has not reached the engine within waitMs, as before waitMs existed (default false: answer with its state)" } } },
							} },
		};
		SavePluginCheck::Describe(game.description, game.inputSchema);
		game.description +=
			" Loaded from a running game, a save with missing plugins can drop to the main menu without that prompt.";
		a_registry.Register(std::move(game), &GameHandler);

		ToolDescriptor actor;
		actor.name = "actor";
		actor.description =
			"Drive an NPC's idle animation. 'listIdles' (param 'formId' of a loaded NPC, optional 'filter' EditorID "
			"substring, 'limit' default 200) returns the idles that NPC can use right now as { editorId, formId, "
			"animEvent, animFile, plugin, loopMin, loopMax, replayDelay }. 'playIdle' (params 'formId', 'idle' EditorID or FormID, "
			"'loop' default false, 'repeatMs' 250..60000 default 5000, 'freezeAi' default false) plays the idle on the "
			"NPC, which stands where it is under the do-nothing package; with loop:true it is replayed every repeatMs "
			"(the engine does not report when an idle ends, so set it to the clip's length) until 'stopIdle' or the NPC "
			"unloads, dies, or a load starts. Idles only animate while the NPC's AI runs, so a loop keeps the AI on; "
			"freezeAi (single play only) turns the AI back off after the pose settles. 'stopIdle' ends any loop and "
			"returns the NPC to its default idle (ResetRoot), optional 'freezeAi'. 'startLocomotion' runs the actor's locomotion cycle in place: it overrides the animation graph's Speed channel "
			"('speed' 0..1000, default 300 is a run) and sets graph 'variables' (name to bool, integer or number, which must match the variable's type) again on every graph update, "
			"sends graph 'events' once, and holds the NPC on the do-nothing package so it does not travel. 'sprint':true is shorthand for the sprint variables (IsSprinting, iSyncSprintState) and the sprintStart / sprintStop events, with a default speed of 600; "
			"explicit 'variables' override it. 'stopLocomotion' returns every pinned variable to false/0, sends 'stopEvents' and ends the run. 'status' returns whether a loop is active and its idle, and any "
			"in-place run. 'setNode' (params 'name', 'culled') sets properties on the NiAVObject of that name under the actor's 3D and returns { found, name, previous:{culled}, culled }; 'culled' true hides it and false shows it. "
			"List the names first with inspect kind=nodes. It works on the player and NPCs, and the change is not saved, so it is undone when the actor's 3D reloads. playIdle and stopIdle return { ref, ok, ... }; every action "
			"refuses (409) a dead or unloaded NPC, and all but startLocomotion, stopLocomotion, status and setNode refuse the player "
			"(formId 0x14 runs in place in third person only, and keeps its AI). Main thread; SE and VR.";
		actor.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "listIdles", "playIdle", "stopIdle", "startLocomotion", "stopLocomotion", "status", "setNode" }) }, { "description", "listIdles | playIdle | stopIdle | startLocomotion | stopLocomotion | status | setNode" } } },
								{ "name", json{ { "type", "string" }, { "description", "setNode: the exact NiAVObject name under the actor's 3D (list them with inspect kind=nodes)" } } },
								{ "culled", json{ { "type", "boolean" }, { "description", "setNode: true hides the node (sets app-culled), false shows it; at least one property is required" } } },
								{ "speed", json{ { "type", "number" }, { "description", "startLocomotion: the graph Speed, 0..1000 (default 300, a run; 600 with sprint:true)" } } },
								{ "sprint", json{ { "type", "boolean" }, { "description", "startLocomotion: shorthand for the sprint variables and events, with speed defaulting to 600 (default false)" } } },
								{ "variables", json{ { "type", "object" }, { "description", "startLocomotion: graph variables to hold, name -> bool | integer | number, at most 16; set again on every graph update and returned to false/0 by stopLocomotion" } } },
								{ "events", json{ { "type", "array" }, { "items", json{ { "type", "string" } } }, { "description", "startLocomotion: graph events to send once when the run starts, at most 8" } } },
								{ "stopEvents", json{ { "type", "array" }, { "items", json{ { "type", "string" } } }, { "description", "startLocomotion: graph events to send when the run ends, at most 8" } } },
								{ "formId", json{ { "type", "string" }, { "description", "the NPC reference (FormID like 0x000A2C8F, or EditorID)" } } },
								{ "idle", json{ { "type", "string" }, { "description", "playIdle: the idle's EditorID or FormID" } } },
								{ "loop", json{ { "type", "boolean" }, { "description", "playIdle: keep replaying the idle once the NPC stops running it (default false)" } } },
								{ "repeatMs", json{ { "type", "integer" }, { "description", "playIdle with loop: milliseconds between replays, 250..60000 (default 5000)" } } },
								{ "freezeAi", json{ { "type", "boolean" }, { "description", "playIdle (single play) or stopIdle: turn the NPC's AI off again once it settles; refused with loop:true" } } },
								{ "filter", json{ { "type", "string" }, { "description", "listIdles: case-insensitive EditorID substring" } } },
								{ "limit", json{ { "type", "integer" }, { "description", "listIdles: most idles to return (default 200)" } } },
							} },
			{ "required", json::array({ "action", "formId" }) },
		};
		a_registry.Register(std::move(actor), [](const json& a_args, const ToolContext&) -> json {
			auto text = [&](const char* a_key) -> std::string {
				if (!a_args.contains(a_key))
					return {};
				if (!a_args[a_key].is_string())
					throw ToolError(400, std::format("'{}' must be a string", a_key));
				return a_args[a_key].get<std::string>();
			};
			const std::string action = text("action");
			const std::string formId = text("formId");
			if (action != "listIdles" && action != "playIdle" && action != "stopIdle" && action != "startLocomotion" && action != "stopLocomotion" && action != "status" && action != "setNode")
				throw ToolError(400, std::format("unknown action '{}' (listIdles|playIdle|stopIdle|startLocomotion|stopLocomotion|status|setNode)", action));
			if (formId.empty())
				throw ToolError(400, "'formId' (the NPC reference) is required");
			const bool freezeAi = BooleanArgument(a_args, "freezeAi", false);
			const bool loop = BooleanArgument(a_args, "loop", false);

			std::string          idleArg;
			std::int64_t         repeatMs = ActorIdleLogic::kDefaultRepeatMs;
			std::size_t          limit = 200;
			std::string          filter;
			ActorIdleLogic::Gait gait;
			std::string          nodeName;
			bool                 culled = false;
			if (action == "playIdle") {
				idleArg = text("idle");
				if (idleArg.empty())
					throw ToolError(400, "'idle' (EditorID or FormID) is required for playIdle");
				if (loop && freezeAi)
					throw ToolError(400, "'freezeAi' cannot be combined with 'loop': a frozen NPC cannot replay its idle");
				const auto gap = ActorIdleLogic::ParseRepeatMs(a_args.contains("repeatMs") ? a_args["repeatMs"] : json(nullptr));
				if (!gap)
					throw ToolError(400, "'repeatMs' must be an integer 250..60000");
				repeatMs = *gap;
			} else if (action == "startLocomotion") {
				std::string error;
				auto        parsed = ActorIdleLogic::ParseGait(a_args, error);
				if (!parsed)
					throw ToolError(400, error);
				gait = std::move(*parsed);
			} else if (action == "setNode") {
				nodeName = text("name");
				if (nodeName.empty())
					throw ToolError(400, "'name' (the node to hide or show) is required for setNode");
				if (!a_args.contains("culled") || !a_args["culled"].is_boolean())
					throw ToolError(400, "setNode needs a property to set: 'culled' (boolean)");
				culled = a_args["culled"].get<bool>();
			} else if (action == "listIdles") {
				filter = text("filter");
				if (a_args.contains("limit")) {
					if (!a_args["limit"].is_number_integer() || a_args["limit"].get<std::int64_t>() <= 0)
						throw ToolError(400, "'limit' must be an integer > 0");
					limit = static_cast<std::size_t>(a_args["limit"].get<std::int64_t>());
				}
			}

			return MainThread::RunAndWait([=]() -> json {
				auto* form = LookupFormArg(formId);
				auto* ref = form ? form->AsReference() : nullptr;
				auto* npc = ref ? ref->As<RE::Actor>() : nullptr;
				if (!npc)
					throw ToolError(404, std::format("'{}' is not a placed actor reference", formId));
				if (action == "listIdles")
					return ActorIdle::List(npc, filter, limit);
				if (action == "stopIdle")
					return ActorIdle::Stop(npc, freezeAi);
				if (action == "startLocomotion")
					return ActorIdle::StartLocomotion(npc, gait);
				if (action == "stopLocomotion")
					return ActorIdle::StopLocomotion(npc);
				if (action == "status")
					return ActorIdle::Status(npc);
				if (action == "setNode") {
					auto* root = npc->Get3D();
					if (!root)
						throw ToolError(409, "the actor has no loaded 3D");
					auto* node = root->GetObjectByName(nodeName);
					if (!node)
						return json{ { "found", false }, { "name", nodeName } };
					const bool previous = node->GetAppCulled();
					node->SetAppCulled(culled);
					return json{ { "found", true }, { "name", nodeName }, { "previous", json{ { "culled", previous } } }, { "culled", culled } };
				}
				auto* idleForm = LookupFormArg(idleArg);
				auto* idle = idleForm ? idleForm->As<RE::TESIdleForm>() : nullptr;
				if (!idle)
					throw ToolError(404, std::format("'{}' is not an idle", idleArg));
				return ActorIdle::Play(npc, idle, loop, repeatMs, freezeAi);
			});
		});

		ToolDescriptor forms;
		forms.name = "forms";
		forms.readOnly = true;
		forms.description =
			"Find loaded forms. 'find' (param 'formType': Armor | ArmorAddon | HeadPart | Idle | NPC | Weapon | Misc) lists "
			"the forms of that type, ordered by FormID, filtered by any of 'name' (substring of the name or EditorID), "
			"'model' (substring of any model path: a head part's, or an armor's addons'), 'plugin' (substring of the "
			"plugin the form comes from), 'slot' (Armor/ArmorAddon: a biped slot number 30..61 that must be set) and "
			"'headPartType' (HeadPart: Misc | Face | Eyes | Hair | FacialHair | Scar | Eyebrows); 'limit' (default 50, "
			"max 500) and 'offset' page the result, which is { total, offset, returned, truncated, forms }. Every form "
			"carries { formId, formType, plugin, localId, editorId, name }: plugin and localId are what "
			"Game.GetFormFromFile takes, since the load-order index in formId differs between runtimes and saves. "
			"A HeadPart adds { headPartType, sex, playable, extraPart, model, extraParts, validRaces (EditorIDs) }; an Armor adds "
			"{ slotMask, slots, addons:[{ ..., slotMask, slots, maleModel, femaleModel }] }; an ArmorAddon adds its "
			"slots and both models. 'headParts' (param 'formId' of an actor reference) returns the head parts on that "
			"actor's base record, described as above, with sharedBase:true when the base is shared by every clone of "
			"it (so a head part change on one changes all). 'describe' (param 'formId', any form) returns that form as "
			"'find' describes it plus pluginInfo, the header of the plugin it comes from { name, author, description, "
			"version, recordCount, masters, master, light }; an Idle also carries { animFile, animEvent, loopMin, loopMax, "
			"replayDelay, noAttacking, blocking, parent, previous } and animation, the clip its event plays: an "
			"idle names a behavior graph (usually Actors/Character/Behaviors/0_Master.hkx), so devbench reads the graph "
			"and the behavior files it references from the game's archives and finds the clip named for the event "
			"(event IdleCiceroDance1 plays clip CiceroDance1; a prefix such as MT_ or Tor_ is tolerated), then reads that "
			"clip's file, giving { source:'behavior', behavior, clip, animationName, match (exact | noIdlePrefix | suffix | "
			"contains, weakest last), candidates, found, resolvedPath, bytes, className, durationSeconds (the clip's "
			"length), transformTracks, floatTracks }. The match is by name and does not follow the graph's transitions, so "
			"treat suffix and contains matches as likely, not certain; an event no clip is named for gives found:false with "
			"a note. An idle whose file is itself an animation reports that file directly (source:'file'). 'plugins' (optional 'filter' over name, author and "
			"description, 'limit', 'offset') lists the loaded plugins, full then light, each with that header and its "
			"load-order index. 'asset' (param 'path', relative to Data/Meshes or to Data) reads a game file from the "
			"archives or loose files and reports { path, found, resolvedPath, bytes } and, for a Havok animation, its "
			"className, durationSeconds and track counts.";
		forms.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "find", "headParts", "describe", "plugins", "asset" }) }, { "description", "find | headParts | describe | plugins | asset" } } },
								{ "formType", json{ { "type", "string" }, { "description", "find: Armor | ArmorAddon | HeadPart | Idle | NPC | Weapon | Misc" } } },
								{ "type", json{ { "type", "string" }, { "description", "alias for formType" } } },
								{ "name", json{ { "type", "string" }, { "description", "find: case-insensitive substring of the name or EditorID; plugins: of the plugin name, author or description (see filter)" } } },
								{ "model", json{ { "type", "string" }, { "description", "find: case-insensitive substring of any model path (Armor, ArmorAddon, HeadPart)" } } },
								{ "plugin", json{ { "type", "string" }, { "description", "find: case-insensitive substring of the plugin the form comes from" } } },
								{ "slot", json{ { "type", "integer" }, { "description", "find: Armor/ArmorAddon: a biped slot number 30..61 that must be set (31 hair, 30 head, 41 long hair)" } } },
								{ "headPartType", json{ { "type", "string" }, { "description", "find: HeadPart: Misc | Face | Eyes | Hair | FacialHair | Scar | Eyebrows" } } },
								{ "limit", json{ { "type", "integer" }, { "description", "find: most forms to return (default 50, max 500)" } } },
								{ "offset", json{ { "type", "integer" }, { "description", "find: forms to skip (default 0)" } } },
								{ "formId", json{ { "type", "string" }, { "description", "headParts: the actor reference; describe: any form (FormID like 0xFF000D62, or EditorID)" } } },
								{ "filter", json{ { "type", "string" }, { "description", "plugins: case-insensitive substring of the plugin name, author or description" } } },
								{ "path", json{ { "type", "string" }, { "description", "asset: a game file path, relative to Data/Meshes or to Data (e.g. Actors/Character/Animations/Foo.hkx)" } } },
							} },
			{ "required", json::array({ "action" }) },
		};
		a_registry.Register(std::move(forms), [](const json& a_args, const ToolContext&) -> json {
			const std::string action = a_args.value("action", std::string{});
			if (action != "find" && action != "headParts" && action != "describe" && action != "plugins" && action != "asset")
				throw ToolError(400, std::format("unknown action '{}' (find|headParts|describe|plugins|asset)", action));

			auto text = [&](const char* a_key) -> std::string {
				if (!a_args.contains(a_key))
					return {};
				if (!a_args[a_key].is_string())
					throw ToolError(400, std::format("'{}' must be a string", a_key));
				return a_args[a_key].get<std::string>();
			};
			auto count = [&](const char* a_key, std::size_t a_default, std::size_t a_min, std::size_t a_max) -> std::size_t {
				if (!a_args.contains(a_key))
					return a_default;
				const auto& v = a_args[a_key];
				if (!v.is_number_integer() || v.get<std::int64_t>() < static_cast<std::int64_t>(a_min) || v.get<std::int64_t>() > static_cast<std::int64_t>(a_max))
					throw ToolError(400, std::format("'{}' must be an integer {}..{}", a_key, a_min, a_max));
				return static_cast<std::size_t>(v.get<std::int64_t>());
			};

			if (action == "plugins") {
				const std::string filter = text("filter");
				const auto        limit = count("limit", FormSearchLogic::kDefaultLimit, 1, FormSearchLogic::kMaxLimit);
				const auto        offset = count("offset", 0, 0, 1000000);
				return MainThread::RunAndWait([=]() -> json { return AssetInfo::Plugins(filter, limit, offset); }, std::chrono::milliseconds(30000));
			}

			if (action == "asset") {
				const std::string path = text("path");
				if (path.empty())
					throw ToolError(400, "'path' (a game file path, relative to Data or to Data/Meshes) is required for asset");
				return MainThread::RunAndWait([path]() -> json { return AssetInfo::Animation(path); }, std::chrono::milliseconds(30000));
			}

			if (action == "describe") {
				const std::string formId = text("formId");
				if (formId.empty())
					throw ToolError(400, "'formId' (any form) is required for describe");
				return MainThread::RunAndWait([formId]() -> json {
					auto* form = LookupFormArg(formId);
					if (!form)
						throw ToolError(404, std::format("'{}' is not a loaded form", formId));
					return FormSearch::DescribeForm(form);
				},
					std::chrono::milliseconds(15000));
			}

			if (action == "headParts") {
				const std::string formId = text("formId");
				if (formId.empty())
					throw ToolError(400, "'formId' (an actor reference) is required for headParts");
				return MainThread::RunAndWait([formId]() -> json {
					auto* form = LookupFormArg(formId);
					auto* ref = form ? form->AsReference() : nullptr;
					auto* npc = ref ? ref->As<RE::Actor>() : nullptr;
					if (!npc)
						throw ToolError(404, std::format("'{}' is not a placed actor reference", formId));
					return FormSearch::HeadPartsOf(npc);
				});
			}

			FormSearch::Query query;
			query.formType = text("formType");
			if (query.formType.empty())
				query.formType = text("type");
			if (query.formType.empty())
				throw ToolError(400, std::format("'formType' is required for find ({})", FormSearch::SupportedTypes()));
			query.name = text("name");
			query.model = text("model");
			query.plugin = text("plugin");
			query.limit = count("limit", FormSearchLogic::kDefaultLimit, 1, FormSearchLogic::kMaxLimit);
			query.offset = count("offset", 0, 0, 1000000);
			if (a_args.contains("slot")) {
				const auto& v = a_args["slot"];
				const auto  mask = v.is_number_integer() ? FormSearchLogic::MaskForSlot(static_cast<int>(v.get<std::int64_t>())) : std::nullopt;
				if (!mask)
					throw ToolError(400, "'slot' must be an integer 30..61");
				query.slotMask = *mask;
			}
			if (a_args.contains("headPartType")) {
				const std::string type = text("headPartType");
				const auto        parsed = FormSearchLogic::ParseHeadPartType(type);
				if (!parsed)
					throw ToolError(400, std::format("unknown headPartType '{}' (Misc | Face | Eyes | Hair | FacialHair | Scar | Eyebrows)", type));
				query.headPartType = *parsed;
			}
			return MainThread::RunAndWait([query]() -> json { return FormSearch::Find(query); }, std::chrono::milliseconds(30000));
		});

		ToolDescriptor camera;
		camera.name = "camera";
		camera.description =
			"Read or set the player camera. action='get' (default) returns { pov, freeCam, camX, "
			"camY, camZ, camPitch, camYaw, camAngles, stateId, freeCamBackend, freeCamOwned, showMenus, worldFov, orbit } (plus thirdPersonState: heading, zoom "
			"and offsets, while in third person) read live on the main thread, where pov is first | "
			"third | vanity | other. stateId is the runtime-specific CameraState value; interpret it "
			"with freeCamBackend. showMenus is what the console's tm toggles; worldFov is the world field of view in degrees. action='setPov' applies a switch (param 'pov': first | third "
			"| vanity) on the main thread and returns { pov: <applied>, requestedPov } read back "
			"the same tick — Skyrim's idle-vanity timer can still override it a few ticks later "
			"while the player is stationary, so poll action='get' if you need certainty after "
			"idling. action='freecam' (param 'on', default true) enables or disables free camera on "
			"either runtime: activation and restoration complete before return (queued=false) and "
			"read back the same tick, without changing freeze time. freeCamBackend reports which "
			"mechanism is in play: VR ('vr-state') hand-drives the transition, since the engine's "
			"own toggle never installs free-cam as the current state on VR 1.4.15; flat ('engine') "
			"uses the engine's own toggle, which enters and restores correctly there. "
			"action='drive' (params 'x','y','z','pitch','yaw', all default 0) "
			"sets the free camera's world transform — requires free-cam mode already on. "
			"pitch/yaw are native free-camera angles in radians on both runtimes, writing "
			"FreeCameraState::rotation directly; yaw increases clockwise from +Y (north) and the view "
			"direction is (sin yaw, cos yaw) at pitch 0, the same sense as a reference's heading in "
			"inspect refs rotation[2] (observed on AE 1.7.104 and VR 1.4.15; VR reports a negative yaw as the equivalent angle plus 2 pi). Completes its field writes before "
			"return, so allow a rendered frame before capture. "
			"While devbench owns the free camera, get reports camPitch/camYaw as exactly those native "
			"angles (camAngles='freeCameraState'); otherwise they are generic XYZ Euler angles of the "
			"camera's world rotation (camAngles='worldEuler'), which can differ in sign and branch "
			"from the direction the camera renders and should not be used to verify a pose. "
			"action='orbit' (params yawDeg default 180, pitchDeg, zoom, right, up; on=false stops) holds the gameplay "
			"third-person camera round the player on every camera update, with the player's facing held for the orbit - no "
			"free camera, so gameplay input keeps reaching the player (a held mouseLeft keeps charging a spell, for example). "
			"It is refused (409) while the free camera is on, during a load, or when requested before a load / new game. "
			"It ends - writing back the heading, tilt, zoom and offsets it overwrote - on on=false, when the camera leaves "
			"third person (any POV switch), on freecam on or setPov (both answer orbitEnded), and is dropped without "
			"restoring on load / new game. get reports orbit { on, applied, requested, lastEnd, session, revision }. "
			"Not available on VR yet (501). "
			"enable, disable, and drive all reject an active free camera owned elsewhere; "
			"freeCamOwned reports devbench's own ownership. "
			"On VR, after failed pre-load restoration, freecam off retries recovery using the "
			"loaded scene's normal VR state; unavailable or rejected recovery returns HTTP 500. "
			"Recordings capture the POV per sample and replay restores it via this tool, since "
			"what is rendered (and benchmarked) differs by POV. A recording also captures the "
			"camera's own world transform per sample, on whichever runtime recorded it; "
			"record{action:'replay'} drives it exactly via this tool's freecam+drive instead of "
			"setPov, since head-look is a degree of freedom setpos+setPov can't reproduce, on "
			"either runtime. Devbench's own replay always owns and releases the free camera itself "
			"for that duration. "
			"action='frame' (param 'formId' of a placed reference; optional 'side' front (default) | back | left | right | top | "
			"bottom, 'aroundDeg', 'distance', 'distanceScale', 'eyeHeight', 'pitchDeg') drives the free camera, which must already "
			"be on, to look at that reference from one side and returns { side, target, pose: { x, y, z, pitch, yaw } }. front, "
			"back, left and right are relative to the reference's own heading (inspect refs rotation[2]) with right on its clockwise "
			"side; top looks straight down with the image's up being its front, bottom straight up. The camera sits 1.4 x the "
			"reference's height away (distanceScale scales that, distance sets units) at eyeHeight (default 0.85) of its height; "
			"aroundDeg replaces the side's horizontal angle. Heading and bounds come from the reference, so it suits actors and "
			"placed objects; one without bounds is framed as a 128-unit-tall target.";
		camera.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "get", "setPov", "freecam", "drive", "orbit", "frame" }) }, { "description", "get (default) | setPov | freecam | drive | orbit | frame" } } },
								{ "yawDeg", json{ { "type", "number" }, { "description", "orbit: degrees round the player (0 behind, 180 in front; default 180)" } } },
								{ "pitchDeg", json{ { "type", "number" }, { "minimum", -89 }, { "maximum", 89 }, { "description", "orbit: tilt in degrees, positive looks down (omit to leave it); frame: camera tilt, positive looks down (default 0; top and bottom use +-89)" } } },
								{ "formId", json{ { "type", "string" }, { "description", "frame: the placed reference to look at (FormID, EditorID or bare hex FormID)" } } },
								{ "side", json{ { "type", "string" }, { "enum", json::array({ "front", "back", "left", "right", "top", "bottom" }) }, { "description", "frame: which side to look from (default front); front/back/left/right are relative to the reference's heading" } } },
								{ "aroundDeg", json{ { "type", "number" }, { "description", "frame: degrees clockwise from the reference's front, replacing the side's horizontal angle" } } },
								{ "distance", json{ { "type", "number" }, { "exclusiveMinimum", 0 }, { "maximum", CameraFrame::kMaxDistance }, { "description", "frame: camera distance in world units (default 1.4 x the reference's height)" } } },
								{ "distanceScale", json{ { "type", "number" }, { "exclusiveMinimum", 0 }, { "maximum", CameraFrame::kMaxDistanceScale }, { "description", "frame: multiplier on the default distance (default 1)" } } },
								{ "eyeHeight", json{ { "type", "number" }, { "minimum", 0 }, { "maximum", CameraFrame::kMaxEyeFraction }, { "description", "frame: camera height as a fraction of the reference's height (default 0.85)" } } },
								{ "zoom", json{ { "type", "number" }, { "minimum", -1 }, { "maximum", 1 }, { "description", "orbit: the game's third-person zoom offset (omit to keep it)" } } },
								{ "right", json{ { "type", "number" }, { "description", "orbit: camera offset to the side in units (with up; omit both to keep the game's own)" } } },
								{ "up", json{ { "type", "number" }, { "description", "orbit: camera offset up in units" } } },
								{ "pov", json{ { "type", "string" }, { "enum", json::array({ "first", "third", "vanity" }) }, { "description", "setPov: target point of view" } } },
								{ "on", json{ { "type", "boolean" }, { "description", "freecam: enable (default) or disable free-camera mode" } } },
								{ "x", json{ { "type", "number" }, { "description", "drive: world X (requires free-cam mode)" } } },
								{ "y", json{ { "type", "number" }, { "description", "drive: world Y (requires free-cam mode)" } } },
								{ "z", json{ { "type", "number" }, { "description", "drive: world Z (requires free-cam mode)" } } },
								{ "pitch", json{ { "type", "number" }, { "description", "drive: native free-cam pitch in radians (FreeCameraState::rotation.x)" } } },
								{ "yaw", json{ { "type", "number" }, { "description", "drive: native free-cam yaw in radians (FreeCameraState::rotation.y), clockwise from +Y; 0 looks along +Y" } } },
							} },
		};
		a_registry.Register(std::move(camera), &CameraHandler);

		// inspect/menu/capture are rebuilt (not frozen) so registered mod kinds/menus/providers
		// show in tools/list.
		a_registry.Register(BuildInspectDescriptor(), &InspectHandler);
		a_registry.Register(BuildMenuDescriptor(), &MenuHandler);
		a_registry.Register(Capture::BuildCaptureDescriptor(), &Capture::Handle);
		a_registry.Register(Gfx::BuildDescriptor(), &Gfx::Handle);
		a_registry.Register(Probe::BuildDescriptor(), &Probe::Handle);
		a_registry.Register(Map::BuildDescriptor(), &Map::Handle);
		AnimEvents::Register(a_registry, a_events);

		// When a mod registers a kind/menu/provider, rebuild that base tool's descriptor so the new
		// key is discoverable on the first call (the registry's registration path re-registers it
		// with the adapters and fires tools/list_changed). Captures the registry by pointer — it
		// outlives this function (owned by the Server).
		ToolExtensions::SetChangeListener([reg = &a_registry](const std::string& a_baseTool) {
			const auto base = ToLower(a_baseTool);
			if (base == "inspect") {
				if (ToolExtensions::Find("inspect", "draws"))
					DrawStats::StandDown();
				reg->Register(BuildInspectDescriptor(), &InspectHandler);
			} else if (base == "menu")
				reg->Register(BuildMenuDescriptor(), &MenuHandler);
			else if (base == "capture")
				reg->Register(Capture::BuildCaptureDescriptor(), &Capture::Handle);
		});

		ToolDescriptor papyrus;
		papyrus.name = "papyrus";
		papyrus.description =
			"Inspect the live Papyrus surface and invoke global functions, returning the value. "
			"action='list' returns loaded script class names { total, returned, truncated, scripts } "
			"(optional 'filter' substring, 'limit' default 200). 'describe' takes a 'script' (class "
			"name) and returns its { globalFunctions, memberFunctions, properties }, each function "
			"with params + returnType — use it to discover what 'call' can invoke. 'call' runs a "
			"function via the VM: 'script' + 'function' (+ optional 'args' array, 'timeoutMs' "
			"default 3000) and returns { called, returned, returnedType }. Omitted trailing optional "
			"args are filled from a table of known Papyrus defaults (PlaceAtMe aiCount=1, MoveTo "
			"abMatchRotation=true, ...) when script, function, position, name and type all match; "
			"any other omitted arg refuses the call (400, nothing runs) unless 'fillNeutral':true, "
			"which sends None/0/false/\"\" instead. Fills are listed under 'filledArgs' (source "
			"table|neutral) with a 'warning' for any neutral guess. A 504 says whether the call was "
			"already dispatched (it may still run). "
			"Unlike console 'cgf', "
			"this hands the return value back (e.g. Utility.GetCurrentGameTime → a Float). Pass "
			"'self' to call a MEMBER function on a target: { \"form\": \"0x14 | EditorID\" } targets "
			"any form, or \"selected\" uses the console/crosshair ref (set via prid); without 'self' "
			"only global/native functions are callable. args and returns support bool/number/string, "
			"{ \"form\": … } (a form return resolves to { formId, formType, editorId, name }), "
			"arrays of scalars, and null for None (object and array params).";
		papyrus.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "list", "describe", "call" }) }, { "description", "list | describe | call" } } },
								{ "script", json{ { "type", "string" }, { "description", "describe/call: the Papyrus script class name, e.g. Utility, Game, Actor" } } },
								{ "function", json{ { "type", "string" }, { "description", "call: the function name, e.g. GetCurrentGameTime or GetActorValue" } } },
								{ "self", json{ { "description", "call: target a member function — { \"form\": \"0x14 | EditorID\" } or \"selected\" (console/crosshair ref). Omit for global/native functions." } } },
								{ "args", json{ { "type", "array" }, { "description", "call: arguments; each a bool/number/string, { \"form\": \"0x14 | EditorID\" }, an array of scalars, or null for None (object and array params)" } } },
								{ "filter", json{ { "type", "string" }, { "description", "list: case-insensitive substring to match class names" } } },
								{ "limit", json{ { "type", "integer" }, { "description", "list: max class names to return (default 200)" } } },
								{ "timeoutMs", json{ { "type", "integer" }, { "description", "call: ms to wait for the result before 504 (default 3000)" } } },
								{ "fillNeutral", json{ { "type", "boolean" }, { "description", "call: send None/0/false/\"\" for omitted args the defaults table does not know, instead of refusing the call (default false)" } } },
							} },
		};
		a_registry.Register(std::move(papyrus), &Papyrus::Handle);

		ToolDescriptor scenario;
		scenario.name = "scenario";
		scenario.description =
			"Run a timed sequence of steps server-side (reproducible tests/benchmarks) and "
			"return a per-step transcript. action='run' (default, requires 'steps'). Each step is "
			"one of: "
			"{\"tool\":\"<name>\",\"args\":{…}} dispatch any registered tool (e.g. console, game); "
			"{\"wait\":<ms>} fixed pacing; "
			"{\"waitFor\":<event>,…} block on a Skyrim EVENT — string shorthand "
			"(\"postLoadGame\"/\"saveGame\"/\"newGame\"/\"preLoadGame\"/\"dataLoaded\"/\"deleteGame\", or "
			"\"menuOpened\"/\"menuClosed\" with a \"name\"), or {\"topic\":\"…\",\"match\":{…}}; "
			"{\"waitUntil\":\"playerLoaded\"|\"noModal\"|\"noMenu\"|\"noBlockingMenu\"|\"weaponDrawn\"|"
			"\"castingArtLeft\"|\"castingArtRight\"|\"handsReady\"} poll live state (handsReady: weapon settled drawn "
			"and every spell hand finished its art attach sequence; not proof a rendered frame shows the art — "
			"wait on it after EquipSpell + DrawWeapon "
			"before a capture). "
			"PREFER waitFor over a fixed wait — e.g. wait for postLoadGame to know a load truly "
			"finished (its data says `loaded`: false when the load failed). Optional: repeat (≤1000), continueOnError, async. By default action='run' "
			"BLOCKS the request for the run's duration and returns the transcript directly — the "
			"primary use is asserting against that return value in the same call. Pass async=true "
			"to instead get {queued:true, runId, steps} immediately and poll "
			"action='status'+runId (returns {done:false} while running, or {done:true, ok, "
			"result} / {done:true, ok:false, error} once finished — runId is shared with "
			"record{action:'replay'}, so either tool's status action resolves either tool's "
			"runId). Publishes scenario.started/scenario.step/scenario.finished events (index/"
			"total/kind/tool on each step) in both modes — poll GET /api/events to follow a run; "
			"if the game wedges mid-run, the last scenario.step names the culprit step.";
		scenario.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "run", "status", "list" }) }, { "description", "run (default, requires 'steps') | status (requires 'runId') | list (retained run ids and their state)" } } },
								{ "steps", json{ { "type", "array" }, { "description", "run: ordered steps; each is one of tool/wait/waitFor/waitUntil (see description)" }, { "items", json{ { "type", "object" } } } } },
								{ "repeat", json{ { "type", "integer" }, { "description", "run: run the whole step list N times (default 1, max 1000)" } } },
								{ "continueOnError", json{ { "type", "boolean" }, { "description", "run: keep going after a failed/timed-out step instead of aborting (default false)" } } },
								{ "async", json{ { "type", "boolean" }, { "description", "run: return {queued:true, runId} immediately and run in the background (default false); true does not block" } } },
								{ "runId", json{ { "type", "integer" }, { "description", "status: poll an async run started earlier (from run's 'runId')" } } },
								{ "verbose", json{ { "type", "boolean" }, { "description", "status: return every step's result (default: a step count plus the failed steps)" } } },
								{ "from", json{ { "type", "integer" }, { "description", "status: first step of a slice of the transcript" } } },
								{ "limit", json{ { "type", "integer" }, { "description", "status: size of that slice (default 20)" } } },
							} },
		};
		a_registry.Register(std::move(scenario),
			[&a_registry, &a_events](const json& a_args, const ToolContext& a_ctx) -> json {
				const std::string action = a_args.value("action", std::string("run"));
				if (action == "status") {
					if (!a_args.contains("runId"))
						throw ToolError(400, "action='status' requires 'runId'");
					const uint64_t runId = ParseRunId(a_args);
					if (auto st = RunRegistry::Get().Status(runId))
						return RunStatusLogic::Compact(*st, a_args);
					throw ToolError(404, std::format("unknown scenario runId {}", runId));
				}
				if (action == "list")
					return json{ { "runs", RunRegistry::Get().List() } };
				if (action != "run")
					throw ToolError(400, std::format("unknown action '{}' (run|status|list)", action));
				if (!a_args.contains("steps") || !a_args["steps"].is_array())
					throw ToolError(400, "action='run' requires a 'steps' array");

				uint64_t runId = a_args.value("runId", static_cast<uint64_t>(0));
				if (!runId)
					runId = RunRegistry::Get().NextId();
				json argsWithId = a_args;
				argsWithId["runId"] = runId;
				const size_t numSteps = argsWithId["steps"].size();

				// scenario.started/finished bracket EVERY exit path (thrown or not) in both sync
				// and async modes, so a poller waiting on the event can never hang.
				auto runScenario = [&a_registry, &a_events, a_ctx, argsWithId, runId]() -> json {
					a_events.Publish("scenario.started", json{ { "runId", runId }, { "steps", argsWithId["steps"].size() }, { "repeat", argsWithId.value("repeat", 1) } });
					json result;
					try {
						result = ScenarioHandler(argsWithId, a_ctx, a_registry, a_events);
					} catch (const std::exception& e) {
						a_events.Publish("scenario.finished", json{ { "runId", runId }, { "ok", false }, { "error", e.what() } });
						throw;
					}
					a_events.Publish("scenario.finished", json{ { "runId", runId }, { "ok", result.value("ok", false) }, { "stepsRun", result.value("stepsRun", 0) } });
					return result;
				};

				if (!a_args.value("async", false))
					return runScenario();

				RunRegistry::Get().Start(runId);
				try {
					std::thread([runScenario, runId]() {
						try {
							RunRegistry::Get().Finish(runId, runScenario());
						} catch (const std::exception& e) {
							RunRegistry::Get().Fail(runId, e.what());
						}
					}).detach();
				} catch (const std::exception& e) {
					RunRegistry::Get().Fail(runId, e.what());
					a_events.Publish("scenario.finished", json{ { "runId", runId }, { "ok", false },
															  { "error", "could not start asynchronous scenario worker" } });
					throw ToolError(500, std::format("could not start asynchronous scenario worker: {}", e.what()));
				}
				return json{ { "queued", true }, { "runId", runId }, { "steps", numSteps } };
			});

		ToolDescriptor record;
		record.name = "record";
		record.description =
			"Capture a manual play-through as a versioned activity trace and replayable scenario. "
			"action='start' begins sampling the player pose (x/y/z/angleZ/angleX + camera pos + POV "
			"+ game frame + VR HMD/left-wand/right-wand world transforms) every "
			"intervalMs (default from config recordIntervalMs, range 10..1800000) on a background thread "
			"while the Skyrim BSInputDeviceManager sink records every normalized keyboard, mouse, "
			"gamepad, and VR-controller event plus menu and lifecycle transitions on the same "
			"monotonic clock. The activity contract and exact replay support are returned by start "
			"and stored in meta.activityCapture; activityEvents preserves unsupported events rather "
			"than approximating them. The sampling thread also captures a one-time scene manifest "
			"(worldspace/cell, time of day, weather, anchor pose, and the entryPoint — the save "
			"loaded or coc'd to reach the scene, or 'unknown'). Normally a game must be loaded; "
			"allowNoPlayer=true explicitly permits capture from the main menu/new-game flow and "
			"stores the first subsequently loaded player scene separately. "
			"'checkpoint' marks THIS moment (while recording is active) as a screenshot checkpoint "
			"— requires 'id' (unique this recording); optional excludeUi (default true). Mirrors "
			"'stop' capturing the trajectory: no manual JSON editing needed. Carries no golden/"
			"threshold — those are supplied later, per-checkpoint, on replay's 'goldens' arg, since "
			"a golden reference doesn't exist yet at mark-time. 'stop' "
			"writes the trajectory to Data/SKSE/Plugins/devbench/recordings/recording_<stamp>.json "
			"and returns its path + meta (meta.checkpoints holds any marked via 'checkpoint'). "
			"'status' reports recording/sampleCount/intervalMs/checkpointCount/activityCounts. "
			"'replay' runs a recording file ('path'): with restoreScene=true it re-establishes "
			"the entryPoint and waits for the player before the trajectory, so the run reproduces "
			"the recorded scene (interiors coc the cell; exterior entries use cow with the "
			"recorded worldspace + anchor grid cell — exterior editor ids are not unique and a "
			"raw exterior coc can wedge the engine); otherwise it teleports along "
			"the path in the current scene. Emits record.started / record.stopped and "
			"replay.started / replay.finished markers, plus scenario.step progress events. The "
			"recipe's coupling tier (meta.coupling) is the producer's signal for how tightly the "
			"start must be reproduced; a consumer can override it — 'coupling' forces a looser tier "
			"('worldspace' skips the restore) and 'force' turns a scene mismatch from an abort into a "
			"reported warning, to run a recipe generally accepting it may not reproduce. replay is "
			"ASYNC BY DEFAULT — mirroring game{action:'load'} — and returns {queued:true, runId, steps, "
			"estMs} immediately; poll completion via record{action:'status', runId} (returns {done, ok, "
			"result} once finished, {done:false} while running) or watch replay.started / "
			"replay.finished on GET /api/events (both carry runId; the runId space is shared with "
			"scenario, so a replay's runId also resolves via scenario{action:'status'}). Pass "
			"async:false to block the request for the run's duration and get the result object "
			"directly. On VR, OpenVR HMD/controller poses and complete controller packet/button/touch/axis "
			"state are sampled even before a player exists. replayInputs=true (default) starts one atomic "
			"HMD+left+right tracked-set sequence and interleaves keyboard transitions on the same recording "
			"clock. Legacy recording-3 files without exact controller packets are upgraded from their "
			"wand-indexed normalized events using previous-pose hold; the replay report identifies fallback "
			"or unsupported events. Mouse/gamepad/menu/lifecycle events remain observational and explicitly "
			"reported rather than silently approximated. Set replayInputs=false for pose-only behavior. "
			"If the recording has meta.checkpoints, each expands into a `capture` step "
			"at the point in the trajectory its atMs was recorded, tagged with 'variant' for "
			"correlation (default 'default') — see the `capture` tool. Pass "
			"captureCheckpoints:false to replay the same recording as a plain trajectory-only run "
			"instead — checkpoints are skipped entirely (no capture provider required, nothing "
			"captured), so one recording can serve as both a general tour and a visual-review run "
			"depending on the call. budgetSnapshots:true adds an inspect kind=budget scope=cell step after each checkpoint's capture, labelled "
			"budget:<checkpointId>, listing the budgetTop (default 10) costliest references. Pass 'goldens' to also get "
			"an inline SSIM verdict per checkpoint: {\"<checkpointId>\": {golden, threshold?, "
			"regions?}}; a checkpoint with no matching entry is captured but not scored. The "
			"result's top-level 'checkpoints' array rolls up every capture step into "
			"{id, ok, path, inconclusive, inconclusiveReason?, ssim?, threshold?, passed?} — read "
			"this instead of filtering the (often much larger) 'results' step transcript yourself."
			" Only one replay runs at a time: starting another while one is in flight is refused with 409 naming the active runId. "
			"'start' with 'nodes' (names, at most 16) and optional 'nodesFormId' (default the player) also records those nodes' world transforms "
			"(translate, 3x3 rotation, scale) once per presented frame on the main thread, each stamped with the engine frame counter that recordings and capture "
			"manifests carry, and 'stop' writes them beside the recording as recording_<stamp>.nodes.ndjson (a header line, then one line per frame; a node "
			"that is absent on a frame is null) and reports { nodeFrames:{ path, frames, nodes, truncated } }; 'status' reports nodeFrames while sampling. "
			"Pass 'timeScale' (0.1..3.0, up to 10.0 with 'allowHigh':true) to replay the whole run that many times "
			"faster — the trajectory is paced in GAME time, so the run keeps its shape and a mid-run change is absorbed; "
			"the setup/restore phase before the trajectory (coc/cow + settle) always runs at normal speed, since a load "
			"screen isn't sped up by this and its settle physics stay predictable; the scale is restored when the run "
			"ends, and the result reports goldensEligible plus timeScaleChanges[] (a scaled run is not comparable to a "
			"golden, which is reported rather than refused). 'start' is refused (409) while the game is running at a "
			"scale other than 1, and both 'start' and 'replay' can override that with allowTimeScale:true.";
		record.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "start", "stop", "status", "replay", "checkpoint" }) }, { "description", "start | stop | status | replay | checkpoint" } } },
								{ "nodes", json{ { "type", "array" }, { "items", json{ { "type", "string" } } }, { "description", "start: names of scene-graph nodes (at most 16, list them with inspect kind=nodes) whose world transform is recorded once per presented frame under 'nodesFormId' until stop" } } },
								{ "nodesFormId", json{ { "type", "string" }, { "description", "start with nodes: the reference whose nodes are sampled (default the player, 0x14)" } } },
								{ "intervalMs", json{ { "type", "integer" }, { "minimum", 10 }, { "maximum", kMaximumVRTrackedDurationMs }, { "description", "start: player-pose and raw-VR-tracking sample period in ms (default = config recordIntervalMs)" } } },
								{ "allowNoPlayer", json{ { "type", "boolean" }, { "description", "start: permit a main-menu/new-game recording before a PlayerCharacter is loaded (default false)" } } },
								{ "correlationId", json{ { "type", "string" }, { "maxLength", 128 }, { "description", "start: caller correlation identifier retained in status and recording metadata" } } },
								{ "id", json{ { "type", "string" }, { "description", "checkpoint: unique id for this checkpoint (required)" } } },
								{ "excludeUi", json{ { "type", "boolean" }, { "description", "checkpoint: request a pre-UI capture source at replay (default true) — see the `capture` tool" } } },
								{ "path", json{ { "type", "string" }, { "description", "replay: recording file to play back (from stop's 'path')" } } },
								{ "restoreScene", json{ { "type", "boolean" }, { "description", "replay: re-establish the recorded entryPoint + wait for load before the trajectory (default false)" } } },
								{ "replayInputs", json{ { "type", "boolean" }, { "description", "replay: run the atomic OpenVR HMD+both-controller stream and interleave keyboard transitions (default true); false replays pose/commands only" } } },
								{ "variant", json{ { "type", "string" }, { "description", "replay: tag for any meta.checkpoints captures, for correlation (default 'default')" } } },
								{ "captureCheckpoints", json{ { "type", "boolean" }, { "description", "replay: expand meta.checkpoints into capture steps (default true) — pass false for a plain trajectory-only replay of a checkpoint-bearing recording (no provider required, nothing captured)" } } },
								{ "budgetSnapshots", json{ { "type", "boolean" }, { "description", "replay: append an inspect kind=budget scope=cell step after each checkpoint's capture (default false)" } } },
								{ "budgetTop", json{ { "type", "integer" }, { "minimum", 0 }, { "maximum", SceneBudgetLogic::kMaxSnapshotRefs }, { "description", "replay with budgetSnapshots: how many of the costliest references each snapshot lists (default 10)" } } },
								{ "goldens", json{ { "type", "object" }, { "description", "replay: per-checkpoint SSIM comparison config, keyed by checkpoint id — {\"<id>\": {golden, threshold?, regions?}} — see the `capture` tool. Never stored in the recording itself; supply it fresh per replay so the same recording can check against different variants' goldens." } } },
								{ "coupling", json{ { "type", "string" }, { "enum", json::array({ "anchored", "cell", "worldspace" }) }, { "description", "replay: override the recipe's coupling tier — run looser than the producer signaled (worldspace skips the scene restore)" } } },
								{ "force", json{ { "type", "boolean" }, { "description", "replay: proceed even if the scene doesn't match the recording — report the mismatch as a warning instead of aborting (default false)" } } },
								{ "closeMenus", json{ { "type", "boolean" }, { "description", "replay: cancel an open MODAL (e.g. the Survival Mode prompt a scene transition can raise) instead of erroring, both at start and at the post-restore menu guard; non-modal gameplay menus still error (default false)" } } },
								{ "async", json{ { "type", "boolean" }, { "description", "replay: return {queued:true, runId} immediately and run in the background (default true); false blocks and returns the result directly" } } },
								{ "interpolate", json{ { "type", "boolean" }, { "description", "replay: drive the player along the recorded path once per engine frame with interpolated position/yaw/pitch on an absolute clock, instead of one teleport per sample. Result carries poseDriver stats; false keeps per-sample teleports (default true)" } } },
								{ "timeScale", json{ { "type", "number" }, { "description", "replay: run the recorded trajectory this many times faster (0.1..3.0, up to 10.0 with allowHigh:true) and restore the previous scale when it ends — the setup/restore phase runs at normal speed regardless. The result reports goldensEligible plus timeScaleChanges[]" } } },
								{ "allowHigh", json{ { "type", "boolean" }, { "description", "replay: permit a timeScale above 3.0, up to 10.0" } } },
								{ "allowTimeScale", json{ { "type", "boolean" }, { "description", "start/replay: proceed while the game's time scale is not 1 (start would record an incomparable run; default false)" } } },
								{ "holdCamera", json{ { "type", "boolean" }, { "description", "replay: hold the free camera so the recording's camera transform drives the view. Default: held, except on VR when the recording's tracked set is injected, where the HMD drives the view. Set it to force either choice." } } },
								{ "runId", json{ { "type", "integer" }, { "description", "status: poll an async replay run started earlier (from replay's 'runId')" } } },
							} },
		};
		a_registry.Register(std::move(record),
			[&a_registry, &a_events](const json& a_args, const ToolContext& a_ctx) {
				const std::string action = a_args.value("action", std::string{});
				// replay assembles a step list (optionally prefixed with scene restore) and runs
				// it through the scenario engine, which needs the registry — hence handled here
				// rather than in Recording::Handle.
				if (action == "replay") {
					const json plan = Recording::BuildReplaySteps(a_args);
					// Immediate 409 if a blocking menu is open at start (except restore plans — the
					// load/coc clears menus, so those defer to the in-trajectory guard step). closeMenus
					// clears a blocking MODAL (cancel, never affirm); a non-modal menu still errors.
					if (!plan.value("restored", false) && !plan.value("allowsInitialMenus", false)) {
						const auto blocking = BlockingMenusAfterClosingModals(a_args.value("closeMenus", false));
						if (!blocking.empty())
							throw ToolError(409, std::format("replay blocked: menu(s) open: [{}] — close them (menu tool) then retry; a modal can be cleared with closeMenus:true", JoinNames(blocking)));
					}
					const json steps = plan.value("steps", json::array());
					long       estMs = 0;  // sum of wait steps ≈ replay duration
					for (const auto& s : steps)
						if (s.contains("wait"))
							estMs += s["wait"].get<long>();
					const uint64_t runId = RunRegistry::Get().NextId();
					if (const uint64_t active = ClaimActiveReplay(runId)) {
						Recording::Notify("devbench: can't replay — a replay is already playing");
						throw ToolError(409, std::format("replay blocked: replay run {} is still in progress — wait for it to finish (poll record{{action:'status', runId:{}}}) before starting another", active, active));
					}
					ActiveReplayClaim claimGuard{ runId };
					const json        activity = plan.value("activity", json::object());
					const std::string inputOwner = plan.value("inputOwner", std::string{});

					// The run's hold on the game's speed — this is what makes a replay finish
					// faster in wall time. Held for the whole run (including the async worker) and
					// restored on any exit path; it also records every scale change issued while the
					// run is open, so a checkpoint capture can declare itself incomparable.
					float replayScale = static_cast<float>(TimeScaleControl::kNormalScale);
					if (const auto scaleArg = a_args.find("timeScale"); scaleArg != a_args.end()) {
						if (!scaleArg->is_number())
							throw ToolError(400, std::format("replay: invalid timeScale '{}' (must be a number)", scaleArg->dump()));
						const auto validation = TimeScaleControl::Validate(scaleArg->get<double>(), false,
							BooleanArgument(a_args, "allowHigh", false));
						if (!validation.accepted)
							throw ToolError(400, std::format("replay: {}", validation.error));
						// A frozen clock never advances the trajectory, so the run would never finish.
						if (validation.value == static_cast<float>(TimeScaleControl::kFreezeScale))
							throw ToolError(400, "replay: 'timeScale' cannot be 0 — a frozen clock never advances the trajectory");
						replayScale = validation.value;
					}
					// Escalation to replayScale happens later, at setupStepCount; reject here too so a
					// doomed run doesn't burn its setup steps first.
					if (replayScale != static_cast<float>(TimeScaleControl::kNormalScale) &&
						!BooleanArgument(a_args, "allowTimeScale", false)) {
						// Same admission mutex TimeScaleControl::Set/Recording::start/Capture::Handle
						// use, so this early check can't race a recording/capture start slipping in
						// between the check and the RunHold constructed below.
						std::lock_guard admissionLock(TimeScaleControl::AdmissionMutex());
						if (Recording::IsActive())
							throw ToolError(409, "replay: a recording is in progress — stop it first, or pass allowTimeScale:true to change the game's speed anyway");
						if (Capture::InFlight())
							throw ToolError(409, "replay: a capture is in flight — retry once it finishes, or pass allowTimeScale:true to change the game's speed anyway");
					}
					// Held at normal speed through setup/settle; escalated to replayScale at
					// setupStepCount once the recorded trajectory starts (see BuildReplaySteps).
					const bool        allowTimeScale = BooleanArgument(a_args, "allowTimeScale", false);
					const std::size_t setupStepCount = plan.value("trajectoryStepCount", static_cast<std::size_t>(0));
					const auto        scaleHold = std::make_shared<TimeScaleControl::RunHold>(
						static_cast<float>(TimeScaleControl::kNormalScale), TimeScaleControl::kDefaultLeaseMs,
						inputOwner.empty() ? std::format("replay:{}", runId) : inputOwner, allowTimeScale);

					Recording::Notify(std::format("devbench: replaying {} steps (~{:.1f}s)", steps.size(), estMs / 1000.0));
					logs::info("devbench: replay starting — {} steps, ~{}ms", steps.size(), estMs);
					a_events.Publish("replay.started", json{ { "runId", runId }, { "steps", steps.size() },
														   { "estMs", estMs }, { "path", a_args.value("path", std::string{}) },
														   { "activity", activity } });

					// Captured by value: a_ctx is request-scoped and this may run on a detached
					// thread past this handler's return; steps/coupling are already independent
					// copies. replay.finished must publish on EVERY exit -- a poller waiting on
					// it would otherwise hang when a step throws.
					const json coupling = plan.value("coupling", json::object());
					const bool interpolate = Recording::WantsPoseDriver(a_args);
					// Held from the trajectory boundary (not scene setup) to any exit; see ReplayHold.
					const std::size_t trajectoryStepCount = plan.value("trajectoryStepCount", static_cast<std::size_t>(0));
					const auto        cameraHold = std::make_shared<FreeCamera::ReplayHold>();
					const bool        holdCamera = ScenarioPolicy::ShouldHoldReplayCamera(activity.value("vrTrackedSet", json::object()), REL::Module::IsVR(),
						a_args.contains("holdCamera") ? std::optional<bool>(BooleanArgument(a_args, "holdCamera", true)) : std::nullopt);
					auto              runReplay = [&a_registry, &a_events, a_ctx, steps, runId, coupling,
													  activity, inputOwner, interpolate, cameraHold, holdCamera,
													  trajectoryStepCount, scaleHold, replayScale,
													  setupStepCount, allowTimeScale]() -> json {
						ActiveReplayClaim activeReplayGuard{ runId };
						const auto        releaseRecordedInput = [&]() -> json {
							if (inputOwner.empty())
								return json{ { "needed", false } };
							ToolContext inputCtx = a_ctx;
							inputCtx.internal = true;
							json results = json::array();
							bool ok = true;
							for (const char* device : { "keyboard", "vrTrackedSet" }) {
								const ToolResult released = a_registry.Invoke("input", json{
																						   { "action", "releaseAll" },
																						   { "device", device },
																						   { "owner", inputOwner },
																					   },
									inputCtx);
								json             item{ { "device", device }, { "ok", released.ok } };
								if (released.ok) {
									item["result"] = released.value;
									const bool semanticFailure =
										(device == std::string_view("keyboard") &&
											released.value.value("failed", json::array()).size() != 0) ||
										(device == std::string_view("vrTrackedSet") &&
											released.value.value("restorationPending", false));
									if (semanticFailure) {
										ok = false;
										item["ok"] = false;
										item["semanticFailure"] = true;
									}
								} else {
									ok = false;
									item["errorCode"] = released.errorCode;
									item["error"] = released.errorMessage;
								}
								results.push_back(std::move(item));
							}
							return json{ { "needed", true }, { "ok", ok }, { "results", std::move(results) } };
						};
						json result;
						try {
							// Clear a same-owner lease left by an interrupted prior replay before injecting.
							const json initialCleanup = releaseRecordedInput();
							if (!initialCleanup.value("ok", true))
								throw ToolError(409, "recorded input cleanup is still pending; retry after controller/key restoration succeeds");
							bool cameraActivated = false;
							bool scaleEscalated = false;
							result = ScenarioHandler(json{ { "steps", steps }, { "runId", runId }, { "smoothPose", interpolate } },
								a_ctx, a_registry, a_events,
								{ .replayMarking = ReplayMarking::WholeRun,
									.beforeStep = [&cameraActivated, cameraHold, holdCamera, trajectoryStepCount, &scaleEscalated,
													  scaleHold, replayScale, setupStepCount, allowTimeScale](std::size_t a_index) {
										if (!cameraActivated && a_index == trajectoryStepCount) {
											cameraActivated = true;
											// A failure here must abort the replay.
											if (holdCamera)
												cameraHold->Activate();
										}
										if (!scaleEscalated && a_index == setupStepCount &&
											replayScale != static_cast<float>(TimeScaleControl::kNormalScale)) {
											scaleEscalated = true;
											scaleHold->Escalate(replayScale, TimeScaleControl::kDefaultLeaseMs, allowTimeScale);
										}
									} });
						} catch (const std::exception& e) {
							const json cleanup = releaseRecordedInput();
							a_events.Publish("replay.finished", json{ { "runId", runId }, { "ok", false }, { "error", e.what() } });
							if (!cleanup.value("ok", true))
								logs::warn("devbench: replay failed and recorded input cleanup remains pending");
							throw;
						}
						result["inputCleanup"] = releaseRecordedInput();
						if (!result["inputCleanup"].value("ok", true)) {
							result["ok"] = false;
							result["inputCleanupFailed"] = true;
						}
						result["coupling"] = coupling;  // surface effective tier / override
						result["activity"] = activity;
						result["checkpoints"] = SummarizeCheckpoints(result);
						// A run that did not play out entirely at normal speed is not comparable to
						// a golden, so say so (and why) instead of leaving the verdict ambiguous.
						result["goldensEligible"] = scaleHold->Eligible();
						result["timeScaleChanges"] = scaleHold->Changes();
						logs::info("devbench: replay finished — {} steps, ok={}",
							result.value("stepsRun", 0), result.value("ok", false));
						a_events.Publish("replay.finished", json{ { "runId", runId }, { "ok", result.value("ok", false) }, { "stepsRun", result.value("stepsRun", 0) } });
						return result;
					};

					if (!a_args.value("async", true))
						return runReplay();

					RunRegistry::Get().Start(runId);
					try {
						std::thread([runReplay, runId]() {
							try {
								RunRegistry::Get().Finish(runId, runReplay());
							} catch (const std::exception& e) {
								RunRegistry::Get().Fail(runId, e.what());
							}
						}).detach();
						claimGuard.armed = false;
					} catch (const std::exception& e) {
						RunRegistry::Get().Fail(runId, e.what());
						a_events.Publish("replay.finished", json{ { "runId", runId }, { "ok", false },
																{ "error", "could not start asynchronous replay worker" } });
						throw ToolError(500, std::format("could not start asynchronous replay worker: {}", e.what()));
					}
					return json{ { "queued", true }, { "runId", runId }, { "steps", steps.size() },
						{ "estMs", estMs }, { "activity", activity } };
				}
				if (action == "status" && a_args.contains("runId")) {
					const uint64_t runId = ParseRunId(a_args);
					if (auto st = RunRegistry::Get().Status(runId))
						return RunStatusLogic::Compact(*st, a_args);
					throw ToolError(404, std::format("unknown replay runId {}", runId));
				}
				return Recording::Handle(a_args, a_events);
			});

		ToolDescriptor recordings;
		recordings.name = "recordings";
		recordings.description =
			"Manage the on-disk recording library — the data layer an in-game menu (SMF / FUCK / "
			"built-in) sits on. action='list' returns every recording with its meta {file, name, "
			"format, cell, worldspace, interior, sampleCount, recordedMs, recordedAt, runtime, "
			"validated, entry}, newest-recorded first. 'describe' {file} returns one recording's full "
			"meta. 'validate' {file, value?} sets meta.validated (default true) and re-saves. 'delete' "
			"{file} removes a recording. 'file' is a bare name inside the recordings dir (path "
			"traversal rejected). Replay one via record{action:'replay', path}.";
		recordings.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "list", "describe", "validate", "delete" }) }, { "description", "list | describe | validate | delete" } } },
								{ "file", json{ { "type", "string" }, { "description", "describe/validate/delete: bare recording file name (no path)" } } },
								{ "value", json{ { "type", "boolean" }, { "description", "validate: the validated flag to set (default true)" } } },
							} },
		};
		a_registry.Register(std::move(recordings),
			[](const json& a_args, const ToolContext&) {
				return Recording::ManageRecordings(a_args);
			});

		ToolDescriptor wait;
		wait.name = "wait";
		wait.description =
			"Three ways to wait. `hours`: advance GAME time, synchronously and without touching the Wait "
			"menu's UI: starts the wait and returns once the game has run it to the end, "
			"paused and one tick per frame, as with the menu open (no autosave); refuses with "
			"{ completed:false, reason } on the same gate the menu itself enforces (combat, "
			"trespassing, midair, hostiles nearby, etc.). `ms`: pause in REAL time. `until`: poll a live "
			"condition (playerLoaded|noModal|noMenu|noBlockingMenu|weaponDrawn|handsReady|castingArtLeft|"
			"castingArtRight) and return when it holds, or { completed:false, reason:'timeout' } after `timeoutMs`.";
		wait.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "hours", json{ { "type", "integer" }, { "minimum", 1 }, { "maximum", kMaxWaitHours }, { "description", "game-time hours to wait (> 0); omit for a real-time wait" } } },
								{ "ms", json{ { "type", "integer" }, { "minimum", 0 }, { "maximum", kMaxRealWaitMs }, { "description", "real-time milliseconds to pause (max 25000; loop for longer)" } } },
								{ "until", json{ { "type", "string" }, { "description", "live condition to wait for (see the tool description)" } } },
								{ "timeoutMs", json{ { "type", "integer" }, { "minimum", 0 }, { "maximum", kMaxRealWaitMs }, { "description", "until: give up after this long (default 10000; max 25000, so the call finishes inside the bridge's request timeout)" } } },
							} },
		};
		a_registry.Register(std::move(wait), [](const json& a_args, const ToolContext&) {
			const int modes = static_cast<int>(a_args.contains("hours")) + static_cast<int>(a_args.contains("ms")) + static_cast<int>(a_args.contains("until"));
			if (modes > 1)
				throw ToolError(400, "wait takes one of 'hours', 'ms' or 'until', not a combination");
			if (a_args.contains("hours"))
				return WaitOrSleepHandler(a_args, false);
			if (a_args.contains("ms") || a_args.contains("until"))
				return RealTimeWait(a_args);
			throw ToolError(400, "wait needs 'hours' (game time), 'ms' (real-time pause) or 'until' (a live condition)");
		});

		ToolDescriptor sleep;
		sleep.name = "sleep";
		sleep.description =
			"Advance time by sleeping `hours` (the rest variant — drives the well-rested / "
			"lover's-comfort bonus). Same mechanics as `wait`: synchronous, no menu UI, "
			"refuses with { completed:false, reason } on the same gate the menu enforces.";
		sleep.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "hours", json{ { "type", "integer" }, { "minimum", 1 }, { "maximum", kMaxWaitHours }, { "description", "hours to sleep (> 0)" } } },
							} },
			{ "required", json::array({ "hours" }) },
		};
		a_registry.Register(std::move(sleep), [](const json& a_args, const ToolContext&) {
			return WaitOrSleepHandler(a_args, true);
		});

		// A registered tool, not just a REST field, so a client on this DLL's own /mcp
		// endpoint (no REST envelope to carry a sibling field) sees it too.
		ToolDescriptor bridgeSetup;
		bridgeSetup.name = "mcp_bridge_setup";
		bridgeSetup.description =
			"Read this to connect via devbench-bridge — a companion MCP proxy that survives this "
			"game process restarting (a direct connection to this tool's own /mcp endpoint does "
			"not). Returns { exePath, args, mcpJsonSnippet, installCommand }: paste mcpJsonSnippet "
			"into your MCP client's config, or run installCommand to print the same thing. Never "
			"edits your client config itself.";
		bridgeSetup.readOnly = true;
		a_registry.Register(std::move(bridgeSetup), [](const json&, const ToolContext&) {
			return BridgeDiscoveryInfo();
		});
	}
}
