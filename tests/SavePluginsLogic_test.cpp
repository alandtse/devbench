#include "test_framework.h"

#include "core/SavePluginsLogic.h"

#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

using namespace dvb::SavePluginsLogic;

namespace
{
	using Names = std::vector<std::string>;

	constexpr std::size_t kSaveDataSize = 64;

	template <class T>
	void Append(std::string& a_out, T a_value)
	{
		a_out.append(reinterpret_cast<const char*>(&a_value), sizeof(a_value));
	}

	void AppendName(std::string& a_out, const std::string& a_name)
	{
		Append(a_out, static_cast<std::uint16_t>(a_name.size()));
		a_out += a_name;
	}

	std::string MakeBody(const Names& a_regular, const Names* a_light, std::uint8_t a_lightForm = 78, std::uint8_t a_regularForm = 77)
	{
		std::string info;
		Append(info, static_cast<std::uint8_t>(a_regular.size()));
		for (const auto& name : a_regular)
			AppendName(info, name);
		if (a_light) {
			Append(info, static_cast<std::uint16_t>(a_light->size()));
			for (const auto& name : *a_light)
				AppendName(info, name);
		}
		std::string body;
		Append(body, static_cast<std::uint8_t>(a_light ? a_lightForm : a_regularForm));
		Append(body, static_cast<std::uint32_t>(info.size()));
		return body + info;
	}

	std::string MakeHeader(std::uint16_t a_compression, std::uint32_t a_version = 12)
	{
		std::string header;
		Append(header, a_version);
		header += "character fields the reader skips";
		Append(header, std::uint32_t{ 4 });
		Append(header, std::uint32_t{ 2 });
		Append(header, a_compression);
		std::string save = "TESV_SAVEGAME";
		Append(save, static_cast<std::uint32_t>(header.size()));
		return save + header + std::string(4 * 2 * 4, '\0');
	}

	/// a_head through the plugin list, then the file location table, save data and the table its second offset points at.
	std::string WithSaveData(std::string a_head)
	{
		Append(a_head, std::uint32_t{ 0 });
		Append(a_head, static_cast<std::uint32_t>(a_head.size() + sizeof(std::uint32_t) + kSaveDataSize));
		return a_head + std::string(kSaveDataSize + 8, '\x7f');
	}

	std::string MakeUncompressed(const Names& a_regular, const Names* a_light = nullptr)
	{
		return WithSaveData(MakeHeader(0) + MakeBody(a_regular, a_light));
	}

	std::string MakeFallout(const Names& a_regular, const Names* a_light = nullptr, std::uint32_t a_version = 15, std::uint8_t a_lightForm = 68)
	{
		std::string header;
		Append(header, a_version);
		header += "character fields the reader skips";
		Append(header, std::uint32_t{ 4 });
		Append(header, std::uint32_t{ 2 });
		std::string save = "FO4_SAVEGAME";
		Append(save, static_cast<std::uint32_t>(header.size()));
		save += header + std::string(4 * 2 * 4, '\0');
		auto body = MakeBody(a_regular, a_light, a_lightForm, 67);
		save += body[0];
		AppendName(save, "1.10.163.0");
		return WithSaveData(save + body.substr(1));
	}

	void AppendLz4Length(std::string& a_out, std::size_t a_length)
	{
		for (a_length -= 15; a_length >= 255; a_length -= 255)
			a_out += '\xff';
		a_out += static_cast<char>(a_length);
	}

	std::string Compressed(const std::string& a_block, std::size_t a_decodedSize)
	{
		std::string save = MakeHeader(2);
		Append(save, static_cast<std::uint32_t>(a_decodedSize));
		Append(save, static_cast<std::uint32_t>(a_block.size()));
		return save + a_block;
	}

	// One literal-only LZ4 sequence; needs a body of at least 15 bytes.
	std::string MakeSave(const Names& a_regular, const Names& a_light)
	{
		const auto  body = MakeBody(a_regular, &a_light);
		std::string block = "\xf0";
		AppendLz4Length(block, body.size());
		return Compressed(block + body, body.size());
	}

	ReadResult Read(const std::string& a_bytes)
	{
		std::istringstream in(a_bytes, std::ios::binary);
		return ReadPlugins(in);
	}

	Names MissingFrom(const std::string& a_save, const Names& a_loaded)
	{
		const auto result = Read(a_save);
		CHECK(result.plugins.has_value());
		return result.plugins ? Missing(*result.plugins, a_loaded) : Names{ "unreadable: " + result.error };
	}
}

TEST_CASE("a save whose plugins are all loaded has none missing, whatever their case or order")
{
	const auto save = MakeSave({ "Skyrim.esm", "Lux.esp" }, { "Light.esl" });
	CHECK(MissingFrom(save, { "light.ESL", "Extra.esp", "LUX.esp", "Skyrim.esm" }).empty());
}

TEST_CASE("missing regular and light plugins are both named")
{
	const auto save = MakeSave({ "Skyrim.esm", "Lux.esp" }, { "Light.esl", "CS Light.esp" });
	CHECK((MissingFrom(save, { "Skyrim.esm", "Light.esl" }) == Names{ "Lux.esp", "CS Light.esp" }));
}

TEST_CASE("a save without a light list reads its regular plugins")
{
	CHECK((MissingFrom(MakeUncompressed({ "Skyrim.esm", "A.esp" }), { "Skyrim.esm" }) == Names{ "A.esp" }));
}

TEST_CASE("an uncompressed save reads both lists")
{
	const Names light{ "B.esl" };
	CHECK((MissingFrom(MakeUncompressed({ "Skyrim.esm", "A.esp" }, &light), { "Skyrim.esm" }) == Names{ "A.esp", "B.esl" }));
}

