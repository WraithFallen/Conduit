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

#include "Catalog.h"

#include "Fuzzy.h"
#include "Text.h"

namespace ifd::catalog
{
	namespace
	{
		std::vector<Item>                             g_items;
		std::unordered_map<RE::FormID, std::size_t>   g_byId;
		std::atomic<bool>                             g_ready{ false };
		std::vector<Npc>                              g_npcs;
		std::unordered_map<RE::FormID, std::size_t>   g_npcById;
		std::unordered_map<std::string, std::size_t>  g_npcByName;

		void BuildNpcs(RE::TESDataHandler* a_dh)
		{
			g_npcs.clear();
			g_npcById.clear();
			g_npcByName.clear();
			for (auto* n : a_dh->GetFormArray<RE::TESNPC>()) {
				if (!n) continue;
				const char* raw = n->GetName();
				if (!raw || !*raw) continue;
				std::string name = text::ToUtf8(raw);
				auto [it, fresh] = g_npcByName.try_emplace(name, g_npcs.size());
				if (fresh) {
					Npc e;
					e.name = name;
					e.norm = fuzzy::Normalize(name);
					if (auto* file = n->GetFile(0)) e.plugin = std::string(file->GetFilename());
					g_npcs.push_back(std::move(e));
				}
				auto& e = g_npcs[it->second];
				if (n->IsUnique()) {
					e.ids.insert(e.ids.begin(), n->GetFormID());
					e.unique = true;
				} else {
					e.ids.push_back(n->GetFormID());
				}
				g_npcById[n->GetFormID()] = it->second;
			}
		}

		constexpr std::uint32_t kNonPlayable = 1 << 2;  // record flag on ARMO/WEAP/AMMO

		bool HasKeyword(RE::TESForm* a_form, std::string_view a_edid)
		{
			auto* kw = a_form->As<RE::BGSKeywordForm>();
			return kw && kw->HasKeywordString(a_edid);
		}

		template <class T>
		void AddAll(RE::TESDataHandler* a_dh)
		{
			for (auto* f : a_dh->GetFormArray<T>()) {
				if (!f || (f->GetFormFlags() & kNonPlayable) && (f->Is(RE::FormType::Armor) || f->Is(RE::FormType::Weapon) || f->Is(RE::FormType::Ammo))) continue;
				if constexpr (std::is_same_v<T, RE::TESObjectLIGH>) {
					if (!f->CanBeCarried()) continue;
				}
				const char* name = f->GetName();
				if (!name || !*name) continue;
				Item it;
				it.id = f->GetFormID();
				it.kind = KindOf(f);
				it.name = text::ToUtf8(name);
				it.norm = fuzzy::Normalize(it.name);
				if (it.norm.empty()) continue;
				if (auto* file = f->GetFile(0)) it.plugin = std::string(file->GetFilename());
				g_items.push_back(std::move(it));
			}
		}
	}

	Kind KindOf(RE::TESForm* a_form)
	{
		if (!a_form) return Kind::kMisc;
		switch (a_form->GetFormType()) {
		case RE::FormType::Armor:
			{
				auto* a = static_cast<RE::TESObjectARMO*>(a_form);
				if (HasKeyword(a_form, "ArmorJewelry") || HasKeyword(a_form, "ClothingRing") || HasKeyword(a_form, "ClothingNecklace") || HasKeyword(a_form, "ClothingCirclet")) return Kind::kJewelry;
				if (a->IsClothing()) return Kind::kClothing;
				return Kind::kArmor;
			}
		case RE::FormType::Weapon: return Kind::kWeapon;
		case RE::FormType::Ammo: return Kind::kAmmo;
		case RE::FormType::AlchemyItem: return static_cast<RE::AlchemyItem*>(a_form)->IsFood() ? Kind::kFood : Kind::kPotion;
		case RE::FormType::Ingredient: return Kind::kIngredient;
		case RE::FormType::Book: return Kind::kBook;
		case RE::FormType::Scroll: return Kind::kScroll;
		case RE::FormType::SoulGem: return Kind::kSoulGem;
		case RE::FormType::KeyMaster: return Kind::kKey;
		case RE::FormType::Light: return Kind::kLight;
		default: return Kind::kMisc;
		}
	}

