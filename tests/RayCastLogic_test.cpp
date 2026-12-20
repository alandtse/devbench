#include "test_framework.h"

#include "core/RayCastLogic.h"

#include <cmath>

using dvb::json;
using namespace dvb::RayCastLogic;

namespace
{
	const json kRay = json::array({ 0, 0, 100, 0, 0, -100 });

	json Args(const json& a_extra = json::object())
	{
		json args{ { "rays", json::array({ kRay }) } };
		args.update(a_extra);
		return args;
	}

	std::optional<Request> Parsed(const json& a_args)
	{
		std::string error;
		auto        request = Parse(a_args, error);
		CHECK(request.has_value() == error.empty());
		return request;
	}

	Hit HitAt(float a_z)
	{
		Hit hit;
		hit.hit = true;
		hit.point = { 1.0f, 2.0f, a_z };
		return hit;
	}

	Hit Exhausted()
	{
		Hit hit;
		hit.exhausted = true;
		hit.skipped = 8;
		return hit;
	}
}

TEST_CASE("a ray request needs 1..8192 rays of six numbers in range")
{
	const auto ok = Parsed(Args());
	CHECK(ok.has_value());
	CHECK(ok->rays.size() == 1);
	CHECK(ok->rays[0].from[2] == 100.0f);
	CHECK(ok->rays[0].to[2] == -100.0f);
	CHECK(ok->repeat == 1);
	CHECK(!Parsed(json::object()));
	CHECK(!Parsed(json{ { "rays", json::array() } }));
	CHECK(!Parsed(json{ { "rays", "x" } }));
	CHECK(!Parsed(json{ { "rays", json::array({ json::array({ 0, 0, 0, 1, 1 }) }) } }));
	CHECK(!Parsed(json{ { "rays", json::array({ json::array({ 0, 0, 0, 1, 1, "x" }) }) } }));
	CHECK(!Parsed(json{ { "rays", json::array({ json::array({ 0, 0, 1e39, 0, 0, 0 }) }) } }));
	CHECK(!Parsed(json{ { "rays", json::array({ json::array({ 0, 0, 0, 2e7, 0, 0 }) }) } }));
	CHECK(Parsed(json{ { "rays", json(8192, kRay) } }).has_value());
	CHECK(!Parsed(json{ { "rays", json(8193, kRay) } }));
}

TEST_CASE("ray fields are known names, each once")
{
	const auto ok = Parsed(Args({ { "fields", { "z", "hit" } } }));
	CHECK(ok.has_value());
	CHECK((ok->fields == std::vector<Field>{ Field::kZ, Field::kHit }));
	CHECK(!Parsed(Args({ { "fields", json::array() } })));
	CHECK(!Parsed(Args({ { "fields", "hit" } })));
	CHECK(!Parsed(Args({ { "fields", { "hit", "hit" } } })));
	CHECK(!Parsed(Args({ { "fields", { "Hit" } } })));
	CHECK(!Parsed(Args({ { "fields", { 3 } } })));
}

TEST_CASE("ray repeat is 1..32 and bounds rays x repeat")
{
	CHECK(Parsed(Args({ { "repeat", 32 } }))->repeat == 32);
	CHECK(!Parsed(Args({ { "repeat", 0 } })));
	CHECK(!Parsed(Args({ { "repeat", 33 } })));
	CHECK(!Parsed(Args({ { "repeat", 4294967297 } })));
	CHECK(!Parsed(Args({ { "repeat", 1.5 } })));
	CHECK(Parsed(json{ { "rays", json(4096, kRay) }, { "repeat", 16 } }).has_value());
	CHECK(!Parsed(json{ { "rays", json(4097, kRay) }, { "repeat", 16 } }));
}

TEST_CASE("ray ignore is an array of strings")
{
	const auto ok = Parsed(Args({ { "ignore", { "0x14", "SomeRef" } } }));
	CHECK(ok.has_value());
	CHECK(ok->ignore.size() == 2);
	CHECK(!Parsed(Args({ { "ignore", "0x14" } })));
	CHECK(!Parsed(Args({ { "ignore", { 20 } } })));
}

