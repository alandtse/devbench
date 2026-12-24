#include "Tools_Fallout4.h"

#include "GameEvents_Fallout4.h"

#include "core/ConsoleCaptureLogic.h"
#include "core/FilesLogic.h"
#include "core/Host.h"
#include "core/Json.h"
#include "core/MainThread.h"
#include "core/SavePluginCheck.h"
#include "core/ToolRegistry.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

// Fallout 4 / Fallout 4 VR `game` tool: list, load and save games. It keeps the shape of
// Skyrim's `game` tool (same action names and result keys) for the actions both games share.

namespace dvb
{
	namespace
	{
		namespace fs = std::filesystem;

		std::string Lower(std::string a_text)
		{
			std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_text;
		}

		/**
		 * The folder to list saves in: `dir` when given, else sLocalSavePath under the
		 * game's My Games folder. MO2's profile-local saves set sLocalSavePath (__MO_Saves\), and
		 * devbench runs inside the game, so it lists the profile's saves, as the game sees them.
		 */
		fs::path SaveDir(const json& a_args)
		{
			if (const std::string dir = a_args.value("dir", std::string{}); !dir.empty()) {
				if (FilesLogic::IsNetworkPath(dir))
					throw ToolError(400, "game: 'dir' must be a local folder, not a network path");
				return fs::path(reinterpret_cast<const char8_t*>(dir.c_str()));
			}
			const auto logDir = host::LogDir();
			if (logDir.empty())
				throw ToolError(500, "game: the save folder is unknown (no F4SE log folder)");
			const auto     setting = MainThread::RunAndWait([]() -> json {
				auto* s = RE::GetINISetting("sLocalSavePath:General");
				return s && s->GetType() == RE::Setting::SETTING_TYPE::kString ? std::string(s->GetString()) : std::string{};
			}).get<std::string>();
			const fs::path local = setting.empty() ? fs::path("Saves") : fs::path(setting);
			return local.is_absolute() ? local : logDir.parent_path() / local;
		}

		std::string PathText(const fs::path& a_path)
		{
			const auto text = a_path.u8string();
			return { reinterpret_cast<const char*>(text.data()), text.size() };
		}

		struct SaveEntry
		{
			std::string        name;  ///< the file stem, what the console's `load` takes
			fs::file_time_type mtime;
		};

		/**
		 * The .fos saves in a_dir, newest first.
		 */
		std::vector<SaveEntry> EnumerateSaves(const fs::path& a_dir)
		{
			std::vector<SaveEntry> out;
			std::error_code        ec;
			for (const auto& e : fs::directory_iterator(a_dir, ec)) {
				if (Lower(PathText(e.path().extension())) == ".fos")
					out.push_back({ PathText(e.path().stem()), e.last_write_time(ec) });
			}
			std::ranges::sort(out, [](const SaveEntry& a, const SaveEntry& b) { return a.mtime > b.mtime; });
			return out;
		}

		std::int64_t UnixSeconds(fs::file_time_type a_time)
		{
			const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(a_time);
			return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
		}

		/**
		 * The save a_name names, by exact name or else by a unique case-insensitive match: 404 when
		 * none, 409 when several differ only by case.
		 */
		std::string FindSave(const std::vector<SaveEntry>& a_saves, const std::string& a_name, const fs::path& a_dir)
		{
			for (const auto& s : a_saves) {
				if (s.name == a_name)
					return s.name;
			}
			std::vector<std::string> matches;
			for (const auto& s : a_saves) {
				if (Lower(s.name) == Lower(a_name))
					matches.push_back(s.name);
			}
			if (matches.empty())
				throw ToolError(404, std::format("game: no save '{}' in {}; action='list' gives the names the game sees", a_name, PathText(a_dir)));
			if (matches.size() > 1)
				throw ToolError(409, std::format("game: '{}' matches {} saves that differ only by case; use the exact name", a_name, matches.size()));
			return matches.front();
		}

		constexpr const char* kLoadNote =
			"queued as if typed in the console, so the load starts on a later frame. It is done when "
			"`lifecycle` event postLoadGame arrives (GET /api/events). A missing-content MessageBoxMenu "
			"can stop it; check `menu` action='list'.";

		/**
		 * Queues a console command as if typed and reports whether a modal was open, which makes
		 * the engine drop a load or save without a word.
		 */
		json QueueConsoleCommand(const std::string& a_command)
		{
			const bool blocked = IsMessageBoxOpen();
			MainThread::RunAndWait([a_command]() -> json {
				RE::Console::ExecuteCommand(a_command.c_str());
				return true;
			});
			json out{ { "queued", true }, { "blocked", blocked } };
			if (blocked)
				out["blockedNote"] = "a MessageBoxMenu was open, and the engine drops a load or save behind one; answer it with `menu` action='accept' and retry";
			return out;
		}

