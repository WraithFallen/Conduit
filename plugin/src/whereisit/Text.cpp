// Item Finder
// Copyright (C) 2026 uniwars
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#include "Text.h"

#include <cstdint>
#include <cstdio>

namespace ifd::text
{
	bool IsValidUtf8(std::string_view a_s)
	{
		std::size_t i = 0;
		while (i < a_s.size()) {
			const auto c = static_cast<std::uint8_t>(a_s[i]);
			const int  n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
			if (n < 0) return false;
			for (int k = 1; k <= n; ++k) {
				if (i + k >= a_s.size() || (static_cast<std::uint8_t>(a_s[i + k]) >> 6) != 2) return false;
			}
			i += n + 1;
		}
		return true;
	}

	namespace
	{
		LegacyDecoder g_legacy{ nullptr };
	}

	void SetLegacyDecoder(LegacyDecoder a_fn) { g_legacy = a_fn; }

	std::string ToUtf8(std::string_view a_s)
	{
		if (IsValidUtf8(a_s)) return std::string(a_s);
		if (g_legacy) {
			auto s = g_legacy(a_s);
			if (!s.empty()) return s;
		}
		// Windows-1252 -> UTF-8 (0x80-0x9F table, rest = Latin-1)
		static const char16_t k80[32] = { 0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD,
			0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178 };
		std::string out;
		out.reserve(a_s.size() + 8);
		for (char ch : a_s) {
			const auto c = static_cast<std::uint8_t>(ch);
			char32_t   cp = c < 0x80 ? c : (c < 0xA0 ? k80[c - 0x80] : c);
			if (cp < 0x80) {
				out.push_back(static_cast<char>(cp));
			} else if (cp < 0x800) {
				out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
				out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
			} else {
				out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
				out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
				out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
			}
		}
		return out;
	}

	std::string Distance(float a_units)
	{
		const double m = a_units * 0.01428;
		char         buf[32];
		if (m < 1000.0) {
			std::snprintf(buf, sizeof(buf), "%.0f m", m);
		} else {
			std::snprintf(buf, sizeof(buf), "%.1f km", m / 1000.0);
		}
		return buf;
	}
}
