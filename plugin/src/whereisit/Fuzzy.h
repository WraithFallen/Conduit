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

// Search-as-you-type matching for item names.

#include <string>
#include <string_view>
#include <vector>

namespace ifd::fuzzy
{
	// Lower case, accents removed (Latin), punctuation -> space, spaces collapsed.
	// UTF-8 in, UTF-8 out (non-Latin letters are lower-cased when simple).
	std::string Normalize(std::string_view a_utf8);

	// Score of a normalized name for a normalized query; < 0 = no match.
	// Higher is better: exact > prefix > every query word starts a name word >
	// substring > words found in any order > one typo per long word.
	int Score(std::string_view a_name, std::string_view a_query);

	// Same scoring with the query prepared once (no allocation per name): use it
	// to rank a large catalog on every key press.
	class Matcher
	{
	public:
		explicit Matcher(std::string a_normalizedQuery);
		Matcher(const Matcher&) = delete;  // _words point into _q
		Matcher& operator=(const Matcher&) = delete;
		int  Score(std::string_view a_normalizedName) const;
		bool Empty() const { return _q.empty(); }

	private:
		std::string                    _q;
		std::vector<std::string_view>  _words;
	};
}