TEST_CASE("a Fallout 4 save reads both lists, and its regular plugins when it has no light list")
{
	const Names light{ "B.esl" };
	CHECK((MissingFrom(MakeFallout({ "Fallout4.esm", "A.esp" }, &light), { "Fallout4.esm" }) == Names{ "A.esp", "B.esl" }));
	CHECK(MissingFrom(MakeFallout({ "Fallout4.esm" }), { "fallout4.ESM" }).empty());
}

TEST_CASE("LZ4 matches, including overlapping ones, are expanded")
{
	// "aaaaaaaa" is one literal 'a' and a 7-byte match at offset 1.
	const Names names{ "aaaaaaaa" };
	const auto  body = MakeBody(names, nullptr) + std::string(kSaveDataSize, '\x7f');
	const auto  head = body.substr(0, 9);  // through the first 'a'
	std::string block(1, static_cast<char>(9 << 4 | (7 - 4)));
	block += head;
	Append(block, std::uint16_t{ 1 });
	const auto tail = body.substr(9 + 7);
	block += '\xf0';
	AppendLz4Length(block, tail.size());
	CHECK((MissingFrom(Compressed(block + tail, body.size()), {}) == names));
}

TEST_CASE("a truncated save is unreadable, never clean")
{
	const Names light{ "B.esl" };
	for (const auto& save : { MakeSave({ "Skyrim.esm" }, light), MakeUncompressed({ "Skyrim.esm" }, &light), MakeFallout({ "Fallout4.esm" }, &light) }) {
		CHECK(Read(save).plugins.has_value());
		for (std::size_t size = 0; size < save.size(); ++size) {
			const auto result = Read(save.substr(0, size));
			CHECK(!result.plugins.has_value());
			CHECK(!result.error.empty());
		}
	}
}

TEST_CASE("unknown formats are unreadable")
{
	const auto body = MakeBody({ "Skyrim.esm" }, nullptr);
	CHECK(!Read("TES4_SAVEGAME" + body).plugins);
	CHECK(!Read(WithSaveData(MakeHeader(0, 9) + body)).plugins);
	CHECK(!Read(WithSaveData(MakeHeader(1) + body)).plugins);
	CHECK(!Read(MakeFallout({ "Fallout4.esm" }, nullptr, 11)).plugins);
	CHECK(!Read(MakeUncompressed({})).plugins);
}

TEST_CASE("a plugin list that disagrees with its stated size is unreadable")
{
	const auto header = MakeHeader(0);
	auto       save = MakeUncompressed({ "Skyrim.esm" });
	++save[header.size() + 1];
	CHECK(!Read(save).plugins);
	save[header.size() + 1] -= 2;
	CHECK(!Read(save).plugins);
	save[header.size() + 4] = '\x7f';
	CHECK(!Read(save).plugins);
}

TEST_CASE("Skyrim form 78 requires the light list, form 77 may store it and older ones may not")
{
	const Names light{ "B.esl" };
	CHECK(!Read(WithSaveData(MakeHeader(0) + MakeBody({ "Skyrim.esm" }, nullptr, 78, 78))).plugins);
	CHECK((MissingFrom(WithSaveData(MakeHeader(0) + MakeBody({ "Skyrim.esm" }, &light, 77)), { "Skyrim.esm" }) == light));
	CHECK(!Read(WithSaveData(MakeHeader(0) + MakeBody({ "Skyrim.esm" }, &light, 76))).plugins);
}

TEST_CASE("Fallout 4 form 67 may not store a light list")
{
	const Names empty;
	CHECK(!Read(MakeFallout({ "Fallout4.esm" }, &empty, 15, 67)).plugins);
}

TEST_CASE("plugin names outside ASCII are compared without case")
{
	const Names saved{ "Mod_\xC3\x89t\xC3\xA9.esp", "\xD0\x9C\xD0\xBE\xD0\xB4.esp" };
	CHECK(Missing(saved, { "mod_\xC3\xA9T\xC3\x89.ESP", "\xD0\xBC\xD0\x9E\xD0\x94.esp" }).empty());
	CHECK((Missing(saved, { "Mod_Ete.esp", "Mod_\xC3\xA8t\xC3\xA9.esp" }) == saved));
}

TEST_CASE("a location table that points at or before the plugin list is unreadable")
{
	const auto save = MakeUncompressed({ "Skyrim.esm" });
	const auto offsetAt = save.size() - 8 - kSaveDataSize - sizeof(std::uint32_t);
	for (const auto offset : { std::size_t{ 0 }, MakeHeader(0).size(), offsetAt }) {
		std::string bytes;
		Append(bytes, static_cast<std::uint32_t>(offset));
		CHECK(!Read(std::string(save).replace(offsetAt, bytes.size(), bytes)).plugins);
	}
}

TEST_CASE("corrupt LZ4 is unreadable")
{
	const auto  body = MakeBody({ "Skyrim.esm" }, nullptr);
	std::string block = "\xf0";
	AppendLz4Length(block, body.size());
	CHECK(Read(Compressed(block + body, body.size())).plugins.has_value());
	CHECK(!Read(Compressed(block + body, body.size() - 1)).plugins);        // decodes past the stated size
	CHECK(!Read(Compressed(block + body, 10)).plugins);                     // the list is longer than the stated body
	CHECK(!Read(Compressed(std::string("\x10z\x05\x00", 4), 64)).plugins);  // match before the start
	CHECK(!Read(Compressed(std::string("\x10z\x00\x00", 4), 64)).plugins);  // zero offset
	CHECK(!Read(Compressed("\xf0" + std::string(100'000, '\xff'), 64)).plugins);
}
