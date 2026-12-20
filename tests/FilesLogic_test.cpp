#include "test_framework.h"

#include "core/FilesLogic.h"

#include <fstream>

using namespace dvb::FilesLogic;

namespace
{
	std::vector<std::string> Segments(std::string_view a_path)
	{
		return SplitRelativePath(a_path, true).segments;
	}

	bool Matches(std::string_view a_pattern, std::string_view a_path)
	{
		return GlobMatch(Segments(a_pattern), Segments(a_path));
	}
}

TEST_CASE("a files root is data or mygames")
{
	CHECK(ParseRoot("data") == Root::Data);
	CHECK(ParseRoot("mygames") == Root::MyGames);
	CHECK(!ParseRoot("Data").has_value());
	CHECK(!ParseRoot("").has_value());
}

TEST_CASE("a relative path splits at either slash and drops empty and dot segments")
{
	const auto split = SplitRelativePath("MCM\\Settings//./FallUI.ini", false);
	CHECK(split.error.empty());
	const std::vector<std::string> expected{ "MCM", "Settings", "FallUI.ini" };
	CHECK(split.segments == expected);
	CHECK(JoinSegments(split.segments, split.segments.size()) == "MCM/Settings/FallUI.ini");
	CHECK(JoinSegments(split.segments, 2) == "MCM/Settings");
}

TEST_CASE("a path that could leave its root is refused")
{
	CHECK(!SplitRelativePath("", false).error.empty());
	CHECK(!SplitRelativePath("/Windows/win.ini", false).error.empty());
	CHECK(!SplitRelativePath("\\Windows\\win.ini", false).error.empty());
	CHECK(!SplitRelativePath("C:/Windows/win.ini", false).error.empty());
	CHECK(!SplitRelativePath("MCM/../../x.ini", false).error.empty());
	CHECK(!SplitRelativePath("file.ini:stream", false).error.empty());
	CHECK(!SplitRelativePath("./.", false).error.empty());
}

TEST_CASE("a wildcard is a glob's, and '**' must be a whole segment")
{
	CHECK(!SplitRelativePath("MCM/Settings/*.ini", false).error.empty());
	CHECK(SplitRelativePath("MCM/Settings/*.ini", true).error.empty());
	CHECK(SplitRelativePath("Mods_Config/**", true).error.empty());
	CHECK(!SplitRelativePath("Mods_Config/a**", true).error.empty());
}

TEST_CASE("a glob's walk starts at its folders with no wildcard")
{
	CHECK(LiteralPrefixLength(Segments("MCM/Settings/*.ini")) == 2);
	CHECK(LiteralPrefixLength(Segments("MCM/Settings/FallUI.ini")) == 2);
	CHECK(LiteralPrefixLength(Segments("ModsConfigFO4/Config/*/*")) == 2);
	CHECK(LiteralPrefixLength(Segments("**/*.toml")) == 0);
	CHECK(LiteralPrefixLength(Segments("x.ini")) == 0);
}

TEST_CASE("a glob matches names with '*' and '?', ignoring case")
{
	CHECK(Matches("MCM/Settings/*.ini", "mcm/settings/FallUI.INI"));
	CHECK(Matches("MCM/Settings/*", "MCM/Settings/Keybinds.json"));
	CHECK(Matches("a?c.txt", "abc.txt"));
	CHECK(!Matches("a?c.txt", "ac.txt"));
	CHECK(!Matches("MCM/Settings/*.ini", "MCM/Settings/Keybinds.json"));
	CHECK(!Matches("MCM/Settings/*.ini", "MCM/Settings/sub/FallUI.ini"));
	CHECK(!Matches("MCM/*", "MCM/Settings/FallUI.ini"));
}

TEST_CASE("a '**' segment matches any number of folders, none included")
{
	CHECK(Matches("Mods_Config/**", "Mods_Config/ModsConfigFO4VR/ModsConfigFO4VR.toml"));
	CHECK(Matches("Mods_Config/**", "Mods_Config/top.toml"));
	CHECK(Matches("**/*.toml", "FRIK_Config/FRIK.toml"));
	CHECK(Matches("**/*.toml", "FRIK.toml"));
	CHECK(Matches("a/**/b/*.ini", "a/b/x.ini"));
	CHECK(Matches("a/**/b/*.ini", "a/x/y/b/x.ini"));
	CHECK(!Matches("a/**/b/*.ini", "a/x/y/c/x.ini"));
	CHECK(!Matches("Mods_Config/**", "FRIK_Config/FRIK.toml"));
}

TEST_CASE("UTF-8 text is told from other bytes")
{
	CHECK(IsUtf8("plain ascii\r\n"));
	CHECK(IsUtf8("caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80"));
	CHECK(!IsUtf8("caf\xE9"));  // cp1252
	CHECK(!IsUtf8(std::string_view(
		"\xFF\xFE"
		"a\0",
		4)));                        // UTF-16 BOM
	CHECK(!IsUtf8("\xC0\xAF"));      // overlong
	CHECK(!IsUtf8("\xED\xA0\x80"));  // surrogate
	CHECK(!IsUtf8("\xE2\x82"));      // cut short
}

