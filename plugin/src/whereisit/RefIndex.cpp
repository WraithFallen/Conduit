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

#include "RefIndex.h"

#include "EspReader.h"

#include <cstdio>
#include <fstream>

namespace ifd::index
{
	using namespace esp;

	namespace
	{
		struct Walker
		{
			const KeepFn&              keep;
			PluginIndex&               out;
			std::vector<std::uint8_t>  scratch;
			std::string                error;

			void Fail(const char* a_what, std::size_t a_at)
			{
				if (error.empty()) {
					char buf[96];
					std::snprintf(buf, sizeof(buf), "%s at 0x%zx", a_what, a_at);
					error = buf;
				}
			}

			void Cell(std::span<const std::uint8_t> a_rec, std::uint32_t a_world)
			{
				RawCell c;
				c.id = Read<std::uint32_t>(a_rec.data() + 12);
				c.world = a_world;
				const auto body = RecordBody(a_rec, scratch);
				ForEachSub(body, [&](const SubRecord& s) {
					switch (s.type) {
					case Sig("EDID"):
						c.edid = ZString(s.data);
						break;
					case Sig("DATA"):
						if (!s.data.empty()) c.interior = s.data[0] & 1;
						break;
					case Sig("XCLC"):
						if (s.data.size() >= 8) {
							c.gx = Read<std::int32_t>(s.data.data());
							c.gy = Read<std::int32_t>(s.data.data() + 4);
							c.hasGrid = 1;
						}
						break;
					case Sig("XLCN"):
						if (s.data.size() >= 4) c.location = Read<std::uint32_t>(s.data.data());
						break;
					default:
						break;
					}
					return true;
				});
				if (c.interior) c.world = 0;
				out.cells.push_back(std::move(c));
			}

			void Ref(std::span<const std::uint8_t> a_rec, std::uint32_t a_cell, bool a_actor)
			{
				++out.scannedRefs;
				RawRef r;
				r.id = Read<std::uint32_t>(a_rec.data() + 12);
				r.flags = Read<std::uint32_t>(a_rec.data() + 8);
				r.cell = a_cell;
				r.actor = a_actor;
				const auto body = RecordBody(a_rec, scratch);
				ForEachSub(body, [&](const SubRecord& s) {
					switch (s.type) {
					case Sig("NAME"):
						if (s.data.size() >= 4) r.base = Read<std::uint32_t>(s.data.data());
						break;
					case Sig("DATA"):
						if (s.data.size() >= 12) {
							std::memcpy(r.pos, s.data.data(), 12);
						}
						break;
					case Sig("XMRK"):
						r.marker = 1;
						break;
					default:
						break;
					}
					return true;
				});
				const bool deleted = r.flags & kFlagDeleted;
				if (deleted || r.marker || (r.base && keep(r.base))) {
					out.refs.push_back(r);
				}
			}

			// Walks the records and groups in [a_begin, a_end).
			void Walk(std::span<const std::uint8_t> a_file, std::size_t a_begin, std::size_t a_end, std::uint32_t a_world, std::uint32_t a_cell, int a_depth)
			{
				if (a_depth > 12) {
					Fail("groups nested too deep", a_begin);
					return;
				}
				std::size_t i = a_begin;
				while (i + kHeaderSize <= a_end) {
					const auto type = Read<std::uint32_t>(a_file.data() + i);
					const auto size = Read<std::uint32_t>(a_file.data() + i + 4);
					if (type == Sig("GRUP")) {
						if (size < kHeaderSize || i + size > a_end) {
							Fail("bad group size", i);
							return;
						}
						const auto label = Read<std::uint32_t>(a_file.data() + i + 8);
						const auto gtype = Read<std::int32_t>(a_file.data() + i + 12);
						std::uint32_t world = a_world;
						std::uint32_t cell = a_cell;
						bool          enter = true;
						switch (gtype) {
						case kTop:
							enter = label == Sig("CELL") || label == Sig("WRLD");
							world = 0;
							cell = 0;
							break;
						case kWorldChildren:
							world = label;
							break;
						case kCellChildren:
						case kCellPersistent:
						case kCellTemporary:
							if (gtype == kCellChildren) cell = label;
							break;
						case kTopicChildren:
							enter = false;
							break;
						default:
							break;
						}
						if (enter) Walk(a_file, i + kHeaderSize, i + size, world, cell, a_depth + 1);
						if (!error.empty()) return;
						i += size;
						continue;
					}
					const std::size_t total = kHeaderSize + static_cast<std::size_t>(size);
					if (i + total > a_end) {
						Fail("bad record size", i);
						return;
					}
					const auto rec = a_file.subspan(i, total);
					if (type == Sig("CELL")) {
						Cell(rec, a_world);
					} else if (type == Sig("REFR")) {
						Ref(rec, a_cell, false);
					} else if (type == Sig("ACHR")) {
						Ref(rec, a_cell, true);
					}
					i += total;
				}
			}
		};

		constexpr std::uint32_t kCacheMagic = 0x58444649;  // "IFDX"
		constexpr std::uint32_t kCacheVersion = 2;

		template <class T>
		void Put(std::string& a_buf, const T& a_v)
		{
			a_buf.append(reinterpret_cast<const char*>(&a_v), sizeof(T));
		}
		void PutStr(std::string& a_buf, const std::string& a_s)
		{
			Put<std::uint32_t>(a_buf, static_cast<std::uint32_t>(a_s.size()));
			a_buf.append(a_s);
		}

