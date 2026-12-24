#include "core/SavePluginCheck.h"

#include "core/GameState.h"
#include "core/GameText.h"
#include "core/MainThread.h"
#include "core/SavePluginsLogic.h"
#include "core/ToolRegistry.h"

#include <format>
#include <fstream>
#include <mutex>
#include <utility>
#include <vector>

namespace dvb::SavePluginCheck
{
	namespace
	{
		namespace fs = std::filesystem;

		struct LoadedPlugins
		{
			std::vector<std::string> names;
			std::string              error;
		};

		std::mutex               g_pluginsAtDataLoadMutex;
		std::vector<std::string> g_pluginsAtDataLoad;

		LoadedPlugins ReadLoadedPlugins()
		{
			LoadedPlugins out;
			{
				const std::scoped_lock lock{ g_pluginsAtDataLoadMutex };
				out.names = g_pluginsAtDataLoad;
			}
			if (!out.names.empty())
				return out;
			try {
				out.names = MainThread::RunAndWait([]() -> json { return game::LoadedPluginNames(); }).get<std::vector<std::string>>();
				if (out.names.empty())
					out.error = "the game has not loaded its plugins yet";
			} catch (const ToolError& e) {
				out.error = std::format("the game's loaded plugins could not be read: {}", e.what());
			}
			return out;
		}

		json Unknown(const std::string& a_reason)
		{
			return json{ { "status", "unknown" }, { "reason", a_reason } };
		}

		json Check(const fs::path& a_dir, const std::string& a_name, std::string_view a_extension, const LoadedPlugins& a_loaded)
		{
			if (!a_loaded.error.empty())
				return Unknown(a_loaded.error);
			const auto    file = std::format("{}{}", a_name, a_extension);
			std::ifstream in(a_dir / std::u8string_view(reinterpret_cast<const char8_t*>(file.data()), file.size()), std::ios::binary);
			if (!in)
				return Unknown("the save could not be opened");
			auto saved = SavePluginsLogic::ReadPlugins(in);
			if (!saved.plugins)
				return Unknown(saved.error);
			for (auto& name : *saved.plugins)
				name = FromGame(name);
			const auto missing = SavePluginsLogic::Missing(*saved.plugins, a_loaded.names);
			return json{ { "status", missing.empty() ? "clean" : "missing" }, { "missingCount", missing.size() }, { "missingPlugins", missing } };
		}
	}

	void OnDataLoaded()
	{
		auto                   names = game::LoadedPluginNames();
		const std::scoped_lock lock{ g_pluginsAtDataLoadMutex };
		g_pluginsAtDataLoad = std::move(names);
	}

	void AddToList(const json& a_args, const fs::path& a_dir, std::string_view a_extension, json& a_saves)
	{
		if (!a_args.value("checkPlugins", false))
			return;
		const auto loaded = ReadLoadedPlugins();
		for (auto& save : a_saves)
			save["pluginCheck"] = Check(a_dir, save["name"].get<std::string>(), a_extension, loaded);
	}

	json BeforeLoad(const json& a_args, const fs::path& a_dir, const std::string& a_name, std::string_view a_extension)
	{
		const bool require = a_args.value("requirePlugins", false);
		if (require && a_args.contains("dir"))
			throw ToolError(400, "game: 'requirePlugins' does not take 'dir'; the game loads from its own save folder, so the file checked could be another one");
		if (a_args.contains("dir"))
			return Unknown("'dir' was given; the game loads from its own save folder, so the file checked could be another one");
		json check = Check(a_dir, a_name, a_extension, ReadLoadedPlugins());
		if (!require || check["status"] == "clean")
			return check;
		if (check["status"] == "unknown")
			throw ToolError(409, std::format("save '{}' not loaded: its plugins could not be checked ({})", a_name, check["reason"].get<std::string>()));
		std::string names;
		for (const auto& name : check["missingPlugins"])
			names += (names.empty() ? "" : ", ") + name.get<std::string>();
		throw ToolError(409, std::format("save '{}' not loaded: {} of its plugins are not loaded in this game: {}", a_name, check["missingCount"].get<std::size_t>(), names));
	}

	void Describe(std::string& a_description, json& a_inputSchema)
	{
		a_description +=
			" 'load' and 'loadLast' answer with 'pluginCheck', the plugins stored in the save against those loaded in this "
			"game: { status, missingCount, missingPlugins }. status is clean, missing, or unknown (with a 'reason') when the "
			"save or the loaded plugins could not be read. 'requirePlugins'=true refuses the load (409, naming the plugins) "
			"unless it is clean; 'checkPlugins'=true adds the check to every save 'list' returns. It predicts only the "
			"missing-plugin prompt: a clean save can still raise other message boxes.";
		auto& properties = a_inputSchema["properties"];
		properties["checkPlugins"] = json{ { "type", "boolean" }, { "description", "list: add 'pluginCheck' to each returned save (reads part of every file; default false)" } };
		properties["requirePlugins"] = json{ { "type", "boolean" }, { "description", "load/loadLast: answer 409 and load nothing unless pluginCheck is clean (default false); not with 'dir'" } };
	}
}
