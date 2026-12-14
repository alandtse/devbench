#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The testable half of the `files` tool: which paths it accepts under its roots, how a
// glob matches them, and the encodings a file's bytes travel in. The tool itself
// (CommonTools.cpp) does the file system calls.

namespace dvb::FilesLogic
{
	/// The folders the tool reads and writes under: the game's Data folder, as the game
	/// sees it (so a mod manager's virtual files are in it), and Documents/My Games/<game>.
	enum class Root
	{
		Data,
		MyGames
	};

	std::optional<Root> ParseRoot(std::string_view a_name);

	/// A path relative to a root, split into its segments, or the reason it is refused.
	struct RelativePath
	{
		std::vector<std::string> segments;
		std::string              error;
	};

	RelativePath SplitRelativePath(std::string_view a_path, bool a_allowWildcards);

	std::string JoinSegments(const std::vector<std::string>& a_segments, std::size_t a_count);

	bool HasWildcard(std::string_view a_segment);

	std::size_t LiteralPrefixLength(const std::vector<std::string>& a_pattern);

	bool GlobMatch(const std::vector<std::string>& a_pattern, const std::vector<std::string>& a_path);

	bool IsUtf8(std::string_view a_text);

	std::string ExecutableRefusal(std::string_view a_fileName, std::string_view a_content);

	bool IsNetworkPath(std::string_view a_path);

	bool IsOwnSettings(const std::filesystem::path& a_file, const std::filesystem::path& a_pluginDir);

	/// Why a write or delete of an existing path is refused, with its HTTP status; status 0 allows it.
	/// a_why follows the file's quoted name in the message.
	struct Refusal
	{
		int              status = 0;
		std::string_view why;
	};
	Refusal RefuseWrite(bool a_ownSettings, bool a_exists, bool a_overwrite);
	Refusal RefuseDelete(bool a_ownSettings, bool a_confirmed);

	/// What writing a file's bytes in place did: all of them written, nothing (it would not
	/// open), or a part, which leaves the file damaged.
	enum class Written
	{
		All,
		Nothing,
		Part
	};
	using Writer = std::function<Written(const std::filesystem::path&, std::string_view)>;

	Written WriteInPlace(const std::filesystem::path& a_file, std::string_view a_content);

	/// Writes a_content to a_file in place, so a mod manager's link or virtual file stays
	/// the file it was, with a copy of the old bytes beside it until the write is whole.
	/// Returns "" or why it failed; a failure puts the old bytes back.
	std::string WriteKeepingOriginal(const std::filesystem::path& a_file, std::string_view a_content,
		const Writer& a_write = WriteInPlace);

	std::string EncodeBase64(std::string_view a_bytes);

	std::optional<std::string> DecodeBase64(std::string_view a_text);
}
