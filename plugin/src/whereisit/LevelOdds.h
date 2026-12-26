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

// Chance that one roll of a leveled list gives a target item, and the lowest
// player level where it can happen. Engine rules (LVLI flags):
//  1 = calculate from all levels <= player level (else only the highest level <= player)
//  2 = calculate for each item in count
//  4 = use all

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace ifd::odds
{
	inline constexpr std::uint8_t kAllLevels = 1;
	inline constexpr std::uint8_t kEachItem = 2;
	inline constexpr std::uint8_t kUseAll = 4;

	struct Entry
	{
		std::uint32_t child{ 0 };
		std::uint16_t level{ 1 };
		std::uint16_t count{ 1 };
	};

	struct List
	{
		std::uint8_t       chanceNone{ 0 };  // percent
		std::uint8_t       flags{ 0 };
		std::vector<Entry> entries;
	};

	// Returns the list for a FormID, or nullptr if it is not a leveled list.
	using ListGetter = std::function<const List*(std::uint32_t)>;

	struct Result
	{
		double        chance{ 0.0 };     // 0..1 at the given player level
		std::uint16_t minLevel{ 0xFFFF }; // 0xFFFF = never
		bool Possible() const { return minLevel != 0xFFFF; }
	};

	class Calculator
	{
	public:
		Calculator(ListGetter a_get, std::uint16_t a_playerLevel) :
			_get(std::move(a_get)), _level(a_playerLevel) {}

		Result Of(std::uint32_t a_list, std::uint32_t a_target);

		// Everything a list can give (non-list leaves), with the chance to get each
		// at the player's level and the lowest level it can appear at.
		using LeafMap = std::unordered_map<std::uint32_t, Result>;
		const LeafMap& Leaves(std::uint32_t a_list);

	private:
		Result Rec(std::uint32_t a_list, std::uint32_t a_target, int a_depth);

		ListGetter                                  _get;
		std::uint16_t                               _level;
		std::unordered_map<std::uint64_t, Result>   _memo;
		std::unordered_map<std::uint32_t, bool>     _onStack;
		std::unordered_map<std::uint32_t, LeafMap>  _leaves;
		LeafMap                                     _empty;
		const LeafMap& LeavesRec(std::uint32_t a_list, int a_depth);
	};
}
