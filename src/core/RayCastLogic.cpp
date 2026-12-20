#include "core/RayCastLogic.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <iterator>
#include <numbers>
#include <span>
#include <string_view>
#include <utility>

namespace dvb::RayCastLogic
{
	namespace
	{
		constexpr std::pair<std::string_view, Field> kFields[] = {
			{ "hit", Field::kHit },
			{ "blocked", Field::kBlocked },
			{ "distance", Field::kDistance },
			{ "z", Field::kZ },
			{ "point", Field::kPoint },
			{ "formId", Field::kFormId },
			{ "model", Field::kModel },
			{ "skipped", Field::kSkipped },
			{ "exhausted", Field::kExhausted },
		};

		bool IsIntIn(const json& a_value, int a_min, int a_max)
		{
			return a_value.is_number_integer() && a_value.get<std::int64_t>() >= a_min && a_value.get<std::int64_t>() <= a_max;
		}

		bool ReadCoords(const json& a_entry, std::span<float> a_out)
		{
			if (!a_entry.is_array() || a_entry.size() != a_out.size())
				return false;
			for (std::size_t i = 0; i < a_out.size(); ++i) {
				if (!a_entry[i].is_number() || !(std::abs(a_entry[i].get<double>()) <= kMaxCoord))
					return false;
				a_out[i] = a_entry[i].get<float>();
			}
			return true;
		}

		json Value(const Hit& a_hit, Field a_field)
		{
			switch (a_field) {
			case Field::kHit:
				return a_hit.hit;
			case Field::kBlocked:
				return a_hit.hit || a_hit.exhausted;
			case Field::kDistance:
				return a_hit.hit ? json(a_hit.distance) : json(nullptr);
			case Field::kZ:
				return a_hit.hit ? json(a_hit.point[2]) : json(nullptr);
			case Field::kPoint:
				return a_hit.hit ? json(a_hit.point) : json(nullptr);
			case Field::kFormId:
				return a_hit.formId.empty() ? json(nullptr) : json(a_hit.formId);
			case Field::kModel:
				return a_hit.model.empty() ? json(nullptr) : json(a_hit.model);
			case Field::kSkipped:
				return a_hit.skipped;
			case Field::kExhausted:
				return a_hit.exhausted;
			}
			return nullptr;
		}

		json Object(const Hit& a_hit)
		{
			json out = json::object();
			for (const auto& [name, field] : kFields)
				if (field != Field::kBlocked && field != Field::kZ)
					out[std::string(name)] = Value(a_hit, field);
			return out;
		}

		template <class Fn>
		json PerRay(const std::vector<std::vector<Hit>>& a_results, bool a_repeat, Fn a_value)
		{
			json out = json::array();
			for (const auto& hits : a_results) {
				if (!a_repeat) {
					out.push_back(a_value(hits.empty() ? Hit{} : hits.front()));
					continue;
				}
				json all = json::array();
				for (const auto& hit : hits)
					all.push_back(a_value(hit));
				out.push_back(std::move(all));
			}
			return out;
		}
	}

	std::optional<Request> Parse(const json& a_args, std::string& a_error)
	{
		const auto fail = [&a_error](std::string a_message) {
			a_error = std::move(a_message);
			return std::nullopt;
		};
		Request out;

		int    around = 0;
		double length = 0.0;
		if (const auto it = a_args.find("around"); it != a_args.end()) {
			const json n = it->is_object() ? it->value("n", json()) : json();
			const json l = it->is_object() ? it->value("length", json()) : json();
			if (!IsIntIn(n, 1, kMaxAround) || !l.is_number() || !(l.get<double>() > 0.0 && l.get<double>() <= kMaxCoord))
				return fail(std::format("'around' must be {{\"n\": 1..{}, \"length\": above 0, at most {:g}}}", kMaxAround, kMaxCoord));
			around = n.get<int>();
			length = l.get<double>();
		}

		if (const auto it = a_args.find("repeat"); it != a_args.end()) {
			if (!IsIntIn(*it, 1, kMaxRepeat))
				return fail(std::format("'repeat' must be an integer 1..{}", kMaxRepeat));
			out.repeat = it->get<int>();
		}

		if (const auto it = a_args.find("fields"); it != a_args.end()) {
			for (const auto& name : it->is_array() ? *it : json::array()) {
				const auto found = std::ranges::find_if(kFields, [&](const auto& a_entry) { return name.is_string() && name.get_ref<const std::string&>() == a_entry.first; });
				if (found == std::end(kFields) || std::ranges::find(out.fields, found->second) != out.fields.end())
					return fail(std::format("'fields' has an unknown or repeated entry: {}", Dump(name)));
				out.fields.push_back(found->second);
			}
			if (out.fields.empty())
				return fail("'fields' must be a non-empty array of field names");
		}

		if (const auto it = a_args.find("ignore"); it != a_args.end()) {
			if (!it->is_array() || !std::ranges::all_of(*it, [](const json& a_entry) { return a_entry.is_string(); }))
				return fail("'ignore' must be an array of FormIDs or EditorIDs");
			out.ignore = it->get<std::vector<std::string>>();
		}

		const auto        rays = a_args.find("rays");
		const std::size_t entries = rays != a_args.end() && rays->is_array() ? rays->size() : 0;
		const std::size_t total = entries * static_cast<std::size_t>(std::max(around, 1));
		if (total == 0 || total > kMaxRays)
			return fail(std::format("'rays' must be an array that makes 1..{} rays", kMaxRays));
		if (total * static_cast<std::size_t>(out.repeat) > kMaxHits)
			return fail(std::format("rays x 'repeat' must be at most {}", kMaxHits));
		out.rays.reserve(total);
		for (const auto& entry : *rays) {
			if (around == 0) {
				std::array<float, 6> v{};
				if (!ReadCoords(entry, v))
					return fail(std::format("each ray must be [fx,fy,fz,tx,ty,tz], numbers within +-{:g}", kMaxCoord));
				out.rays.push_back({ { v[0], v[1], v[2] }, { v[3], v[4], v[5] } });
				continue;
			}
			Vec3 p{};
			if (!ReadCoords(entry, p))
				return fail(std::format("with 'around' each entry must be a point [x,y,z], numbers within +-{:g}", kMaxCoord));
			for (int i = 0; i < around; ++i) {
				const double angle = 2.0 * std::numbers::pi * i / around;
				out.rays.push_back({ p, { static_cast<float>(p[0] + length * std::sin(angle)), static_cast<float>(p[1] + length * std::cos(angle)), p[2] } });
			}
		}
		return out;
	}

	json ToJson(const Request& a_request, const std::vector<std::vector<Hit>>& a_results)
	{
		const bool repeat = a_request.repeat > 1;
		json       out{ { "count", a_results.size() } };
		if (a_request.fields.empty())
			out["rays"] = PerRay(a_results, repeat, Object);
		for (const auto& [name, field] : kFields)
			if (std::ranges::find(a_request.fields, field) != a_request.fields.end())
				out[std::string(name)] = PerRay(a_results, repeat, [field](const Hit& a_hit) { return Value(a_hit, field); });
		return out;
	}
}
