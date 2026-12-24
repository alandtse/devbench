#pragma once

#include "core/Json.h"

#include <filesystem>
#include <string>
#include <string_view>

/// The `game` tool's pluginCheck, shared by every game: does a save need plugins this game has not loaded?
namespace dvb::SavePluginCheck
{
	/// Keeps the loaded plugin names, so a check needs no main-thread task and answers while that thread is busy.
	/// Main thread, once the game has loaded its plugins.
	void OnDataLoaded();

	/// Adds `pluginCheck` to each entry of a_saves ({ name, ... }) when a_args has checkPlugins.
	void AddToList(const json& a_args, const std::filesystem::path& a_dir, std::string_view a_extension, json& a_saves);

	/// The check a load answers with. With requirePlugins, throws ToolError unless the save is clean.
	json BeforeLoad(const json& a_args, const std::filesystem::path& a_dir, const std::string& a_name, std::string_view a_extension);

	/// Adds the arguments above to the `game` tool's description and schema.
	void Describe(std::string& a_description, json& a_inputSchema);
}