TEST_CASE("ray around casts n horizontal rays per point, the first toward +y, then clockwise")
{
	const json point = json::array({ 10, 20, 30 });
	const auto ok = Parsed(json{ { "rays", json::array({ point, point }) }, { "around", { { "n", 4 }, { "length", 100 } } } });
	CHECK(ok.has_value());
	CHECK(ok->rays.size() == 8);
	const float want[4][2] = { { 10.0f, 120.0f }, { 110.0f, 20.0f }, { 10.0f, -80.0f }, { -90.0f, 20.0f } };
	for (std::size_t i = 0; i < 4; ++i) {
		const auto& ray = ok->rays[i];
		CHECK((ray.from == Vec3{ 10.0f, 20.0f, 30.0f }));
		CHECK(std::abs(ray.to[0] - want[i][0]) < 1e-3f);
		CHECK(std::abs(ray.to[1] - want[i][1]) < 1e-3f);
		CHECK(ray.to[2] == 30.0f);
	}
	for (const json& around : { json(8), json{ { "n", 8 } }, json{ { "n", 0 }, { "length", 10 } }, json{ { "n", 65 }, { "length", 10 } }, json{ { "n", 8 }, { "length", 0 } } })
		CHECK(!Parsed(json{ { "rays", json::array({ point }) }, { "around", around } }));
	CHECK(!Parsed(Args({ { "around", { { "n", 8 }, { "length", 10 } } } })));
	CHECK(!Parsed(json{ { "rays", json(1025, point) }, { "around", { { "n", 8 }, { "length", 10 } } } }));
}

TEST_CASE("a ray reply without fields has one object per ray")
{
	Hit hit = HitAt(3.0f);
	hit.distance = 5.0f;
	hit.formId = "0x00000014";
	const json out = ToJson(Request{}, { { hit }, { Hit{} } });
	CHECK(out["count"] == 2);
	CHECK(out["rays"][0]["hit"] == true);
	CHECK(out["rays"][0]["distance"] == 5.0f);
	CHECK((out["rays"][0]["point"] == json::array({ 1.0f, 2.0f, 3.0f })));
	CHECK(out["rays"][0]["formId"] == "0x00000014");
	CHECK(out["rays"][0]["model"].is_null());
	CHECK(out["rays"][1]["hit"] == false);
	CHECK(out["rays"][1]["point"].is_null());
	CHECK(out["rays"][1]["distance"].is_null());
}

TEST_CASE("a ray reply with fields has one array per field, and exhausted counts as blocked")
{
	Request request;
	request.fields = { Field::kBlocked, Field::kZ };
	const json out = ToJson(request, { { HitAt(7.5f) }, { Exhausted() }, { Hit{} } });
	CHECK((out["blocked"] == json::array({ true, true, false })));
	CHECK((out["z"] == json::array({ 7.5f, nullptr, nullptr })));
	CHECK(!out.contains("rays"));
	CHECK(!out.contains("hit"));
}

TEST_CASE("a repeated ray lists its results, ending with an exhausted one or empty when nothing was hit")
{
	Request request;
	request.repeat = 16;
	request.fields = { Field::kZ, Field::kExhausted };
	const json out = ToJson(request, { { HitAt(100.0f), HitAt(40.0f) }, {}, { HitAt(9.0f), Exhausted() } });
	CHECK((out["z"][0] == json::array({ 100.0f, 40.0f })));
	CHECK(out["z"][1].is_array());
	CHECK(out["z"][1].empty());
	CHECK((out["z"][2] == json::array({ 9.0f, nullptr })));
	CHECK((out["exhausted"][2] == json::array({ false, true })));
	request.fields.clear();
	CHECK(ToJson(request, { { HitAt(1.0f), HitAt(0.0f) } })["rays"][0].size() == 2);
}
