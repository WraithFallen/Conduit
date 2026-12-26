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

// Every item the player could own, with names prepared for search-as-you-type.
// Built once, the first time the window opens.

namespace ifd::catalog
{
	enum class Kind : std::uint8_t
	{
		kArmor,
		kClothing,
		kJewelry,
		kWeapon,
		kAmmo,
		kPotion,
		kFood,
		kIngredient,
		kBook,
		kScroll,
		kSoulGem,
		kKey,
		kMisc,
		kLight,
		kCount
	};

	struct Item
	{
		RE::FormID  id{ 0 };
		Kind        kind{ Kind::kMisc };
		std::string name;    // UTF-8, as shown
		std::string norm;    // normalized for matching
		std::string plugin;  // file that defines it
	};

	void               EnsureBuilt();  // game thread
	bool               Ready();
	const Item*        Find(RE::FormID a_id);
	std::size_t        Size();
	std::span<const Item> All();  // every item, in no particular order

	// Best matches for a query; a_kindMask bit i = Kind i allowed (all bits = any).
	// Ranked by fuzzy score, then items the player owns, then name.
	std::vector<const Item*> Suggest(std::string_view a_query, std::uint32_t a_kindMask, std::size_t a_max, std::vector<int>* a_scores = nullptr);

	// NPCs, one entry per name ("Bandit Marauder" = every base with that name)
	struct Npc
	{
		std::string             name;
		std::string             norm;
		std::vector<RE::FormID> ids;      // unique ones first
		bool                    unique{ false };
		std::string             plugin;   // of the first base
	};
	const Npc*              NpcOf(RE::FormID a_npc);       // by any of its bases
	const Npc*              NpcNamed(std::string_view a_name);
	std::vector<const Npc*> SuggestNpcs(std::string_view a_query, std::size_t a_max, std::vector<int>* a_scores = nullptr);

	Kind KindOf(RE::TESForm* a_form);
}