		struct Reader
		{
			const std::string& buf;
			std::size_t        at{ 0 };
			bool               ok{ true };
			template <class T>
			T Get()
			{
				T v{};
				if (at + sizeof(T) > buf.size()) {
					ok = false;
					return v;
				}
				std::memcpy(&v, buf.data() + at, sizeof(T));
				at += sizeof(T);
				return v;
			}
			std::string Str()
			{
				const auto n = Get<std::uint32_t>();
				if (!ok || at + n > buf.size()) {
					ok = false;
					return {};
				}
				std::string s = buf.substr(at, n);
				at += n;
				return s;
			}
		};
	}

	bool IndexPlugin(std::span<const std::uint8_t> a_file, const KeepFn& a_keep, PluginIndex& a_out, std::string* a_error)
	{
		a_out = PluginIndex{};
		const auto header = ReadHeader(a_file);
		if (!header) {
			if (a_error) *a_error = "not a plugin (no TES4 header)";
			return false;
		}
		a_out.masters = header->masters;
		a_out.light = header->Light();
		Walker w{ a_keep, a_out, {}, {} };
		w.Walk(a_file, HeaderRecordSize(a_file), a_file.size(), 0, 0, 0);
		if (!w.error.empty()) {
			if (a_error) *a_error = w.error;
			return false;
		}
		return true;
	}

	std::uint64_t Fnv(std::uint64_t a_hash, const void* a_data, std::size_t a_size)
	{
		auto* p = static_cast<const std::uint8_t*>(a_data);
		for (std::size_t i = 0; i < a_size; ++i) {
			a_hash ^= p[i];
			a_hash *= 1099511628211ull;
		}
		return a_hash;
	}

	bool SaveCache(const std::filesystem::path& a_path, std::uint64_t a_key, const PluginIndex& a_index)
	{
		std::string buf;
		buf.reserve(64 + a_index.refs.size() * sizeof(RawRef) + a_index.cells.size() * 48);
		Put(buf, kCacheMagic);
		Put(buf, kCacheVersion);
		Put(buf, a_key);
		Put<std::uint8_t>(buf, a_index.light);
		Put(buf, a_index.scannedRefs);
		Put<std::uint32_t>(buf, static_cast<std::uint32_t>(a_index.masters.size()));
		for (auto& m : a_index.masters) PutStr(buf, m);
		Put<std::uint32_t>(buf, static_cast<std::uint32_t>(a_index.cells.size()));
		for (auto& c : a_index.cells) {
			Put(buf, c.id);
			Put(buf, c.world);
			Put(buf, c.location);
			Put(buf, c.gx);
			Put(buf, c.gy);
			Put(buf, c.interior);
			Put(buf, c.hasGrid);
			PutStr(buf, c.edid);
		}
		Put<std::uint32_t>(buf, static_cast<std::uint32_t>(a_index.refs.size()));
		for (auto& r : a_index.refs) {
			Put(buf, r.id);
			Put(buf, r.base);
			Put(buf, r.cell);
			Put(buf, r.pos);
			Put(buf, r.flags);
			Put(buf, r.actor);
			Put(buf, r.marker);
		}
		Put(buf, kCacheMagic);  // trailer: a truncated file is rejected

		std::error_code ec;
		std::filesystem::create_directories(a_path.parent_path(), ec);
		auto tmp = a_path;
		tmp += ".tmp";
		{
			std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
			if (!f) return false;
			f.write(buf.data(), static_cast<std::streamsize>(buf.size()));
			if (!f) return false;
		}
		std::filesystem::rename(tmp, a_path, ec);
		if (ec) {
			std::filesystem::remove(tmp, ec);
			return false;
		}
		return true;
	}

	bool LoadCache(const std::filesystem::path& a_path, std::uint64_t a_key, PluginIndex& a_index)
	{
		std::ifstream f(a_path, std::ios::binary);
		if (!f) return false;
		std::string buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		Reader r{ buf };
		if (r.Get<std::uint32_t>() != kCacheMagic || r.Get<std::uint32_t>() != kCacheVersion || r.Get<std::uint64_t>() != a_key) return false;
		PluginIndex idx;
		idx.light = r.Get<std::uint8_t>() != 0;
		idx.scannedRefs = r.Get<std::uint64_t>();
		const auto nm = r.Get<std::uint32_t>();
		if (!r.ok || nm > 4096) return false;
		for (std::uint32_t i = 0; i < nm && r.ok; ++i) idx.masters.push_back(r.Str());
		const auto nc = r.Get<std::uint32_t>();
		if (!r.ok || nc > 10'000'000) return false;
		idx.cells.resize(nc);
		for (auto& c : idx.cells) {
			c.id = r.Get<std::uint32_t>();
			c.world = r.Get<std::uint32_t>();
			c.location = r.Get<std::uint32_t>();
			c.gx = r.Get<std::int32_t>();
			c.gy = r.Get<std::int32_t>();
			c.interior = r.Get<std::uint8_t>();
			c.hasGrid = r.Get<std::uint8_t>();
			c.edid = r.Str();
			if (!r.ok) return false;
		}
		const auto nr = r.Get<std::uint32_t>();
		if (!r.ok || nr > 50'000'000) return false;
		idx.refs.resize(nr);
		for (auto& x : idx.refs) {
			x.id = r.Get<std::uint32_t>();
			x.base = r.Get<std::uint32_t>();
			x.cell = r.Get<std::uint32_t>();
			x.pos[0] = r.Get<float>();
			x.pos[1] = r.Get<float>();
			x.pos[2] = r.Get<float>();
			x.flags = r.Get<std::uint32_t>();
			x.actor = r.Get<std::uint8_t>();
			x.marker = r.Get<std::uint8_t>();
			if (!r.ok) return false;
		}
		if (r.Get<std::uint32_t>() != kCacheMagic || !r.ok) return false;
		a_index = std::move(idx);
		return true;
	}
}
