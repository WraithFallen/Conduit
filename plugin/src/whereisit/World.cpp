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

#include "PCH.h"
#include "Threads.h"

#include "World.h"

#include "EspReader.h"
#include "RefIndex.h"

#include <Windows.h>

namespace ifd::world
{
	namespace
	{
		struct FileSlot
		{
			std::string   name;
			std::string   lower;
			bool          light{ false };
			std::uint8_t  compile{ 0 };
			std::uint16_t smallIdx{ 0 };

			RE::FormID Runtime(std::uint32_t a_local) const
			{
				return light ? (0xFE000000u | (static_cast<std::uint32_t>(smallIdx) << 12) | (a_local & 0xFFF)) :
				               ((static_cast<std::uint32_t>(compile) << 24) | (a_local & 0xFFFFFF));
			}
		};

		std::string Lower(std::string_view a_s)
		{
			std::string s(a_s);
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return s;
		}

		struct Mapped
		{
			HANDLE              file{ INVALID_HANDLE_VALUE }, map{ nullptr };
			const std::uint8_t* data{ nullptr };
			std::size_t         size{ 0 };
			explicit Mapped(const std::filesystem::path& p)
			{
				file = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
				if (file == INVALID_HANDLE_VALUE) return;
				LARGE_INTEGER sz{};
				GetFileSizeEx(file, &sz);
				size = static_cast<std::size_t>(sz.QuadPart);
				if (!size) return;
				map = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
				if (map) data = static_cast<const std::uint8_t*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0));
			}
			~Mapped()
			{
				if (data) UnmapViewOfFile(data);
				if (map) CloseHandle(map);
				if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
			}
			Mapped(const Mapped&) = delete;
			Mapped& operator=(const Mapped&) = delete;
		};

		// Base forms worth remembering where they are placed.
		bool Interesting(RE::TESForm* a_form)
		{
			if (!a_form) return false;
			switch (a_form->GetFormType()) {
			case RE::FormType::Container:
			case RE::FormType::NPC:
			case RE::FormType::LeveledNPC:
			case RE::FormType::Armor:
			case RE::FormType::Weapon:
			case RE::FormType::Ammo:
			case RE::FormType::Misc:
			case RE::FormType::Book:
			case RE::FormType::Ingredient:
			case RE::FormType::AlchemyItem:
			case RE::FormType::SoulGem:
			case RE::FormType::KeyMaster:
			case RE::FormType::Scroll:
			case RE::FormType::LeveledItem:
				return true;
			case RE::FormType::Light:
				return static_cast<RE::TESObjectLIGH*>(a_form)->CanBeCarried();
			case RE::FormType::Flora:
				return static_cast<RE::TESFlora*>(a_form)->produceItem != nullptr;
			case RE::FormType::Tree:
				return static_cast<RE::TESObjectTREE*>(a_form)->produceItem != nullptr;
			default:
				return false;
			}
		}

		std::atomic<State>  g_state{ State::kIdle };
		std::atomic<float>  g_progress{ 0.0f };
		std::shared_mutex   g_mtx;  // guards the tables below once ready (written only by the builder before kReady)

		std::vector<Place>                                    g_places;
		std::unordered_map<RE::FormID, std::uint32_t>         g_byRef;   // ref -> index in g_places
		std::unordered_map<RE::FormID, std::vector<std::uint32_t>> g_byBase;
		std::unordered_map<RE::FormID, CellInfo>              g_cells;
		std::vector<Marker>                                   g_markers;
		std::string                                           g_summary;

		std::filesystem::path CacheDir()
		{
			static const std::filesystem::path dir = [] {
				auto d = logger::log_directory();
				return d ? *d / "ItemFinder" / "cache" : std::filesystem::path("Data/SKSE/Plugins/ItemFinder/cache");
			}();
			return dir;
		}

		void Build(std::vector<FileSlot> a_files)
		{
			const auto t0 = std::chrono::steady_clock::now();
			std::unordered_map<std::string, std::size_t> byName;
			for (std::size_t i = 0; i < a_files.size(); ++i) byName[a_files[i].lower] = i;

			std::vector<Place>                            places;
			std::unordered_map<RE::FormID, std::uint32_t> byRef;
			std::unordered_map<RE::FormID, CellInfo>      cells;
			std::uint64_t                                 scanned = 0;
			int                                           failed = 0;
			int                                           fromCache = 0;
			std::size_t                                   bytes = 0;

			for (std::size_t fi = 0; fi < a_files.size(); ++fi) {
				g_progress = static_cast<float>(fi) / static_cast<float>(a_files.size());
				const auto& slot = a_files[fi];
				Mapped      m(std::filesystem::path("Data") / slot.name);
				if (!m.data) {
					logger::warn("World index: cannot open {}", slot.name);
					++failed;
					continue;
				}

				// local -> runtime FormID for this file
				std::vector<const FileSlot*> masters;
				auto resolve = [&](std::uint32_t a_local) -> RE::FormID {
					const auto idx = a_local >> 24;
					const FileSlot* f = idx < masters.size() ? masters[idx] : &slot;
					return f ? f->Runtime(a_local) : 0;
				};
				std::unordered_map<RE::FormID, bool> keepCache;
				auto keep = [&](std::uint32_t a_localBase) {
					const auto id = resolve(a_localBase);
					if (!id) return false;
					auto [it, fresh] = keepCache.try_emplace(id, false);
					if (fresh) it->second = Interesting(RE::TESForm::LookupByID(id));
					return it->second;
				};

				// masters first (header only), then the full walk
				{
					std::span<const std::uint8_t> span{ m.data, m.size };
					auto                          header = esp::ReadHeader(span);
					if (!header) {
						logger::warn("World index: {} has no valid header", slot.name);
						++failed;
						continue;
					}
					for (auto& name : header->masters) {
						auto it = byName.find(Lower(name));
						masters.push_back(it == byName.end() ? nullptr : &a_files[it->second]);
					}
				}
				// cache key: this plugin + its masters (size, date) + format version
				std::uint64_t key = index::FnvStr(index::kFnvSeed, "ifd-world-1");
				auto          stamp = [&](const std::string& a_name) {
                    std::error_code ec;
                    const auto      p = std::filesystem::path("Data") / a_name;
                    const auto      sz = std::filesystem::file_size(p, ec);
                    const auto      t = std::filesystem::last_write_time(p, ec).time_since_epoch().count();
                    key = index::FnvStr(key, Lower(a_name));
                    key = index::Fnv(key, &sz, sizeof(sz));
                    key = index::Fnv(key, &t, sizeof(t));
				};
				stamp(slot.name);
				for (auto* ms : masters) {
					if (ms) stamp(ms->name);
				}
				const auto cachePath = CacheDir() / (slot.lower + ".bin");

				index::PluginIndex idx;
				if (index::LoadCache(cachePath, key, idx)) {
					++fromCache;
				} else {
					std::string err;
					if (!index::IndexPlugin({ m.data, m.size }, keep, idx, &err)) {
						logger::warn("World index: {} stopped early ({}); its later records are missing", slot.name, err);
						++failed;
					} else if (!index::SaveCache(cachePath, key, idx)) {
						logger::debug("World index: cannot write cache {}", cachePath.string());
					}
					bytes += m.size;
				}
				scanned += idx.scannedRefs;

				for (auto& c : idx.cells) {
					const auto id = resolve(c.id);
					if (!id) continue;
					auto& info = cells[id];
					info.interior = c.interior;
					if (c.world) info.world = resolve(c.world);
					if (c.interior) info.world = 0;
					if (c.location) info.location = resolve(c.location);
					if (c.hasGrid) {
						info.gx = c.gx;
						info.gy = c.gy;
					}
					if (!c.edid.empty()) info.edid = c.edid;
				}
				for (auto& r : idx.refs) {
					const auto id = resolve(r.id);
					if (!id) continue;
					auto it = byRef.find(id);
					if (r.flags & esp::kFlagDeleted) {
						if (it != byRef.end()) places[it->second].ref = 0;  // tombstone
						continue;
					}
					Place p;
					p.ref = id;
					p.base = r.base ? resolve(r.base) : 0;
					p.cell = resolve(r.cell);
					p.pos = { r.pos[0], r.pos[1], r.pos[2] };
					p.flags = r.flags;
					p.actor = r.actor;
					if (r.marker) p.flags |= 0x80000000u;  // our own bit: map marker
					if (it != byRef.end()) {
						places[it->second] = p;  // later plugin overrides
					} else {
						byRef.emplace(id, static_cast<std::uint32_t>(places.size()));
						places.push_back(p);
					}
				}
			}

			// cell -> world for every place; split markers out; index by base
			std::unordered_map<RE::FormID, std::vector<std::uint32_t>> byBase;
			std::vector<Marker>                                        markers;
			std::vector<Place>                                         kept;
			std::unordered_map<RE::FormID, std::uint32_t>              keptByRef;
			kept.reserve(places.size());
			for (auto& p : places) {
				if (!p.ref) continue;
				if (auto c = cells.find(p.cell); c != cells.end()) p.world = c->second.world;
				if (p.flags & 0x80000000u) {
					markers.push_back({ p.ref, p.world, p.cell, p.pos });
					if (!Interesting(RE::TESForm::LookupByID(p.base))) continue;
				}
				p.flags &= ~0x80000000u;
				const auto i = static_cast<std::uint32_t>(kept.size());
				keptByRef.emplace(p.ref, i);
				byBase[p.base].push_back(i);
				kept.push_back(p);
			}

			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			auto summary = std::format("{} plugins ({} from cache, {:.0f} MB read) in {:.0f} ms: {} references, {} kept, {} cells, {} map markers{}",
				a_files.size(), fromCache, bytes / 1048576.0, ms, scanned, kept.size(), cells.size(), markers.size(),
				failed ? std::format(", {} plugin(s) with errors", failed) : std::string());
			logger::info("World index ready: {}", summary);
			{
				std::unique_lock l(g_mtx);
				g_places = std::move(kept);
				g_byRef = std::move(keptByRef);
				g_byBase = std::move(byBase);
				g_cells = std::move(cells);
				g_markers = std::move(markers);
				g_summary = std::move(summary);
			}
			g_progress = 1.0f;
			g_state = State::kReady;
		}
	}

	State GetState() { return g_state.load(); }
	float Progress() { return g_progress.load(); }

	void EnsureBuilt()
	{
		auto expected = State::kIdle;
		if (!g_state.compare_exchange_strong(expected, State::kBuilding)) return;

		// load order snapshot on the calling (game) thread
		std::vector<FileSlot> files;
		if (auto* dh = RE::TESDataHandler::GetSingleton()) {
			for (auto* f : dh->files) {
				if (!f) continue;
				const bool light = f->IsLight();
				if (!light && f->GetCompileIndex() == 0xFF) continue;  // not loaded
				if (light && f->GetCompileIndex() != 0xFE) continue;
				FileSlot s;
				s.name = std::string(f->GetFilename());
				s.lower = Lower(s.name);
				s.light = light;
				s.compile = f->GetCompileIndex();
				s.smallIdx = f->GetSmallFileCompileIndex();
				files.push_back(std::move(s));
			}
		}
		logger::info("World index: reading {} plugins in the background", files.size());
		++g_liveThreads;  // Conduit: counted for the hot reload (Threads.h)
		const auto pin = PinModule();
		try {
			std::thread([files = std::move(files), pin]() mutable {
				{
					ThreadDone threadDone;
					SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
					try {
						Build(std::move(files));
					} catch (const std::exception& e) {
						logger::error("World index failed: {}", e.what());
						g_state = State::kFailed;
					}
				}
				ExitPinned(pin);
			}).detach();
		} catch (...) {   // a failed start stranded the counter and left the state at kBuilding
			--g_liveThreads;
			if (pin) FreeLibrary(pin);
			g_state = State::kFailed;
			logger::error("World index: could not start the worker thread");
		}
	}

	std::vector<Place> PlacesOf(const std::unordered_set<RE::FormID>& a_bases)
	{
		std::vector<Place> out;
		if (g_state != State::kReady) return out;
		std::shared_lock l(g_mtx);
		for (auto base : a_bases) {
			if (auto it = g_byBase.find(base); it != g_byBase.end()) {
				for (auto i : it->second) out.push_back(g_places[i]);
			}
		}
		return out;
	}

	std::optional<Place> PlaceOfRef(RE::FormID a_ref)
	{
		if (g_state != State::kReady) return std::nullopt;
		std::shared_lock l(g_mtx);
		if (auto it = g_byRef.find(a_ref); it != g_byRef.end()) return g_places[it->second];
		return std::nullopt;
	}

	const CellInfo* Cell(RE::FormID a_cell)
	{
		if (g_state != State::kReady) return nullptr;
		auto it = g_cells.find(a_cell);  // never modified after kReady
		return it == g_cells.end() ? nullptr : &it->second;
	}

	const Marker* NearestMarker(RE::FormID a_world, RE::FormID a_cell, const RE::NiPoint3& a_pos)
	{
		if (g_state != State::kReady) return nullptr;
		const Marker* best = nullptr;
		float         bestD = 0;
		for (auto& m : g_markers) {
			if (a_world ? m.world != a_world : m.cell != a_cell) continue;
			const float d = m.pos.GetSquaredDistance(a_pos);
			if (!best || d < bestD) {
				best = &m;
				bestD = d;
			}
		}
		return best;
	}

	std::string Summary()
	{
		if (g_state != State::kReady) return {};
		std::shared_lock l(g_mtx);
		return g_summary;
	}
}
