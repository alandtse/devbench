// Request reading and reply shaping for inspect kind=assets.

#include "test_framework.h"

#include <string>

#include "core/ViewAssetsLogic.h"

using namespace dvb;
using namespace dvb::ViewAssetsLogic;

TEST_CASE("view assets: the arguments default and are checked")
{
	std::string error;
	const auto  plain = Parse(json::object(), error);
	CHECK(plain.has_value());
	CHECK(plain->limit == kDefaultLimit);
	CHECK(!plain->includeHidden);
	CHECK(plain->files);

	const auto set = Parse(json{ { "limit", 0 }, { "includeHidden", true }, { "files", false } }, error);
	CHECK(set.has_value());
	CHECK(set->limit == 0);
	CHECK(set->includeHidden);
	CHECK(!set->files);

	for (const auto& bad : { json{ { "limit", -1 } }, json{ { "limit", 5001 } }, json{ { "limit", "5" } }, json{ { "includeHidden", 1 } }, json{ { "files", "yes" } } }) {
		error.clear();
		CHECK(!Parse(bad, error));
		CHECK(!error.empty());
	}
}

TEST_CASE("view assets: a path is rooted the way the engine looks it up")
{
	CHECK(AssetPath("clutter/bucket.nif", "meshes") == "meshes\\clutter\\bucket.nif");
	CHECK(AssetPath("Meshes\\Clutter\\bucket.nif", "meshes") == "Meshes\\Clutter\\bucket.nif");
	CHECK(AssetPath("c:\\build\\Data\\Textures\\a.dds", "textures") == "Textures\\a.dds");
	CHECK(AssetPath("mytextures\\a.dds", "textures") == "textures\\mytextures\\a.dds");
	CHECK(AssetPath("", "textures").empty());
}

TEST_CASE("view assets: the states")
{
	Coverage::Count count;
	CHECK(State(count, false) == "unknown");
	CHECK(State(count, true) == "outside");
	count.screen = dvb::ScreenBounds::Screen{ { 1.2, 0.2 }, { 1.4, 0.4 }, 10 };
	CHECK(State(count, true) == "outside");
	count.screen = dvb::ScreenBounds::Screen{ { 0.2, 0.2 }, { 0.4, 0.4 }, 10 };
	CHECK(State(count, true) == "tooSmall");
	count.drawn = 1;
	CHECK(State(count, true) == "tooSmall");
	count.drawn = 50;
	CHECK(State(count, true) == "hidden");
	count.visible = 10;
	CHECK(State(count, true) == "partly");
	count.visible = 50;
	CHECK(State(count, true) == "visible");
}

TEST_CASE("view assets: a file one shape uses in several slots counts once for it")
{
	Tally tally;
	tally.Add("textures\\waves.dds", 10, 1, "normal1", 7);
	tally.Add("Textures\\Waves.dds", 10, 1, "normal2", 7);
	tally.Add("textures\\waves.dds", 5, 1, "normal1", 8);

	const auto largest = tally.Largest(1);
	CHECK(largest[0].samples == 15);
	CHECK(largest[0].roles.size() == 2);
}

TEST_CASE("view assets: a tally merges by name and sorts by share")
{
	Tally tally;
	tally.Add("textures\\a.dds", 10, 1, "diffuse");
	tally.Add("Textures\\A.dds", 20, 1, "normal");
	tally.Add("textures\\a.dds", 5, 2, "diffuse");
	tally.Add("textures\\b.dds", 90, 3, "diffuse");
	tally.Add("textures\\c.dds", 1, 3);
	tally.Add("", 100, 3);
	CHECK(tally.Size() == 3);

	const auto largest = tally.Largest(2);
	CHECK(largest.size() == 2);
	CHECK(largest[0].name == "textures\\b.dds");
	CHECK(largest[1].name == "textures\\a.dds");
	CHECK(largest[1].samples == 35);
	CHECK(largest[1].objects == 2);
	CHECK(largest[1].roles.size() == 2);

	const auto out = ToJson(largest, 70, "path", "slots");
	CHECK(out[0]["share"] == 1.0);
	CHECK(out[1]["share"] == 0.5);
	CHECK(out[1]["path"] == "textures\\a.dds");
	CHECK(out[1]["slots"] == json::array({ "diffuse", "normal" }));
	CHECK(!ToJson(largest, 70, "plugin")[0].contains("slots"));
}

TEST_CASE("view assets: a rectangle reads as refs with onScreen gives it")
{
	CHECK(ScreenJson(std::nullopt).is_null());
	const auto j = ScreenJson(ScreenBounds::Screen{ { 0.25, 0.25 }, { 0.75, 0.75 }, 12 });
	CHECK(j["inFrame"] == true);
	CHECK(j["share"] == 0.25);
	CHECK(j["nearest"] == 12.0);
	CHECK(Share(1, 0) == 0.0);
}

TEST_CASE("view assets: what the whole picture uses is listed without a share or an object")
{
	Tally tally;
	tally.Add("Weathers.esp", 0, std::nullopt, "sky");
	tally.Add("weathers.esp", 20, 4, "base");
	tally.Add("Lights.esp", 0, std::nullopt, "lighting");
	CHECK(tally.Size() == 2);

	const auto j = ToJson(tally.Largest(5), 100, "name", "uses");
	CHECK(j[0]["name"] == "Weathers.esp");
	CHECK(j[0]["objects"] == 1);
	CHECK(j[0]["uses"] == json::array({ "sky", "base" }));
	CHECK(j[1]["objects"] == 0);
	CHECK(j[1]["share"] == 0.0);
}
