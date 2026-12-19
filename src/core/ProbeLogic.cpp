#include "core/ProbeLogic.h"

#include "core/VRInputState.h"

#include <cmath>
#include <format>
#include <limits>

namespace dvb::ProbeLogic
{
	namespace
	{
		bool NameChar(char a_c)
		{
			return (a_c >= 'A' && a_c <= 'Z') || (a_c >= 'a' && a_c <= 'z') || (a_c >= '0' && a_c <= '9') ||
			       a_c == '_' || a_c == '.' || a_c == ':' || a_c == '-';
		}
	}

	bool ValidName(std::string_view a_name)
	{
		if (a_name.empty() || a_name.size() > kMaxNameLength || a_name.ends_with(".srcFrame"))
			return false;
		for (const char c : a_name)
			if (!NameChar(c))
				return false;
		return true;
	}

	Ring::Ring(std::vector<std::string> a_names, std::size_t a_capacity) :
		m_names(std::move(a_names)), m_capacity(a_capacity ? a_capacity : 1)
	{}

	bool Ring::Push(std::int32_t a_frame, double a_gameMs, std::vector<Cell> a_cells)
	{
		if (m_lastFrame && a_frame <= *m_lastFrame)
			return false;
		if (m_lastFrame && a_frame - *m_lastFrame > 1)
			m_missed += static_cast<std::uint64_t>(a_frame - *m_lastFrame - 1);
		m_lastFrame = a_frame;
		a_cells.resize(m_names.size(), Cell{ std::numeric_limits<float>::quiet_NaN(), -1 });
		if (m_rows.size() == m_capacity) {
			m_rows.pop_front();
			++m_dropped;
		}
		m_rows.push_back(Row{ a_frame, a_gameMs, std::move(a_cells) });
		return true;
	}

	void Ring::Clear()
	{
		m_rows.clear();
		m_dropped = 0;
		m_missed = 0;
		m_lastFrame.reset();
	}

	std::vector<Row> Ring::Rows(std::optional<std::int32_t> a_sinceFrame, std::size_t a_limit) const
	{
		std::vector<Row> out;
		for (const auto& row : m_rows) {
			if (a_sinceFrame && row.frame <= *a_sinceFrame)
				continue;
			if (a_limit && out.size() >= a_limit)
				break;
			out.push_back(row);
		}
		return out;
	}

	std::string ToCsv(const std::vector<std::string>& a_names, const std::vector<Row>& a_rows, bool a_includeSource)
	{
		std::string out = "frame,gameMs";
		for (const auto& name : a_names) {
			out += ',' + name;
			if (a_includeSource)
				out += ',' + name + ".srcFrame";
		}
		out += '\n';
		for (const auto& row : a_rows) {
			out += std::format("{},{}", row.frame, row.gameMs);
			for (const auto& cell : row.cells) {
				out += ',';
				if (std::isfinite(cell.value))
					out += std::format("{}", cell.value);
				if (a_includeSource) {
					out += ',';
					if (cell.sourceFrame >= 0)
						out += std::format("{}", cell.sourceFrame);
				}
			}
			out += '\n';
		}
		return out;
	}

	json ToJson(const std::vector<std::string>& a_names, const std::vector<Row>& a_rows, bool a_includeSource)
	{
		json columns = json::array({ "frame", "gameMs" });
		for (const auto& name : a_names) {
			columns.push_back(name);
			if (a_includeSource)
				columns.push_back(name + ".srcFrame");
		}
		json rows = json::array();
		for (const auto& row : a_rows) {
			json r = json::array({ row.frame, row.gameMs });
			for (const auto& cell : row.cells) {
				r.push_back(std::isfinite(cell.value) ? json(cell.value) : json(nullptr));
				if (a_includeSource)
					r.push_back(cell.sourceFrame >= 0 ? json(cell.sourceFrame) : json(nullptr));
			}
			rows.push_back(std::move(r));
		}
		return json{ { "columns", std::move(columns) }, { "rows", std::move(rows) } };
	}

	std::int64_t ParseIntegerArgument(const json& a_args, const char* a_name, std::int64_t a_default,
		std::int64_t a_minimum, std::int64_t a_maximum)
	{
		if (const auto it = a_args.find(a_name); it == a_args.end() || it->is_null())
			return a_default;
		return ParseBoundedIntegerArgument(a_args, a_name, a_default, a_minimum, a_maximum);
	}
}
