#pragma once

#include "core/Json.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dvb::ProbeLogic
{
	inline constexpr std::size_t kMaxProbes = 32;
	inline constexpr std::size_t kDefaultFrames = 3600;
	inline constexpr std::size_t kMaxFrames = 36000;
	inline constexpr std::size_t kMaxNameLength = 64;

	/// 1 to kMaxNameLength characters from A-Z a-z 0-9 _ . : -
	bool ValidName(std::string_view a_name);

	/// One probe's value on one frame; `value` is NaN and `sourceFrame` -1 when the probe had none.
	struct Cell
	{
		float        value;
		std::int32_t sourceFrame;
	};

	struct Row
	{
		std::int32_t      frame = 0;
		double            gameMs = 0.0;
		std::vector<Cell> cells;
	};

	/// The newest `capacity` rows of a recording, one column per probe.
	class Ring
	{
	public:
		Ring(std::vector<std::string> a_names, std::size_t a_capacity);

		/// Appends a row. A frame at or before the last one is ignored, so a repeated tick never doubles a frame.
		bool Push(std::int32_t a_frame, double a_gameMs, std::vector<Cell> a_cells);

		void Clear();

		const std::vector<std::string>& Names() const { return m_names; }
		std::size_t                     Capacity() const { return m_capacity; }
		std::size_t                     Size() const { return m_rows.size(); }
		/// Rows pushed out of the ring to make room.
		std::uint64_t Dropped() const { return m_dropped; }
		/// Engine frames that passed between two rows with no row.
		std::uint64_t MissedFrames() const { return m_missed; }

		/// Rows with frame > a_sinceFrame, oldest first, at most a_limit (0 = all).
		std::vector<Row> Rows(std::optional<std::int32_t> a_sinceFrame, std::size_t a_limit) const;

	private:
		std::vector<std::string>    m_names;
		std::size_t                 m_capacity;
		std::deque<Row>             m_rows;
		std::uint64_t               m_dropped = 0;
		std::uint64_t               m_missed = 0;
		std::optional<std::int32_t> m_lastFrame;
	};

	/// `frame,gameMs,<name>...` then one line per row; a missing value is an empty field.
	/// With a_includeSource each probe is followed by a `<name>.srcFrame` column.
	std::string ToCsv(const std::vector<std::string>& a_names, const std::vector<Row>& a_rows, bool a_includeSource);

	/// `{ "columns": [...], "rows": [[frame, gameMs, v...], ...] }`; a missing value is null.
	json ToJson(const std::vector<std::string>& a_names, const std::vector<Row>& a_rows, bool a_includeSource);

	/// An optional integer argument: absent or null gives a_default; a non-integer or a value outside
	/// [a_minimum, a_maximum] throws std::invalid_argument, never wrapping or truncating.
	std::int64_t ParseIntegerArgument(const json& a_args, const char* a_name, std::int64_t a_default,
		std::int64_t a_minimum, std::int64_t a_maximum);
}
