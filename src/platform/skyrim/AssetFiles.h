#pragma once

#include "core/Json.h"

#include <string>

namespace dvb::AssetFiles
{
	/// Where the engine finds a game file now: { "source": "loose" | "archive" | "missing" | "other", "archive": name or null,
	/// for source archive only }. a_path starts below Data, such as "meshes\\...". Any thread.
	json Locate(const std::string& a_path);
}
