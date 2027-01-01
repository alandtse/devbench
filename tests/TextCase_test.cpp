#include "test_framework.h"

#include "core/TextCase.h"

using namespace dvb;

TEST_CASE("lower case changes letters only and keeps other bytes")
{
	CHECK(ToLower("Meshes\\WRHouse01.NIF") == "meshes\\wrhouse01.nif");
	CHECK(ToLower("[@{").size() == 3);
	CHECK(ToLower("[@{") == "[@{");
	CHECK(ToLower("").empty());
}

TEST_CASE("text is equal when only the case differs")
{
	CHECK(EqualsNoCase("Whiterun", "WHITERUN"));
	CHECK(EqualsNoCase("", ""));
	CHECK(!EqualsNoCase("Whiterun", "Whiterun "));
}

TEST_CASE("a part is found in any case and an empty one is in every text")
{
	CHECK(ContainsNoCase("meshes\\xSummer\\Lena\\wig.nif", "XSUMMER"));
	CHECK(ContainsNoCase("NPC Head [Head]", "head"));
	CHECK(ContainsNoCase("3BA", "3ba"));
	CHECK(ContainsNoCase("anything", ""));
	CHECK(ContainsNoCase("", ""));
	CHECK(!ContainsNoCase("meshes\\hair.nif", "wig"));
	CHECK(!ContainsNoCase("", "x"));
}

TEST_CASE("a start or an end matches in any case, never past the text")
{
	CHECK(StartsWithNoCase("ForEachRef[x]", "foreachref["));
	CHECK(StartsWithNoCase("x", ""));
	CHECK(!StartsWithNoCase("for", "foreachref["));
	CHECK(EndsWithNoCase("Save.FOS", ".fos"));
	CHECK(EndsWithNoCase("x", ""));
	CHECK(!EndsWithNoCase("fos", ".fos"));
}
