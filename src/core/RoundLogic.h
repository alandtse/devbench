#pragma once

#include <cmath>

namespace dvb
{
	/// Rounds a_value to Decimals places (half away from zero).
	template <int Decimals>
	inline double RoundTo(double a_value)
	{
		static_assert(Decimals >= 0 && Decimals <= 9);
		constexpr double scale = [] {
			double s = 1.0;
			for (int i = 0; i < Decimals; ++i)
				s *= 10.0;
			return s;
		}();
		return std::round(a_value * scale) / scale;
	}
}