TEST_CASE("executable code is refused by its extension or its PE header")
{
	CHECK(ExecutableRefusal("FRIK.toml", "[General]\n").empty());
	CHECK(!ExecutableRefusal("Script.PEX", "\xFA\x57\xC0\xDE").empty());
	CHECK(!ExecutableRefusal("shortcut.lnk", "").empty());
	CHECK(ExecutableRefusal("settings.json", "{}").empty());
	CHECK(ExecutableRefusal("readme.dll.txt", "text").empty());
	CHECK(!ExecutableRefusal("evil.dll", "").empty());
	CHECK(!ExecutableRefusal("EVIL.DLL", "").empty());
	CHECK(!ExecutableRefusal("evil.dll.", "").empty());
	CHECK(!ExecutableRefusal("evil.dll . ", "").empty());
	CHECK(!ExecutableRefusal("loader.asi", "").empty());
	CHECK(!ExecutableRefusal("run.ps1", "").empty());
	CHECK(!ExecutableRefusal("innocent.ini", "MZ\x90\x00").empty());
}

TEST_CASE("a path that starts with two separators is a network path")
{
	CHECK(IsNetworkPath("\\\\host\\share"));
	CHECK(IsNetworkPath("//host/share"));
	CHECK(IsNetworkPath("\\/host"));
	CHECK(!IsNetworkPath("C:\\Saves"));
	CHECK(!IsNetworkPath("/Saves"));
	CHECK(!IsNetworkPath(""));
}

TEST_CASE("base64 round-trips any bytes, with padding")
{
	CHECK(EncodeBase64("") == "");
	CHECK(EncodeBase64("f") == "Zg==");
	CHECK(EncodeBase64("fo") == "Zm8=");
	CHECK(EncodeBase64("foo") == "Zm9v");
	CHECK(EncodeBase64("foobar") == "Zm9vYmFy");
	const std::string bytes("\x00\xFF\r\n\x80 ini", 9);
	CHECK(DecodeBase64(EncodeBase64(bytes)) == bytes);
	CHECK(DecodeBase64("Zg==") == std::string("f"));
}

TEST_CASE("text that is not base64 is refused")
{
	CHECK(!DecodeBase64("Zg=").has_value());
	CHECK(!DecodeBase64("Z===").has_value());
	CHECK(!DecodeBase64("Zg==Zm8=").has_value());
	CHECK(!DecodeBase64("Zm9*").has_value());
}

TEST_CASE("devbench's own settings are recognised however they are spelled")
{
	const auto dir = std::filesystem::temp_directory_path() / "devbench-own-settings-test";
	std::filesystem::create_directories(dir / "captures");
	std::ofstream(dir / "config.json") << "{}";
	std::ofstream(dir / "captures" / "shot.json") << "{}";

	CHECK(IsOwnSettings(dir / "config.json", dir));
	CHECK(IsOwnSettings(dir / "CONFIG.JSON", dir));
	CHECK(IsOwnSettings(dir / "captures" / ".." / "config.json", dir));
	CHECK(!IsOwnSettings(dir / "captures" / "shot.json", dir));
	CHECK(!IsOwnSettings(dir / "runtime.json", dir));

	std::filesystem::remove_all(dir);
}

namespace
{
	std::filesystem::path FreshFolder(const char* a_name)
	{
		const auto folder = std::filesystem::temp_directory_path() / "devbench-tests" / a_name;
		std::filesystem::remove_all(folder);
		std::filesystem::create_directories(folder);
		return folder;
	}

	std::string Bytes(const std::filesystem::path& a_file)
	{
		std::ifstream in(a_file, std::ios::binary);
		return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
	}
}

TEST_CASE("a write creates or replaces a file in place and leaves no copy")
{
	const auto folder = FreshFolder("write");
	const auto file = folder / "a.ini";
	CHECK(WriteKeepingOriginal(file, "first").empty());
	// a hard link, as a mod manager deploys: it must still be the same file afterwards
	std::filesystem::create_hard_link(file, folder / "link.ini");
	CHECK(WriteKeepingOriginal(file, "second").empty());
	CHECK(Bytes(file) == "second");
	CHECK(Bytes(folder / "link.ini") == "second");
	CHECK(!std::filesystem::exists(folder / "a.ini.devbench-bak"));
}

TEST_CASE("a write that fails partway keeps the original")
{
	const auto folder = FreshFolder("partial");
	const auto file = folder / "a.ini";
	CHECK(WriteKeepingOriginal(file, "original").empty());
	const Writer diskFull = [](const std::filesystem::path& a_path, std::string_view) {
		WriteInPlace(a_path, "trunc");
		return Written::Part;
	};
	CHECK(!WriteKeepingOriginal(file, "new content", diskFull).empty());
	CHECK(Bytes(file) == "original");
	CHECK(!std::filesystem::exists(folder / "a.ini.devbench-bak"));
}

TEST_CASE("files: a write or delete is refused without the caller's say-so, and always on devbench's settings")
{
	using namespace dvb::FilesLogic;
	CHECK(RefuseWrite(false, false, false).status == 0);
	CHECK(RefuseWrite(false, true, false).status == 409);
	CHECK(RefuseWrite(false, true, true).status == 0);
	CHECK(RefuseWrite(true, true, true).status == 403);
	CHECK(RefuseDelete(false, false).status == 400);
	CHECK(RefuseDelete(false, true).status == 0);
	CHECK(RefuseDelete(true, true).status == 403);
}

TEST_CASE("files: a long wildcard pattern neither recurses without limit nor takes forever")
{
	std::string deep;
	for (int i = 0; i < 4000; ++i)
		deep += "**/";
	CHECK(Matches(deep + "x.ini", "a/b/x.ini"));
	CHECK(!Matches(deep + "y.ini", "a/b/x.ini"));
	CHECK(!Matches(std::string(2000, '*') + "b", std::string(200, 'a')));
	CHECK(Matches("a*b*c", "aXbYbZc"));
	CHECK(!Matches("a*b*c", "aXbYbZ"));
}
