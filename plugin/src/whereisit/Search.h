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

// "How do I get this item?" computed on demand in a background thread, from
// the game data in memory (after every patcher ran) and the world index.

#include "World.h"

namespace ifd::search
{
	enum class Kind : std::uint8_t
	{
		kWorld,      // lying in the world
		kContainer,  // in a container
		kNpc,        // carried / worn / dropped by an NPC
		kVendor,     // sold by a merchant
		kRecipe,     // crafted
		kHarvest,    // picked from a plant
		kSpid,       // given to NPCs by Spell Perk Item Distributor
		kCid,        // added to containers by Container Item Distributor
		kCount
	};

	// how an NPC holds it
	inline constexpr std::uint8_t kViaInventory = 1, kViaOutfit = 2, kViaDeath = 4, kViaLeveledNpc = 8, kViaTemplate = 16;

	struct Part
	{
		RE::FormID    item{ 0 };
		std::uint32_t count{ 0 };
		std::string   name;
	};

	struct Condition
	{
		std::string text;
		RE::FormID  link{ 0 };  // item or book to look for, if any
	};

	struct Recipe
	{
		RE::FormID             cobj{ 0 };
		RE::FormID             created{ 0 };
		std::string            createdName;
		std::uint16_t          yield{ 1 };
		std::string            bench;
		bool                   temper{ false };
		std::vector<Part>      parts;
		std::vector<Condition> conditions;
	};

	struct Source
	{
		Kind                      kind{ Kind::kWorld };
		RE::FormID                holder{ 0 };       // NPC / container / plant base, or faction for vendors
		std::string               title;
		std::string               detail;
		double                    chance{ 1.0 };     // per roll / per container at the player's level
		std::uint16_t             minLevel{ 1 };
		bool                      guaranteed{ false };
		std::uint32_t             count{ 1 };
		std::uint8_t              via{ 0 };
		std::uint32_t             variants{ 1 };     // merged bases with the same name
		bool                      grouped{ false };  // summary of generic sources (bandits, random chests...)
		std::vector<std::string>  members;          // names inside a group, most likely first
		std::vector<std::string>  npcs;             // SPID: the NPCs a rule names (editor ID, name or form)
		std::vector<world::Place> places;
		Recipe                    recipe;           // kRecipe
	};

	struct Result
	{
		RE::FormID          target{ 0 };
		std::uint16_t       playerLevel{ 1 };
		std::vector<Source> sources;
		std::vector<Recipe> usedIn;   // recipes that use it
		std::vector<Recipe> temper;   // improving it
		bool                placesPending{ false };  // world index not ready when computed
		double              ms{ 0 };
		std::uint64_t       gen{ 0 };   // the Start that produced it (Conduit)
	};

	// Starts a search (replaces any running one). Game thread.
	// ---- what an NPC gives ----
	struct Loot
	{
		RE::FormID    item{ 0 };
		double        chance{ 1.0 };   // at the player's level
		std::uint16_t minLevel{ 1 };
		std::uint32_t count{ 1 };
	};
	struct NpcPage
	{
		std::string               name;
		bool                      unique{ false };
		std::size_t               bases{ 0 };
		std::uint16_t             playerLevel{ 1 };
		std::string               plugin;   // file that defines the first base
		std::string               race;
		std::string               cls;      // class
		bool                      female{ false };
		bool                      essential{ false };
		bool                      protect{ false };
		bool                      levelMult{ false };  // levels with the player
		std::uint16_t             level{ 0 }, levelMin{ 0 }, levelMax{ 0 };
		std::vector<Loot>         worn;     // default outfit
		std::vector<Loot>         carried;  // inventory (looted from the body)
		std::vector<Loot>         death;    // death item
		std::vector<Loot>         sold;     // merchant chest
		std::vector<world::Place> places;
	};
	// a_ids: the bases sharing one name (catalog::Npc::ids). Game data only, ~1 ms.
	NpcPage InspectNpc(const std::vector<RE::FormID>& a_ids);

	std::uint64_t Start(RE::FormID a_target);   // returns the request token the Result will carry
	bool Busy();
	std::shared_ptr<const Result> Current();
}
