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

#pragma once

#include <string>
#include <string_view>

namespace ifd::text
{
	bool IsValidUtf8(std::string_view a_s);

	// Game strings are UTF-8 in most setups; some plugins carry Windows-1252.
	// Returns valid UTF-8 either way.
	std::string ToUtf8(std::string_view a_s);

	// Non-UTF-8 strings in a Russian / Polish / Asian game use that language's
	// Windows code page, not 1252: the game side sets a decoder for them.
	using LegacyDecoder = std::string (*)(std::string_view);
	void SetLegacyDecoder(LegacyDecoder a_fn);

	// "1 234 m" style distance from game units (1 unit ~ 1.428 cm).
	std::string Distance(float a_units);
}
