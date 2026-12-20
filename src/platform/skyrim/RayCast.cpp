#include "RayCast.h"

#include "FormLookup.h"
#include "core/GameText.h"
#include "core/MainThread.h"
#include "core/RayCastLogic.h"

#include <format>
#include <unordered_set>

namespace dvb::RayCast
{
	namespace
	{
		using RayCastLogic::Hit;
		using IgnoreSet = std::unordered_set<RE::FormID>;

		constexpr int   kMaxSkips = 8;
		constexpr float kStepPastIgnored = 1.0f;
		constexpr float kStepPastHit = 2.0f;

		RE::NiPoint3 ToPoint(const RayCastLogic::Vec3& a_v) { return { a_v[0], a_v[1], a_v[2] }; }

		RE::hkVector4 ToHavok(const RE::NiPoint3& a_point)
		{
			const float scale = RE::bhkWorld::GetWorldScale();
			return { a_point.x * scale, a_point.y * scale, a_point.z * scale, 0.0f };
		}

		/// Sets a_from to a_step past a_point toward a_to; false when a_to is nearer than that.
		bool StepPast(RE::NiPoint3& a_from, const RE::NiPoint3& a_point, const RE::NiPoint3& a_to, float a_step)
		{
			const RE::NiPoint3 rest = a_to - a_point;
			const float        length = rest.Length();
			if (length <= a_step)
				return false;
			a_from = a_point + rest * (a_step / length);
			return true;
		}

		/// The first collision from a_from to a_to that is not on an ignored reference; distance is left 0.
		Hit Cast(RE::TES* a_tes, RE::NiPoint3 a_from, const RE::NiPoint3& a_to, const IgnoreSet& a_ignore)
		{
			Hit out;
			while (out.skipped < kMaxSkips) {
				RE::bhkPickData pick;
				pick.rayInput.from = ToHavok(a_from);
				pick.rayInput.to = ToHavok(a_to);
				a_tes->Pick(pick);
				if (!pick.rayOutput.HasHit())
					return out;
				const RE::NiPoint3 point = a_from + (a_to - a_from) * pick.rayOutput.hitFraction;
				const auto*        ref = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
				if (ref && a_ignore.contains(ref->GetFormID())) {
					++out.skipped;
					if (!StepPast(a_from, point, a_to, kStepPastIgnored))
						return out;
					continue;
				}
				out.hit = true;
				out.point = { point.x, point.y, point.z };
				if (ref) {
					out.formId = std::format("0x{:08X}", ref->GetFormID());
					const auto* base = ref->GetBaseObject();
					const auto* model = base ? base->As<RE::TESModel>() : nullptr;
					if (const char* path = model ? model->GetModel() : nullptr; path && *path)
						out.model = FromGame(path);
				}
				return out;
			}
			out.exhausted = true;
			return out;
		}

		std::vector<Hit> CastRepeated(RE::TES* a_tes, const RayCastLogic::Ray& a_ray, const IgnoreSet& a_ignore, int a_repeat)
		{
			const RE::NiPoint3 origin = ToPoint(a_ray.from);
			const RE::NiPoint3 to = ToPoint(a_ray.to);
			RE::NiPoint3       from = origin;
			std::vector<Hit>   out;
			for (int i = 0; i < a_repeat; ++i) {
				Hit hit = Cast(a_tes, from, to, a_ignore);
				if (a_repeat > 1 && !hit.hit && !hit.exhausted)
					break;
				const bool         found = hit.hit;
				const RE::NiPoint3 point = ToPoint(hit.point);
				if (found)
					hit.distance = origin.GetDistance(point);
				out.push_back(std::move(hit));
				if (!found || !StepPast(from, point, to, kStepPastHit))
					break;
			}
			return out;
		}
	}

	json Handle(const json& a_args)
	{
		std::string error;
		const auto  request = RayCastLogic::Parse(a_args, error);
		if (!request)
			throw ToolError(400, "inspect ray: " + error);
		return MainThread::RunAndWait([request]() -> json {
			auto*       tes = RE::TES::GetSingleton();
			const auto* player = RE::PlayerCharacter::GetSingleton();
			if (!tes || !player || !player->GetParentCell())
				throw ToolError(409, "inspect ray: no loaded world");
			IgnoreSet ignore;
			for (const auto& arg : request->ignore) {
				const auto* form = FormLookup::LookupFormArg(arg);
				if (!form || !form->As<RE::TESObjectREFR>())
					throw ToolError(400, std::format("inspect ray: 'ignore' entry '{}' is not a reference", arg));
				ignore.insert(form->GetFormID());
			}
			std::vector<std::vector<Hit>> results;
			results.reserve(request->rays.size());
			for (const auto& ray : request->rays)
				results.push_back(CastRepeated(tes, ray, ignore, request->repeat));
			return RayCastLogic::ToJson(*request, results);
		});
	}
}
