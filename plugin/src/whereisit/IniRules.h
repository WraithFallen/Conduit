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

// Reads distribution rules of Spell Perk Item Distributor (*_DISTR.ini) and
// Container Item Distributor (*_CID.ini). Only parsing: the game side resolves
// the forms and decides what to show.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ifd::rules
{
	struct Ident
	{
		std::string   plugin;    // empty for an EditorID
		std::uint32_t localId{ 0 };
		std::string   editorId;  // set when not a FormID
		bool Valid() const { return !editorId.empty() || (!plugin.empty() && localId); }
	};

	// "0x12345~Plugin.esp", "12345~Plugin.esp", "0x12345 - Plugin.esp", or an EditorID.
	Ident ParseIdent(std::string_view a_text);

	struct SpidRule
	{
		std::string type;     // Item, Outfit, DeathItem...
		Ident       form;
		std::string strings, forms, levels, traits, count, chance;
		int         line{ 0 };
		std::string raw;
	};

	// Rules whose type is Item, Outfit, DeathItem or SleepOutfit (the ones that can carry items).
	std::vector<SpidRule> ParseSpid(std::string_view a_text);

	struct CidRule
	{
		Ident       container;
		Ident       item;
		std::string count, location, keyword, chance;
		int         line{ 0 };
		std::string raw;
	};

	std::vector<CidRule> ParseCid(std::string_view a_text);

	std::string_view Trim(std::string_view a_s);
}