	void EnsureBuilt()
	{
		if (g_ready) return;
		auto* dh = RE::TESDataHandler::GetSingleton();
		if (!dh) return;
		const auto t0 = std::chrono::steady_clock::now();
		g_items.clear();
		AddAll<RE::TESObjectARMO>(dh);
		AddAll<RE::TESObjectWEAP>(dh);
		AddAll<RE::TESAmmo>(dh);
		AddAll<RE::AlchemyItem>(dh);
		AddAll<RE::IngredientItem>(dh);
		AddAll<RE::TESObjectBOOK>(dh);
		AddAll<RE::ScrollItem>(dh);
		AddAll<RE::TESSoulGem>(dh);
		AddAll<RE::TESKey>(dh);
		AddAll<RE::TESObjectMISC>(dh);
		AddAll<RE::TESObjectLIGH>(dh);
		BuildNpcs(dh);
		g_byId.clear();
		g_byId.reserve(g_items.size());
		for (std::size_t i = 0; i < g_items.size(); ++i) g_byId[g_items[i].id] = i;
		g_ready = true;
		logger::info("Catalog: {} items, {} NPC names in {:.1f} ms", g_items.size(), g_npcs.size(),
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
	}

	bool        Ready() { return g_ready; }
	std::size_t Size() { return g_items.size(); }

	std::span<const Item> All() { return g_items; }

	const Item* Find(RE::FormID a_id)
	{
		auto it = g_byId.find(a_id);
		return it == g_byId.end() ? nullptr : &g_items[it->second];
	}

	const Npc* NpcOf(RE::FormID a_npc)
	{
		auto it = g_npcById.find(a_npc);
		return it == g_npcById.end() ? nullptr : &g_npcs[it->second];
	}

	const Npc* NpcNamed(std::string_view a_name)
	{
		auto it = g_npcByName.find(std::string(a_name));
		return it == g_npcByName.end() ? nullptr : &g_npcs[it->second];
	}

	std::vector<const Npc*> SuggestNpcs(std::string_view a_query, std::size_t a_max, std::vector<int>* a_scores)
	{
		std::vector<const Npc*> out;
		if (!g_ready) return out;
		const fuzzy::Matcher m(fuzzy::Normalize(a_query));
		if (m.Empty()) return out;
		std::vector<std::pair<int, const Npc*>> hits;
		for (auto& n : g_npcs) {
			const int s = m.Score(n.norm);
			if (s >= 0) hits.push_back({ s + (n.unique ? 5 : 0), &n });
		}
		const auto k = std::min(a_max, hits.size());
		std::partial_sort(hits.begin(), hits.begin() + k, hits.end(), [](auto& a, auto& b) {
			if (a.first != b.first) return a.first > b.first;
			return a.second->name < b.second->name;
		});
		for (std::size_t i = 0; i < k; ++i) {
			out.push_back(hits[i].second);
			if (a_scores) a_scores->push_back(hits[i].first);
		}
		return out;
	}

	std::vector<const Item*> Suggest(std::string_view a_query, std::uint32_t a_kindMask, std::size_t a_max, std::vector<int>* a_scores)
	{
		std::vector<const Item*> out;
		if (!g_ready) return out;
		const fuzzy::Matcher m(fuzzy::Normalize(a_query));
		if (m.Empty()) return out;
		struct Hit
		{
			int         score;
			const Item* item;
		};
		std::vector<Hit> hits;
		for (auto& it : g_items) {
			if (!(a_kindMask & (1u << static_cast<int>(it.kind)))) continue;
			const int s = m.Score(it.norm);
			if (s >= 0) hits.push_back({ s, &it });
		}
		const auto n = std::min(a_max, hits.size());
		std::partial_sort(hits.begin(), hits.begin() + n, hits.end(), [](const Hit& a, const Hit& b) {
			if (a.score != b.score) return a.score > b.score;
			return a.item->name < b.item->name;
		});
		// identical names from several plugins: keep them all (the plugin is shown)
		for (std::size_t i = 0; i < n; ++i) {
			out.push_back(hits[i].item);
			if (a_scores) a_scores->push_back(hits[i].score);
		}
		return out;
	}
}
