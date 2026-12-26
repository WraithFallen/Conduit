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

// Placed references of one plugin (REFR/ACHR inside CELL/WRLD groups), filtered
// by a "keep this base?" callback, plus the cells they live in. FormIDs stay
// file-local here (top byte = index in the plugin's master list, or the plugin
// itself); the game side maps them to load-order FormIDs.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace ifd::index
{
	struct RawRef
	{
		std::uint32_t id{ 0 };
		std::uint32_t base{ 0 };
		std::uint32_t cell{ 0 };
		float         pos[3]{};
		std::uint32_t flags{ 0 };  // record flags (deleted, persistent, initially disabled)
		std::uint8_t  actor{ 0 };  // ACHR
		std::uint8_t  marker{ 0 }; // has XMRK (map marker)
	};

	struct RawCell
	{
		std::uint32_t id{ 0 };
		std::uint32_t world{ 0 };     // 0 for interiors
		std::uint32_t location{ 0 };  // XLCN, 0 if none
		std::int32_t  gx{ 0 }, gy{ 0 };
		std::uint8_t  interior{ 0 };
		std::uint8_t  hasGrid{ 0 };
		std::string   edid;
	};

	struct PluginIndex
	{
		std::vector<std::string> masters;
		bool                     light{ false };
		std::vector<RawCell>     cells;
		std::vector<RawRef>      refs;
		std::uint64_t            scannedRefs{ 0 };  // all REFR/ACHR seen (stats)
	};

	// a_keep(localBaseFormID) decides which references are kept. Map markers and
	// deleted references are always kept.
	using KeepFn = std::function<bool(std::uint32_t)>;

	bool IndexPlugin(std::span<const std::uint8_t> a_file, const KeepFn& a_keep, PluginIndex& a_out, std::string* a_error = nullptr);

	// Binary cache. a_key identifies the inputs (plugin + masters stamps + filter
	// version): a cache with another key is ignored.
	bool SaveCache(const std::filesystem::path& a_path, std::uint64_t a_key, const PluginIndex& a_index);
	bool LoadCache(const std::filesystem::path& a_path, std::uint64_t a_key, PluginIndex& a_index);

	// FNV-1a 64 helper for building keys.
	std::uint64_t Fnv(std::uint64_t a_hash, const void* a_data, std::size_t a_size);
	inline std::uint64_t FnvStr(std::uint64_t a_hash, const std::string& a_s) { return Fnv(a_hash, a_s.data(), a_s.size()); }
	inline constexpr std::uint64_t kFnvSeed = 1469598103934665603ull;
}
