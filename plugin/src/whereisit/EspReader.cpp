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

#include "EspReader.h"

#include <zlib.h>

namespace ifd::esp
{
	std::size_t HeaderRecordSize(std::span<const std::uint8_t> a_file)
	{
		if (a_file.size() < kHeaderSize || Read<std::uint32_t>(a_file.data()) != Sig("TES4")) return 0;
		const auto size = Read<std::uint32_t>(a_file.data() + 4);
		if (kHeaderSize + size > a_file.size()) return 0;
		return kHeaderSize + size;
	}

	std::optional<Header> ReadHeader(std::span<const std::uint8_t> a_file)
	{
		const auto total = HeaderRecordSize(a_file);
		if (!total) return std::nullopt;
		Header h;
		h.flags = Read<std::uint32_t>(a_file.data() + 8);
		const auto body = a_file.subspan(kHeaderSize, total - kHeaderSize);
		const bool ok = ForEachSub(body, [&](const SubRecord& s) {
			if (s.type == Sig("MAST")) h.masters.push_back(ZString(s.data));
			return true;
		});
		if (!ok) return std::nullopt;
		return h;
	}

	bool Decompress(std::span<const std::uint8_t> a_body, std::vector<std::uint8_t>& a_out)
	{
		if (a_body.size() < 4) return false;
		const auto want = Read<std::uint32_t>(a_body.data());
		if (want > (256u << 20)) return false;  // corrupt
		a_out.resize(want);
		uLongf outLen = want;
		const int rc = ::uncompress(a_out.data(), &outLen, a_body.data() + 4, static_cast<uLong>(a_body.size() - 4));
		if (rc != Z_OK || outLen != want) {
			a_out.clear();
			return false;
		}
		return true;
	}

	std::span<const std::uint8_t> RecordBody(std::span<const std::uint8_t> a_record, std::vector<std::uint8_t>& a_scratch)
	{
		if (a_record.size() < kHeaderSize) return {};
		const auto flags = Read<std::uint32_t>(a_record.data() + 8);
		const auto body = a_record.subspan(kHeaderSize);
		if (!(flags & kFlagCompressed)) return body;
		if (!Decompress(body, a_scratch)) return {};
		return { a_scratch.data(), a_scratch.size() };
	}

	std::string ZString(std::span<const std::uint8_t> a_data)
	{
		std::size_t n = 0;
		while (n < a_data.size() && a_data[n]) ++n;
		return std::string(reinterpret_cast<const char*>(a_data.data()), n);
	}
}
