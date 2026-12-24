#pragma once

#include <istream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dvb::SavePluginsLogic
{
	struct ReadResult
	{
		/// Regular then light plugin names, in the game's code page. Nullopt when the save could not be read in full.
		std::optional<std::vector<std::string>> plugins;
		std::string                             error;  // why plugins is empty
	};

	/// Reads the plugin list out of a Skyrim SE / AE / VR .ess or a Fallout 4 / VR .fos, decoding only as much of the body as the list needs. a_in must
	/// be a binary stream at the start of the file.
	ReadResult ReadPlugins(std::istream& a_in);

	/// The names in a_saved that a_loaded lacks, UTF-8 and compared without case, in a_saved's order.
	std::vector<std::string> Missing(const std::vector<std::string>& a_saved, const std::vector<std::string>& a_loaded);
}
