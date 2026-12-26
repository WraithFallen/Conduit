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

// Minimal reader for Skyrim SE plugin files (TES4 format, form version 43/44).
// Only what the world index needs: header, groups, records, sub-records, zlib.

#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ifd::esp
{
	constexpr std::uint32_t Sig(const char (&a)[5])
	{
		return static_cast<std::uint32_t>(static_cast<std::uint8_t>(a[0])) |
		       (static_cast<std::uint32_t>(static_cast<std::uint8_t>(a[1])) << 8) |
		       (static_cast<std::uint32_t>(static_cast<std::uint8_t>(a[2])) << 16) |
		       (static_cast<std::uint32_t>(static_cast<std::uint8_t>(a[3])) << 24);
	}

	template <class T>
	T Read(const std::uint8_t* p)
	{
		T v;
		std::memcpy(&v, p, sizeof(T));
		return v;
	}

	inline constexpr std::size_t kHeaderSize = 24;  // records and groups

	// Record flags we care about.
	inline constexpr std::uint32_t kFlagMaster = 0x1;          // TES4: ESM
	inline constexpr std::uint32_t kFlagLocalized = 0x80;      // TES4: lstrings
	inline constexpr std::uint32_t kFlagLight = 0x200;         // TES4: ESL
	inline constexpr std::uint32_t kFlagDeleted = 0x20;
	inline constexpr std::uint32_t kFlagPersistent = 0x400;
	inline constexpr std::uint32_t kFlagDisabled = 0x800;      // initially disabled
	inline constexpr std::uint32_t kFlagCompressed = 0x40000;

	// Group types.
	enum GroupType : std::int32_t
	{
		kTop = 0,
		kWorldChildren = 1,
		kInteriorBlock = 2,
		kInteriorSubBlock = 3,
		kExteriorBlock = 4,
		kExteriorSubBlock = 5,
		kCellChildren = 6,
		kTopicChildren = 7,
		kCellPersistent = 8,
		kCellTemporary = 9,
	};

	struct Header
	{
		std::uint32_t            flags{ 0 };
		std::vector<std::string> masters;
		bool Localized() const { return flags & kFlagLocalized; }
		bool Light() const { return flags & kFlagLight; }
		bool Master() const { return flags & kFlagMaster; }
	};

	// Reads the TES4 header. nullopt if the data is not a plugin.
	std::optional<Header> ReadHeader(std::span<const std::uint8_t> a_file);

	// Size in bytes of the TES4 record including its 24-byte header (0 if invalid).
	std::size_t HeaderRecordSize(std::span<const std::uint8_t> a_file);

	struct SubRecord
	{
		std::uint32_t                  type;
		std::span<const std::uint8_t>  data;
	};

	// Calls a_fn(SubRecord) for each sub-record of a record body (handles XXXX).
	// Stops early when a_fn returns false. Returns false on malformed data.
	template <class F>
	bool ForEachSub(std::span<const std::uint8_t> a_body, F&& a_fn)
	{
		std::size_t   i = 0;
		std::uint32_t bigSize = 0;
		while (i + 6 <= a_body.size()) {
			const auto    type = Read<std::uint32_t>(a_body.data() + i);
			std::uint32_t size = Read<std::uint16_t>(a_body.data() + i + 4);
			i += 6;
			if (type == Sig("XXXX")) {
				if (size != 4 || i + 4 > a_body.size()) return false;
				bigSize = Read<std::uint32_t>(a_body.data() + i);
				i += 4;
				continue;
			}
			if (bigSize) {
				size = bigSize;
				bigSize = 0;
			}
			if (i + size > a_body.size()) return false;
			if (!a_fn(SubRecord{ type, a_body.subspan(i, size) })) return true;
			i += size;
		}
		return true;
	}

	// Body of a compressed record: u32 decompressed size + zlib stream.
	bool Decompress(std::span<const std::uint8_t> a_body, std::vector<std::uint8_t>& a_out);

	// Record body, decompressed into a_scratch if needed. Empty span on failure.
	std::span<const std::uint8_t> RecordBody(std::span<const std::uint8_t> a_record, std::vector<std::uint8_t>& a_scratch);

	// Zero-terminated string sub-record -> std::string.
	std::string ZString(std::span<const std::uint8_t> a_data);
}