		std::string RequireSaveName(const json& a_args, const std::string& a_action)
		{
			const std::string name = a_args.value("name", std::string{});
			if (name.empty())
				throw ToolError(400, std::format("game: action '{}' requires a 'name'", a_action));
			if (const auto problem = ConsoleLogCapture::SaveNameProblem(name); !problem.empty())
				throw ToolError(400, std::format("game: {}", problem));
			return name;
		}
	}

	json GameSaveHandler(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string("list"));

		if (action == "list") {
			const fs::path dir = SaveDir(a_args);
			auto           saves = EnumerateSaves(dir);
			if (const std::string filter = a_args.value("filter", std::string{}); !filter.empty())
				std::erase_if(saves, [needle = Lower(filter)](const SaveEntry& s) { return Lower(s.name).find(needle) == std::string::npos; });
			const std::size_t matched = saves.size();
			if (a_args.contains("limit")) {
				const auto limit = a_args["limit"].is_number_integer() ? a_args["limit"].get<std::int64_t>() : 0;
				if (limit <= 0)
					throw ToolError(400, "game: 'limit' must be a positive integer");
				if (static_cast<std::size_t>(limit) < saves.size())
					saves.resize(static_cast<std::size_t>(limit));
			}
			json list = json::array();
			for (const auto& s : saves)
				list.push_back(json{ { "name", s.name }, { "mtimeUnix", UnixSeconds(s.mtime) } });
			SavePluginCheck::AddToList(a_args, dir, ".fos", list);
			return json{
				{ "dir", PathText(dir) },
				{ "count", matched },
				{ "returned", list.size() },
				{ "truncated", matched > list.size() },
				{ "note", "newest first; saves[0] is what loadLast loads" },
				{ "saves", std::move(list) },
			};
		}

		if (action == "load" || action == "loadLast") {
			// The console loads from the game's own folder, so a save found elsewhere would not load.
			if (a_args.contains("dir"))
				throw ToolError(400, std::format("game: action '{}' does not take 'dir'", action));
			const fs::path dir = SaveDir(a_args);
			const auto     saves = EnumerateSaves(dir);
			std::string    name;
			if (action == "loadLast") {
				if (saves.empty())
					throw ToolError(404, std::format("game: no saves in {}", PathText(dir)));
				name = saves.front().name;
			} else {
				name = FindSave(saves, RequireSaveName(a_args, action), dir);
			}
			json pluginCheck = SavePluginCheck::BeforeLoad(a_args, dir, name, ".fos");
			json out = QueueConsoleCommand(std::format("load \"{}\"", name));
			out["action"] = action;
			out["name"] = name;
			out["pluginCheck"] = std::move(pluginCheck);
			out["note"] = kLoadNote;
			logs::info("devbench: game {} '{}'", action, name);
			return out;
		}

		if (action == "save") {
			const std::string name = RequireSaveName(a_args, action);
			json              out = QueueConsoleCommand(std::format("save \"{}\"", name));
			out["action"] = action;
			out["name"] = name;
			out["note"] = "queued as if typed in the console; it is written when `lifecycle` event saveGame arrives, and only from a loaded game";
			logs::info("devbench: game save '{}'", name);
			return out;
		}

		throw ToolError(400, std::format("game: unknown action '{}' (list|load|loadLast|save)", action));
	}

	void RegisterGameSaveTool(ToolRegistry& a_registry)
	{
		ToolDescriptor game;
		game.name = "game";
		game.description =
			"List, load and save Fallout 4 games. action='list' (default) gives the saves the game sees, newest "
			"first: { dir, count, returned, truncated, saves: [{ name, mtimeUnix }] }, with 'filter' (case-"
			"insensitive substring) and 'limit'. Under MO2 with profile-local saves these are the profile's "
			"saves, not the real My Games folder's. action='load' loads the save 'name' (a name from list, "
			"404 when the game has no such save); action='loadLast' loads the newest. action='save' saves to "
			"'name' (a file stem). Load and save are queued as if typed in the console and finish on a later "
			"frame: watch the `lifecycle` events postLoadGame / saveGame. `blocked` is true when a "
			"MessageBoxMenu was open, behind which the engine drops them. The `console` tool's load and "
			"save commands come here. 'dir' lists another folder.";
		game.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "list", "load", "loadLast", "save" }) }, { "description", "default 'list'" } } },
								{ "name", json{ { "type", "string" }, { "description", "load / save: the save's name (file stem, no .fos)" } } },
								{ "filter", json{ { "type", "string" }, { "description", "list: case-insensitive substring of the name" } } },
								{ "limit", json{ { "type", "integer" }, { "minimum", 1 }, { "description", "list: at most this many, newest first" } } },
								{ "dir", json{ { "type", "string" }, { "description", "list only: a folder to list in place of the game's save folder" } } },
							} },
		};
		SavePluginCheck::Describe(game.description, game.inputSchema);
		a_registry.Register(std::move(game), [](const json& a_args, const ToolContext&) { return GameSaveHandler(a_args); });
	}
}
