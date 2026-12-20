#pragma once

#include "core/Json.h"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace dvb::RayCastLogic
{
	inline constexpr std::size_t kMaxRays = 8192;
	inline constexpr std::size_t kMaxHits = 65536;  ///< rays x repeat
	inline constexpr int         kMaxRepeat = 32;
	inline constexpr int         kMaxAround = 64;
	inline constexpr double      kMaxCoord = 1.0e7;

	using Vec3 = std::array<float, 3>;

	struct Ray
	{
		Vec3 from{};
		Vec3 to{};
	};

	enum class Field
	{
		kHit,
		kBlocked,  ///< hit or exhausted
		kDistance,
		kZ,
		kPoint,
		kFormId,
		kModel,
		kSkipped,
		kExhausted
	};

	struct Request
	{
		std::vector<Ray>         rays;
		std::vector<std::string> ignore;      ///< FormIDs or EditorIDs
		std::vector<Field>       fields;      ///< empty: one object per result
		int                      repeat = 1;  ///< hits listed per ray
	};

	/// Validates the `inspect kind='ray'` arguments and expands 'around' into rays. Nullopt with a_error set when one is
	/// missing, not of its type, or outside its range.
	std::optional<Request> Parse(const json& a_args, std::string& a_error);

	struct Hit
	{
		bool        hit = false;
		bool        exhausted = false;  ///< the skip budget ran out before a result
		int         skipped = 0;
		float       distance = 0.0f;
		Vec3        point{};
		std::string formId;  ///< empty: no reference (terrain)
		std::string model;
	};

	/// The reply for each ray's results: one object per ray under "rays", or with fields one array per field. A request with
	/// repeat > 1 holds an array of results per ray in either shape.
	json ToJson(const Request& a_request, const std::vector<std::vector<Hit>>& a_results);
}
