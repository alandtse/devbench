#include "test_framework.h"

#include "SceneBudgetLogic.h"

using namespace dvb::SceneBudgetLogic;
using dvb::json;

TEST_CASE("budget slots are named in the engine's BudgetCaps order")
{
	CHECK(SlotName(Slot::kRefs) == "refs");
	CHECK(SlotName(Slot::kParticles) == "particles");
	CHECK(SlotName(Slot::kTriangles) == "triangles");
	CHECK(SlotName(Slot::kGeometryMemory) == "geometryMemory");
	CHECK(SlotName(Slot::kLights) == "lights");
	CHECK(SlotName(Slot::kHavokTriCost) == "havokTriCost");
	static_assert(static_cast<std::size_t>(Slot::kHavokTriCost) == 15);
}

TEST_CASE("budget scope accepts ref, cell and empty, and nothing else")
{
	CHECK(ParseScope("") == Scope::kRef);
	CHECK(ParseScope("ref") == Scope::kRef);
	CHECK(ParseScope("cell") == Scope::kCell);
	CHECK(!ParseScope("Cell").has_value());
	CHECK(!ParseScope("scene").has_value());
}

TEST_CASE("budget sort defaults to triangles and accepts only measured slots")
{
	CHECK(ParseSortSlot("") == Slot::kTriangles);
	CHECK(ParseSortSlot("lights") == Slot::kLights);
	CHECK(!ParseSortSlot("refs").has_value());
	CHECK(!ParseSortSlot("water").has_value());
}

TEST_CASE("budget counts render only the requested slots")
{
	Counts c{};
	c[static_cast<std::size_t>(Slot::kGeometry)] = 3;
	c[static_cast<std::size_t>(Slot::kTriangles)] = 120;
	c[static_cast<std::size_t>(Slot::kWater)] = 9;
	const json j = ToJson(c, MeasuredSlots());
	CHECK(j["geometry"] == 3);
	CHECK(j["triangles"] == 120);
	CHECK(!j.contains("water"));
	CHECK(j.size() == MeasuredSlots().size());
}

TEST_CASE("a budget cross-check flags each slot that differs")
{
	Counts own{};
	Counts engine{};
	own[static_cast<std::size_t>(Slot::kGeometry)] = 4;
	engine[static_cast<std::size_t>(Slot::kGeometry)] = 4;
	own[static_cast<std::size_t>(Slot::kTriangles)] = 10;
	engine[static_cast<std::size_t>(Slot::kTriangles)] = 12;
	const json j = Compare(own, engine, MeasuredSlots());
	CHECK(j["matches"] == false);
	CHECK(j["slots"]["geometry"]["match"] == true);
	CHECK(j["slots"]["triangles"]["own"] == 10);
	CHECK(j["slots"]["triangles"]["engine"] == 12);
	CHECK(j["slots"]["triangles"]["match"] == false);

	const json same = Compare(own, own, MeasuredSlots());
	CHECK(same["matches"] == true);
}

TEST_CASE("budget refs order by the sort slot, then label")
{
	auto make = [](std::string label, std::uint64_t tris, std::uint64_t lights) {
		RefTotal r;
		r.label = std::move(label);
		r.counts[static_cast<std::size_t>(Slot::kTriangles)] = tris;
		r.counts[static_cast<std::size_t>(Slot::kLights)] = lights;
		return r;
	};
	std::vector<RefTotal> refs{ make("0x3", 10, 0), make("0x1", 50, 1), make("0x2", 10, 5) };
	OrderByCost(refs, Slot::kTriangles);
	CHECK(refs[0].label == "0x1");
	CHECK(refs[1].label == "0x2");
	CHECK(refs[2].label == "0x3");
	OrderByCost(refs, Slot::kLights);
	CHECK(refs[0].label == "0x2");
	CHECK(refs[1].label == "0x1");
}

TEST_CASE("budget counts add slot by slot")
{
	Counts a{};
	Counts b{};
	a[0] = 1;
	b[0] = 2;
	b[15] = 7;
	Add(a, b);
	CHECK(a[0] == 3);
	CHECK(a[15] == 7);
}
