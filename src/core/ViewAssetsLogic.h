#pragma once

#include "core/CoverageLogic.h"
#include "core/Json.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dvb::ViewAssetsLogic
{
	/// Raised when a key of the reply is renamed, removed or changes meaning; an added key leaves it.
	inline constexpr int kSchema = 1;

	inline constexpr std::size_t kDefaultLimit = 100;
	inline constexpr std::size_t kMaxLimit = 5000;

	struct Request
	{
		std::size_t limit = kDefaultLimit;  ///< objects, and entries of each summary
		bool        includeHidden = false;
		bool        files = true;
	};

	/// Reads the `inspect kind='assets'` arguments. Nullopt with a_error set when one is not of its type or out of range.
	std::optional<Request> Parse(const json& a_args, std::string& a_error);

	/// A model or texture path as the engine looks it up: backslashes, from a_root ("meshes" or "textures") on, which is put
	/// in front when the path does not hold it. Empty stays empty.
	std::string AssetPath(std::string_view a_path, std::string_view a_root);

	/// "visible", "partly" (something solid hides some of it), "hidden", "tooSmall" (it falls between the samples,
	/// or only its undrawn back faces the camera), "outside" (none of it is in the picture) or "unknown" (its triangles could
	/// not be read).
	std::string_view State(const Coverage::Count& a_count, bool a_readable);

	/// A count of samples as a share of the picture, rounded for output.
	double Share(std::uint32_t a_samples, std::size_t a_total);

	/// { inFrame, share, min, max, nearest }, as `refs` with onScreen gives it; null without a rectangle.
	json ScreenJson(const std::optional<ScreenBounds::Screen>& a_screen);

	/// The files or plugins behind a picture, each with the share of it that its shapes fill.
	class Tally
	{
	public:
		/// a_object: null for what the whole picture uses, such as the weather. a_role: how the file is used there (a texture's slot);
		/// empty for none. a_shape: the samples of a shape that uses the
		/// file more than once count once; pass one shape's files one after another.
		void Add(std::string_view a_name, std::uint32_t a_samples, std::optional<std::uint32_t> a_object, std::string_view a_role = {}, std::optional<std::uint32_t> a_shape = {});

		std::size_t Size() const { return m_entries.size(); }

		struct Entry
		{
			std::string                  name;  ///< spelled as it was first added
			std::uint64_t                samples = 0;
			std::size_t                  objects = 0;
			std::vector<std::string>     roles;
			std::optional<std::uint32_t> lastObject;
			std::optional<std::uint32_t> lastShape;
		};

		/// Largest share first, equal ones by name, at most a_limit.
		std::vector<Entry> Largest(std::size_t a_limit) const;

	private:
		std::map<std::string, Entry> m_entries;  // by lower-case name
	};

	/// { <a_nameKey>, share, objects, roles? } per entry. Shapes that overlap are counted twice, so a share stops at 1.
	json ToJson(const std::vector<Tally::Entry>& a_entries, std::size_t a_total, std::string_view a_nameKey, std::string_view a_roleKey = {});
}
