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

// Where things are placed in the world, read from the plugin files once (the
// engine only keeps loaded cells in memory). Built on demand in a background
// thread; nothing runs before the first search that needs it.

namespace ifd::world
{
	struct Place
	{
		RE::FormID    ref{ 0 };
		RE::FormID    base{ 0 };
		RE::FormID    cell{ 0 };
		RE::FormID    world{ 0 };   // 0 = interior
		RE::NiPoint3  pos;
		std::uint32_t flags{ 0 };   // record flags (initially disabled 0x800, persistent 0x400)
		bool          actor{ false };
		bool InitiallyDisabled() const { return flags & 0x800; }
	};

	struct CellInfo
	{
		RE::FormID   world{ 0 };
		RE::FormID   location{ 0 };
		std::int32_t gx{ 0 }, gy{ 0 };
		bool         interior{ false };
		std::string  edid;
	};

	struct Marker
	{
		RE::FormID   ref{ 0 };
		RE::FormID   world{ 0 };
		RE::FormID   cell{ 0 };
		RE::NiPoint3 pos;
	};

	enum class State
	{
		kIdle,
		kBuilding,
		kReady,
		kFailed
	};

	State GetState();
	float Progress();  // 0..1 while building

	// Starts the background build if it has not started yet. Thread-safe.
	void EnsureBuilt();

	// Only valid when GetState() == kReady.
	std::vector<Place>  PlacesOf(const std::unordered_set<RE::FormID>& a_bases);
	std::optional<Place> PlaceOfRef(RE::FormID a_ref);
	const CellInfo*     Cell(RE::FormID a_cell);
	const Marker*       NearestMarker(RE::FormID a_world, RE::FormID a_cell, const RE::NiPoint3& a_pos);

	// Stats for the log / about box.
	std::string Summary();
}
