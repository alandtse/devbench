#include "test_framework.h"

#include "core/SceneBudgetLogic.h"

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
	CHECK(ParseSortSlot("refs") == Slot::kRefs);
	CHECK(!ParseSortSlot("textureMemory").has_value());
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

TEST_CASE("budget slots map to the engine's BudgetCaps setting names")
{
	CHECK(CapSetting(Slot::kTriangles, false) == "uTriangleCount:BudgetCaps");
	CHECK(CapSetting(Slot::kTriangles, true) == "uTriangleCountInterior:BudgetCaps");
	CHECK(CapSetting(Slot::kGeometryMemory, false) == "uGeometryMemory:BudgetCaps");
	CHECK(MsCostSetting(Slot::kActorRefs) == "fMsActorRefCount:BudgetCaps");
	CHECK(MsCostSetting(Slot::kLights) == "fMsLightCount:BudgetCaps");
	CHECK(MsCostSetting(Slot::kHavokTriCost) == "fMsHavokTriCount:BudgetCaps");
	CHECK(MsCostSetting(Slot::kGeometryMemory).empty());
	CHECK(MsCostSetting(Slot::kTextureMemory).empty());
}

TEST_CASE("budget ms sums count times cost over the slots that have a cost")
{
	Counts c{};
	c[static_cast<std::size_t>(Slot::kActorRefs)] = 4;
	c[static_cast<std::size_t>(Slot::kTriangles)] = 10000;
	c[static_cast<std::size_t>(Slot::kGeometryMemory)] = 999;
	Limits limits{};
	limits[static_cast<std::size_t>(Slot::kActorRefs)].msEach = 0.25;
	limits[static_cast<std::size_t>(Slot::kTriangles)].msEach = 0.0001;
	CHECK(EstimatedMs(c, limits) > 1.999);
	CHECK(EstimatedMs(c, limits) < 2.001);
}

TEST_CASE("budget INI floats read as the decimal they were written as")
{
	CHECK(FloatAsDecimal(0.021f) == 0.021);
	CHECK(FloatAsDecimal(0.245f) == 0.245);
	CHECK(FloatAsDecimal(28.0f) == 28.0);
}

TEST_CASE("budget ms is rounded past the costs' own precision")
{
	Counts c{};
	c[static_cast<std::size_t>(Slot::kActiveRefs)] = 103;
	Limits limits{};
	limits[static_cast<std::size_t>(Slot::kActiveRefs)].msEach = 0.05;
	CHECK(EstimatedMs(c, limits) == 5.15);
}

TEST_CASE("budget assessment flags counts over their cap and ms over the frame allowance")
{
	Counts c{};
	c[static_cast<std::size_t>(Slot::kTriangles)] = 150;
	c[static_cast<std::size_t>(Slot::kLights)] = 3;
	Limits limits{};
	limits[static_cast<std::size_t>(Slot::kTriangles)] = { 100.0, 0.5 };
	limits[static_cast<std::size_t>(Slot::kLights)].cap = 10.0;
	const json j = Assess(c, { Slot::kTriangles, Slot::kLights }, limits, 28.0);
	CHECK(j["categories"]["triangles"]["overCap"] == true);
	CHECK(j["categories"]["triangles"]["ms"] == 75.0);
	CHECK(j["categories"]["lights"]["overCap"] == false);
	CHECK(!j["categories"]["lights"].contains("ms"));
	CHECK(j["estimatedMs"] == 75.0);
	CHECK(j["overMs"] == true);
	const json noMax = Assess(c, { Slot::kLights }, Limits{}, std::nullopt);
	CHECK(!noMax.contains("maxMsPerFrame"));
	CHECK(!noMax["categories"]["lights"].contains("cap"));
}

TEST_CASE("budget snapshots are disabled unless requested")
{
	SnapshotRequest request;
	std::string     error;
	CHECK(ParseSnapshotRequest(json::object(), request, error));
	CHECK(!request.enabled);
	CHECK(ParseSnapshotRequest(json{ { "budgetSnapshots", false } }, request, error));
	CHECK(!request.enabled);
	CHECK(ParseSnapshotRequest(json{ { "budgetSnapshots", true } }, request, error));
	CHECK(request.enabled);
	CHECK(request.top == kDefaultSnapshotRefs);
	CHECK(request.top == 10);
}

TEST_CASE("budget snapshot top is an integer 0..50 read only when snapshots are on")
{
	SnapshotRequest request;
	std::string     error;
	CHECK(ParseSnapshotRequest(json{ { "budgetSnapshots", true }, { "budgetTop", 0 } }, request, error));
	CHECK(request.top == 0);
	CHECK(ParseSnapshotRequest(json{ { "budgetSnapshots", true }, { "budgetTop", 50 } }, request, error));
	CHECK(request.top == 50);
	CHECK(ParseSnapshotRequest(json{ { "budgetSnapshots", true }, { "budgetTop", 7 } }, request, error));
	CHECK(request.top == 7);
	CHECK(ParseSnapshotRequest(json::parse(R"({"budgetSnapshots": true, "budgetTop": 9})"), request, error));
	CHECK(request.top == 9);

	CHECK(!ParseSnapshotRequest(json{ { "budgetSnapshots", true }, { "budgetTop", 51 } }, request, error));
	CHECK(error.find("budgetTop") != std::string::npos);
	CHECK(!ParseSnapshotRequest(json{ { "budgetSnapshots", true }, { "budgetTop", -1 } }, request, error));
	CHECK(error.find("budgetTop") != std::string::npos);
	CHECK(!ParseSnapshotRequest(json{ { "budgetSnapshots", true }, { "budgetTop", 2.5 } }, request, error));
	CHECK(error.find("budgetTop") != std::string::npos);
	CHECK(!ParseSnapshotRequest(json{ { "budgetSnapshots", true }, { "budgetTop", "3" } }, request, error));
	CHECK(error.find("budgetTop") != std::string::npos);

	CHECK(ParseSnapshotRequest(json{ { "budgetSnapshots", false }, { "budgetTop", 51 } }, request, error));
	CHECK(!request.enabled);
}

TEST_CASE("budget snapshots reject a non-boolean flag")
{
	SnapshotRequest request;
	std::string     error;
	CHECK(!ParseSnapshotRequest(json{ { "budgetSnapshots", "true" } }, request, error));
	CHECK(error.find("budgetSnapshots") != std::string::npos);
	CHECK(!ParseSnapshotRequest(json{ { "budgetSnapshots", 1 } }, request, error));
	CHECK(error.find("budgetSnapshots") != std::string::npos);
}

TEST_CASE("budget snapshot step reads the player cell's budget")
{
	const json step = SnapshotStep("cp1", 7);
	CHECK(step["tool"] == "inspect");
	CHECK(step["label"] == "budget:cp1");
	CHECK(step["args"]["kind"] == "budget");
	CHECK(step["args"]["scope"] == "cell");
	CHECK(step["args"]["limit"] == 7);
}
