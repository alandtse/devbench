#include "core/ViewAssetsLogic.h"

#include "core/TextCase.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace dvb::ViewAssetsLogic
{
	namespace
	{
		constexpr std::uint32_t kEnoughToTell = 2;  // fewer samples than this and "hidden" could be chance
		constexpr double        kShareSteps = 1.0e6;

		bool ReadFlag(const json& a_args, const char* a_name, bool& a_out, std::string& a_error)
		{
			const auto it = a_args.find(a_name);
			if (it == a_args.end())
				return true;
			if (!it->is_boolean()) {
				a_error = std::format("'{}' must be a boolean", a_name);
				return false;
			}
			a_out = it->get<bool>();
			return true;
		}
	}

	std::optional<Request> Parse(const json& a_args, std::string& a_error)
	{
		Request out;
		if (const auto it = a_args.find("limit"); it != a_args.end()) {
			if (!it->is_number_integer() || it->get<std::int64_t>() < 0 || it->get<std::int64_t>() > static_cast<std::int64_t>(kMaxLimit)) {
				a_error = std::format("'limit' must be an integer 0..{}", kMaxLimit);
				return std::nullopt;
			}
			out.limit = it->get<std::size_t>();
		}
		if (!ReadFlag(a_args, "includeHidden", out.includeHidden, a_error) || !ReadFlag(a_args, "files", out.files, a_error))
			return std::nullopt;
		return out;
	}

	std::string AssetPath(std::string_view a_path, std::string_view a_root)
	{
		if (a_path.empty())
			return {};
		std::string path(a_path);
		std::ranges::replace(path, '/', '\\');
		const auto lower = ToLower(path);
		const auto root = ToLower(a_root) + "\\";
		if (lower.starts_with(root))
			return path;
		if (const auto at = lower.find("\\" + root); at != std::string::npos)
			return path.substr(at + 1);
		return std::string(a_root) + "\\" + path;
	}

	std::string_view State(const Coverage::Count& a_count, bool a_readable)
	{
		if (!a_readable)
			return "unknown";
		if (a_count.visible == 0 && (!a_count.screen || !ScreenBounds::InFrame(*a_count.screen)))
			return "outside";
		if (a_count.visible == 0)
			return a_count.drawn < kEnoughToTell ? "tooSmall" : "hidden";
		return a_count.visible < a_count.drawn ? "partly" : "visible";
	}

	double Share(std::uint32_t a_samples, std::size_t a_total)
	{
		if (a_total == 0)
			return 0.0;
		return std::round(static_cast<double>(a_samples) / static_cast<double>(a_total) * kShareSteps) / kShareSteps;
	}

	json ScreenJson(const std::optional<ScreenBounds::Screen>& a_screen)
	{
		if (!a_screen)
			return nullptr;
		return json{
			{ "inFrame", ScreenBounds::InFrame(*a_screen) },
			{ "share", ScreenBounds::Share(*a_screen) },
			{ "min", a_screen->min },
			{ "max", a_screen->max },
			{ "nearest", a_screen->nearest },
		};
	}

	void Tally::Add(std::string_view a_name, std::uint32_t a_samples, std::optional<std::uint32_t> a_object, std::string_view a_role, std::optional<std::uint32_t> a_shape)
	{
		if (a_name.empty())
			return;
		auto& entry = m_entries[ToLower(a_name)];
		if (entry.name.empty())
			entry.name = a_name;
		if (a_object && entry.lastObject != a_object) {
			++entry.objects;
			entry.lastObject = a_object;
		}
		if (!a_shape || entry.lastShape != a_shape)
			entry.samples += a_samples;
		entry.lastShape = a_shape;
		if (!a_role.empty() && std::ranges::find(entry.roles, a_role) == entry.roles.end())
			entry.roles.emplace_back(a_role);
	}

	std::vector<Tally::Entry> Tally::Largest(std::size_t a_limit) const
	{
		std::vector<Entry> out;
		out.reserve(m_entries.size());
		for (const auto& [key, entry] : m_entries)
			out.push_back(entry);
		std::ranges::stable_sort(out, [](const Entry& a, const Entry& b) { return a.samples > b.samples; });
		if (out.size() > a_limit)
			out.resize(a_limit);
		return out;
	}

	json ToJson(const std::vector<Tally::Entry>& a_entries, std::size_t a_total, std::string_view a_nameKey, std::string_view a_roleKey)
	{
		json out = json::array();
		for (const auto& entry : a_entries) {
			const auto samples = static_cast<std::uint32_t>(std::min<std::uint64_t>(entry.samples, a_total));
			json       j{ { std::string(a_nameKey), entry.name }, { "share", Share(samples, a_total) }, { "objects", entry.objects } };
			if (!a_roleKey.empty())
				j[std::string(a_roleKey)] = entry.roles;
			out.push_back(std::move(j));
		}
		return out;
	}
}
