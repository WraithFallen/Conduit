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
#include <Windows.h>  // Conduit: SetThreadPriority (the original got it through its own build)

#include "Search.h"

#include "Catalog.h"
#include "I18n.h"
#include "IniRules.h"
#include "LevelOdds.h"
#include "Text.h"

#include <fstream>

namespace ifd::search
{
	namespace
	{
		std::string NameOf(const RE::TESForm* a_form)
		{
			if (!a_form) return "?";
			const char* n = a_form->GetName();
			if (n && *n) return text::ToUtf8(n);
			const char* e = a_form->GetFormEditorID();
			if (e && *e) return e;
			return std::format("{:08X}", a_form->GetFormID());
		}

		// ---------- indexes built once (first search), read-only afterwards ----------
		struct Indexes
		{
			std::unordered_map<RE::FormID, std::vector<RE::FormID>> lvliParents;   // child -> LVLI that list it
			std::unordered_map<RE::FormID, std::vector<RE::FormID>> lvlnParents;   // NPC/LVLN -> LVLN that list it
			std::unordered_map<RE::FormID, odds::List>              lvliLists;
			std::unordered_map<RE::FormID, odds::List>              lvlnLists;
			std::unordered_map<RE::FormID, std::vector<RE::FormID>> factionNpcs;   // vendor faction -> NPC bases
			struct SpidFile
			{
				std::string                  file;
				std::vector<rules::SpidRule> rules;
			};
			struct CidFile
			{
				std::string                 file;
				std::vector<rules::CidRule> rules;
			};
			std::vector<SpidFile> spid;
			std::vector<CidFile>  cid;
		};

		std::once_flag g_indexOnce;
		Indexes        g_idx;

		odds::List ToList(RE::TESLeveledList* a_l)
		{
			odds::List l;
			l.chanceNone = static_cast<std::uint8_t>(std::clamp<int>(a_l->GetChanceNone(), 0, 100));
			l.flags = static_cast<std::uint8_t>(a_l->llFlags);
			for (auto& e : a_l->entries) {
				if (e.form) l.entries.push_back({ e.form->GetFormID(), e.level, e.count });
			}
			return l;
		}

		std::string ReadText(const std::filesystem::path& a_p)
		{
			std::ifstream f(a_p, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		}

		void BuildIndexes()
		{
			const auto t0 = std::chrono::steady_clock::now();
			auto*      dh = RE::TESDataHandler::GetSingleton();
			auto&      x = g_idx;
			for (auto* l : dh->GetFormArray<RE::TESLevItem>()) {
				if (!l) continue;
				x.lvliLists[l->GetFormID()] = ToList(l);
				for (auto& e : l->entries) {
					if (e.form) x.lvliParents[e.form->GetFormID()].push_back(l->GetFormID());
				}
			}
			for (auto* l : dh->GetFormArray<RE::TESLevCharacter>()) {
				if (!l) continue;
				x.lvlnLists[l->GetFormID()] = ToList(l);
				for (auto& e : l->entries) {
					if (e.form) x.lvlnParents[e.form->GetFormID()].push_back(l->GetFormID());
				}
			}
			std::unordered_set<RE::FormID> vendorFactions;
			for (auto* f : dh->GetFormArray<RE::TESFaction>()) {
				if (f && f->IsVendor() && f->vendorData.merchantContainer) vendorFactions.insert(f->GetFormID());
			}
			for (auto* n : dh->GetFormArray<RE::TESNPC>()) {
				if (!n) continue;
				for (auto& fr : n->factions) {
					if (fr.faction && vendorFactions.contains(fr.faction->GetFormID())) x.factionNpcs[fr.faction->GetFormID()].push_back(n->GetFormID());
				}
			}
			// distributor rules (root of Data, like the distributors read them)
			std::error_code ec;
			for (auto& entry : std::filesystem::directory_iterator("Data", ec)) {
				if (!entry.is_regular_file(ec)) continue;
				auto name = entry.path().filename().string();
				std::string lower = name;
				std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				if (lower.ends_with("_distr.ini")) {
					auto r = rules::ParseSpid(ReadText(entry.path()));
					if (!r.empty()) x.spid.push_back({ name, std::move(r) });
				} else if (lower.ends_with("_cid.ini")) {
					auto r = rules::ParseCid(ReadText(entry.path()));
					if (!r.empty()) x.cid.push_back({ name, std::move(r) });
				}
			}
			std::size_t nspid = 0, ncid = 0;
			for (auto& f : x.spid) nspid += f.rules.size();
			for (auto& f : x.cid) ncid += f.rules.size();
			logger::info("Search indexes: {} leveled item lists, {} leveled NPC lists, {} vendor factions, SPID {} rules in {} files, CID {} rules in {} files, {:.1f} ms",
				x.lvliLists.size(), x.lvlnLists.size(), x.factionNpcs.size(), nspid, x.spid.size(), ncid, x.cid.size(),
				std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
		}

		RE::TESForm* Resolve(const rules::Ident& a_id)
		{
			if (!a_id.editorId.empty()) return RE::TESForm::LookupByEditorID(a_id.editorId);
			auto* dh = RE::TESDataHandler::GetSingleton();
			return dh ? dh->LookupForm(a_id.localId, a_id.plugin) : nullptr;
		}

		// ---------- one search ----------
		struct Hit
		{
			double        chance{ 0 };
			std::uint16_t minLevel{ 0xFFFF };
			std::uint32_t count{ 0 };   // guaranteed count (direct entries)
			std::uint8_t  via{ 0 };
			bool          Any() const { return minLevel != 0xFFFF; }
			void          Add(double a_p, std::uint16_t a_level)
			{
				chance = 1.0 - (1.0 - chance) * (1.0 - a_p);
				minLevel = std::min(minLevel, a_level);
			}
		};

		struct Job
		{
			RE::FormID                        target;
			std::uint16_t                     level;
			std::unordered_map<RE::FormID, odds::Result> lists;  // LVLI that can give the target
			odds::Calculator                  calc;

			Job(RE::FormID a_target, std::uint16_t a_level) :
				target(a_target), level(a_level),
				calc([](std::uint32_t id) -> const odds::List* {
					auto it = g_idx.lvliLists.find(id);
					return it == g_idx.lvliLists.end() ? nullptr : &it->second;
				},
					a_level)
			{
				// every LVLI above the target
				std::vector<RE::FormID>        stack{ a_target };
				std::unordered_set<RE::FormID> seen{ a_target };
				while (!stack.empty() && seen.size() < 20000) {
					const auto id = stack.back();
					stack.pop_back();
					auto it = g_idx.lvliParents.find(id);
					if (it == g_idx.lvliParents.end()) continue;
					for (auto p : it->second) {
						if (seen.insert(p).second) stack.push_back(p);
					}
				}
				seen.erase(a_target);
				for (auto id : seen) {
					auto r = calc.Of(id, a_target);
					if (r.Possible()) lists[id] = r;
				}
			}

			// one entry of a container / outfit: the item itself or a leveled list
			bool Entry(RE::FormID a_form, std::uint32_t a_count, Hit& a_hit, std::uint8_t a_via)
			{
				if (a_form == target) {
					a_hit.count += a_count;
					a_hit.Add(1.0, 1);
					a_hit.via |= a_via;
					return true;
				}
				auto it = lists.find(a_form);
				if (it == lists.end()) return false;
				const double p = 1.0 - std::pow(1.0 - it->second.chance, std::max<std::uint32_t>(a_count, 1));
				a_hit.Add(p, it->second.minLevel);
				a_hit.via |= a_via;
				return true;
			}

			Hit Container(RE::TESContainer* a_c, std::uint8_t a_via)
			{
				Hit h;
				if (!a_c) return h;
				for (std::uint32_t i = 0; i < a_c->numContainerObjects; ++i) {
					auto* e = a_c->containerObjects[i];
					if (e && e->obj) Entry(e->obj->GetFormID(), static_cast<std::uint32_t>(std::max(e->count, 1)), h, a_via);
				}
				return h;
			}

			Hit Npc(RE::TESNPC* a_npc)
			{
				Hit   h;
				auto* inv = a_npc;
				// inventory from template chain
				for (int d = 0; d < 8 && inv && inv->UsesTemplate() && inv->actorData.templateUseFlags.all(RE::ACTOR_BASE_DATA::TEMPLATE_USE_FLAG::kInventory); ++d) {
					auto* t = inv->baseTemplateForm ? inv->baseTemplateForm->As<RE::TESNPC>() : nullptr;
					if (!t) break;
					inv = t;
					h.via |= kViaTemplate;
				}
				if (inv) {
					auto c = Container(inv, kViaInventory);
					if (c.Any()) {
						h.Add(c.chance, c.minLevel);
						h.count += c.count;
						h.via |= c.via;
					}
				}
				if (auto* o = a_npc->defaultOutfit) {
					Hit oh;
					for (auto* f : o->outfitItems) {
						if (f) Entry(f->GetFormID(), 1, oh, kViaOutfit);
					}
					if (oh.Any()) {
						h.Add(oh.chance, oh.minLevel);
						h.count += oh.count;
						h.via |= oh.via;
					}
				}
				if (auto* d = a_npc->deathItem) {
					Hit dh;
					if (Entry(d->GetFormID(), 1, dh, kViaDeath)) {
						h.Add(dh.chance, dh.minLevel);
						h.via |= dh.via;
					}
				}
				return h;
			}
		};

		std::string Percent(double a_p)
		{
			if (a_p >= 0.995) return "100 %";
			if (a_p >= 0.1) return std::format("{:.0f} %", a_p * 100.0);
			if (a_p >= 0.01) return std::format("{:.1f} %", a_p * 100.0);
			return std::format("{:.2f} %", a_p * 100.0);
		}

		std::string BenchName(RE::BGSKeyword* a_kw, bool& a_temper)
		{
			a_temper = false;
			if (!a_kw) return T("bench_none");
			const std::string_view e = a_kw->GetFormEditorID() ? a_kw->GetFormEditorID() : "";
			if (e == "CraftingSmithingSharpeningWheel") {
				a_temper = true;
				return T("bench_grindstone");
			}
			if (e == "CraftingSmithingArmorTable") {
				a_temper = true;
				return T("bench_armortable");
			}
			if (e == "CraftingSmithingForge" || e == "DLC1CraftingDawnguard") return T("bench_forge");
			if (e == "CraftingSmithingSkyforge") return T("bench_skyforge");
			if (e == "CraftingSmelter") return T("bench_smelter");
			if (e == "CraftingTanningRack") return T("bench_tanning");
			if (e == "CraftingCookpot") return T("bench_cookpot");
			if (e == "BYOHCraftingOven") return T("bench_oven");
			if (e.find("Staff") != std::string_view::npos) return T("bench_staff");
			return e.empty() ? NameOf(a_kw) : std::string(e);
		}

		std::string CompareText(const RE::CONDITION_ITEM_DATA& a_d)
		{
			const float v = a_d.flags.global ? (a_d.comparisonValue.g ? a_d.comparisonValue.g->value : 0.0f) : a_d.comparisonValue.f;
			const char* op = "==";
			switch (a_d.flags.opCode) {
			case RE::CONDITION_ITEM_DATA::OpCode::kNotEqualTo: op = "!="; break;
			case RE::CONDITION_ITEM_DATA::OpCode::kGreaterThan: op = ">"; break;
			case RE::CONDITION_ITEM_DATA::OpCode::kGreaterThanOrEqualTo: op = ">="; break;
			case RE::CONDITION_ITEM_DATA::OpCode::kLessThan: op = "<"; break;
			case RE::CONDITION_ITEM_DATA::OpCode::kLessThanOrEqualTo: op = "<="; break;
			default: break;
			}
			return std::format("{} {}", op, v);
		}

		std::vector<Condition> Conditions(RE::BGSConstructibleObject* a_cobj)
		{
			using F = RE::FUNCTION_DATA::FunctionID;
			std::vector<Condition> out;
			for (auto* c = a_cobj->conditions.head; c && out.size() < 12; c = c->next) {
				const auto& d = c->data;
				auto*       p0 = static_cast<RE::TESForm*>(d.functionData.params[0]);
				Condition   cond;
				switch (d.functionData.function.get()) {
				case F::kHasPerk:
					cond.text = std::format("{} {}", T("cond_perk"), NameOf(p0));
					break;
				case F::kGetItemCount:
					cond.text = std::format("{} {} ({})", T("cond_have"), NameOf(p0), CompareText(d));
					if (p0) cond.link = p0->GetFormID();
					break;
				case F::kGetStageDone:
					cond.text = std::format("{} {}", T("cond_quest_stage"), NameOf(p0));
					break;
				case F::kGetQuestCompleted:
					cond.text = std::format("{} {}", T("cond_quest_done"), NameOf(p0));
					break;
				case F::kGetGlobalValue:
					cond.text = std::format("{} {} {}", T("cond_global"), p0 && p0->GetFormEditorID() ? p0->GetFormEditorID() : NameOf(p0), CompareText(d));
					break;
				case F::kGetBaseActorValue:
				case F::kGetActorValue:
					cond.text = std::format("{} {}", T("cond_skill"), CompareText(d));
					break;
				default:
					cond.text = std::format("{} #{} {}", T("cond_other"), static_cast<int>(d.functionData.function.get()), CompareText(d));
					break;
				}
				if (d.flags.isOR) cond.text += std::string(" ") + T("cond_or");
				out.push_back(std::move(cond));
			}
			return out;
		}

		Recipe MakeRecipe(RE::BGSConstructibleObject* a_c)
		{
			Recipe r;
			r.cobj = a_c->GetFormID();
			r.created = a_c->createdItem ? a_c->createdItem->GetFormID() : 0;
			r.createdName = NameOf(a_c->createdItem);
			r.yield = a_c->data.numConstructed;
			r.bench = BenchName(a_c->benchKeyword, r.temper);
			auto& req = a_c->requiredItems;
			for (std::uint32_t i = 0; i < req.numContainerObjects; ++i) {
				auto* e = req.containerObjects[i];
				if (e && e->obj) r.parts.push_back({ e->obj->GetFormID(), static_cast<std::uint32_t>(std::max(e->count, 1)), NameOf(e->obj) });
			}
			r.conditions = Conditions(a_c);
			return r;
		}

		std::string ViaText(std::uint8_t a_via)
		{
			std::string s;
			auto add = [&](const char* t) {
				if (!s.empty()) s += ", ";
				s += t;
			};
			if (a_via & kViaOutfit) add(T("via_outfit"));
			if (a_via & kViaInventory) add(T("via_inventory"));
			if (a_via & kViaDeath) add(T("via_death"));
			if (a_via & kViaLeveledNpc) add(T("via_lvln"));
			if (a_via & kViaTemplate) add(T("via_template"));
			return s;
		}

		std::string ChanceText(const Hit& a_h, std::uint16_t a_level)
		{
			if (a_h.count && a_h.chance >= 0.995) return std::format("{} ×{}", T("guaranteed"), a_h.count);
			std::string s = std::format("{} {}", Percent(a_h.chance), T("per_roll"));
			if (a_h.minLevel > a_level) s = std::format("{} {}", T("from_level"), a_h.minLevel);
			else if (a_h.minLevel > 1) s += std::format(" · {} {}", T("from_level"), a_h.minLevel);
			return s;
		}

		// merges sources of the same kind and title (e.g. 30 "Bandit" variants)
		// Generic sources are summed up ("On NPCs: Bandit"); only unique ones keep
		// their details: a unique NPC (boss, named character), a container placed
		// at most kUniquePlaces times, merchants, recipes.
		constexpr std::size_t kUniquePlaces = 3;

		std::vector<std::string> Words(const std::string& a_title)
		{
			static const std::unordered_set<std::string> stop = { "the", "of", "and", "de", "du", "des", "la", "le", "les", "et", "von", "der" };
			std::vector<std::string> out;
			std::string              w;
			auto flush = [&] {
				if (w.size() >= 3 && !stop.contains(w)) out.push_back(w);
				w.clear();
			};
			for (unsigned char c : a_title) {
				if (std::isalnum(c) || c >= 0x80) w += static_cast<char>(c < 0x80 ? std::tolower(c) : c);
				else flush();
			}
			flush();
			return out;
		}

		// the word of a_title as written in it ("bandit" -> "Bandit")
		std::string AsWritten(const std::string& a_title, const std::string& a_word)
		{
			std::string low;
			for (unsigned char c : a_title) low += static_cast<char>(c < 0x80 ? std::tolower(c) : c);
			const auto at = low.find(a_word);
			return at == std::string::npos ? a_word : a_title.substr(at, a_word.size());
		}

		void AddGrouped(Source& a_into, Source&& a_s)
		{
			if (std::find(a_into.members.begin(), a_into.members.end(), a_s.title) == a_into.members.end()) a_into.members.push_back(a_s.title);
			if (a_into.members.size() == 1) {
				a_into.chance = a_s.chance;
				a_into.guaranteed = a_s.guaranteed;
				a_into.minLevel = a_s.minLevel;
				a_into.count = a_s.count;
			} else {
				a_into.chance = std::max(a_into.chance, a_s.chance);
				a_into.guaranteed = a_into.guaranteed && a_s.guaranteed;
				a_into.minLevel = std::min(a_into.minLevel, a_s.minLevel);
				a_into.count = std::max(a_into.count, a_s.count);
			}
			a_into.via |= a_s.via;
			for (auto& n : a_s.npcs) {
				if (std::find(a_into.npcs.begin(), a_into.npcs.end(), n) == a_into.npcs.end()) a_into.npcs.push_back(n);
			}
			a_into.places.insert(a_into.places.end(), a_s.places.begin(), a_s.places.end());
		}

		void Summarize(std::vector<Source>& a_src, const std::unordered_set<RE::FormID>& a_vendorChests)
		{
			std::vector<Source> out;
			std::vector<Source> genericNpcs;
			Source              containers;
			containers.kind = Kind::kContainer;
			containers.grouped = true;
			containers.title = T("grp_containers");
			std::map<std::string, Source> rules;  // per SPID/CID file
			std::map<std::string, Source> recycle;  // per workbench: "melt an armor / weapon down"
			auto isGear = [](RE::FormID a_id) {
				auto* f = RE::TESForm::LookupByID(a_id);
				return f && (f->Is(RE::FormType::Armor) || f->Is(RE::FormType::Weapon) || f->Is(RE::FormType::Ammo));
			};
			for (auto& s : a_src) {
				switch (s.kind) {
				case Kind::kRecipe:
					{
						const auto& r = s.recipe;
						const bool  breakdown = !r.parts.empty() && std::all_of(r.parts.begin(), r.parts.end(), [&](const Part& p) { return isGear(p.item); });
						if (!breakdown) {
							out.push_back(std::move(s));
							break;
						}
						auto& g = recycle[r.bench];
						if (g.members.empty()) {
							g.kind = Kind::kRecipe;
							g.grouped = true;
							g.title = r.bench;
							g.holder = r.cobj;
							g.guaranteed = true;
							g.recipe.bench = r.bench;
							g.recipe.yield = r.yield;
						}
						const std::string what = r.parts.size() == 1 ? (r.parts[0].count > 1 ? std::format("{} ×{}", r.parts[0].name, r.parts[0].count) : r.parts[0].name) : s.title;
						if (std::find(g.members.begin(), g.members.end(), what) == g.members.end()) g.members.push_back(what);
						g.recipe.yield = std::max(g.recipe.yield, r.yield);
						break;
					}
				case Kind::kNpc:
					{
						auto* npc = RE::TESForm::LookupByID<RE::TESNPC>(s.holder);
						if (npc && npc->IsUnique()) out.push_back(std::move(s));
						else genericNpcs.push_back(std::move(s));
						break;
					}
				case Kind::kContainer:
					if (a_vendorChests.contains(s.holder)) break;  // shown as a merchant
					if (!s.places.empty() && s.places.size() <= kUniquePlaces) out.push_back(std::move(s));
					else AddGrouped(containers, std::move(s));
					break;
				case Kind::kWorld:
					s.grouped = s.places.size() > kUniquePlaces;
					out.push_back(std::move(s));
					break;
				case Kind::kSpid:
				case Kind::kCid:
					{
						// "SPID · file" / "CID · file → chest": one card per file
						std::string file = s.title;
						if (auto arrow = file.find(" -> "); arrow != std::string::npos) file.resize(arrow);
						auto& g = rules[std::to_string(static_cast<int>(s.kind)) + file];
						if (g.members.empty()) {
							g.kind = s.kind;
							g.grouped = true;
							g.title = file;
						}
						std::string member = s.kind == Kind::kCid ? s.title.substr(std::min(s.title.size(), file.size() + 5)) : s.detail;
						s.title = member.empty() ? s.title : member;
						AddGrouped(g, std::move(s));
						break;
					}
				default:
					out.push_back(std::move(s));
					break;
				}
			}
			// Generic NPCs. Families come from the game itself: NPCs spawned by the
			// same leveled NPC list are one kind (every bandit variant sits in the
			// bandit lists). The shared word of their names only gives the label.
			const std::size_t n = genericNpcs.size();
			std::vector<std::size_t> parent(n);
			for (std::size_t i = 0; i < n; ++i) parent[i] = i;
			std::function<std::size_t(std::size_t)> find = [&](std::size_t x) { return parent[x] == x ? x : parent[x] = find(parent[x]); };
			{
				std::unordered_map<RE::FormID, std::size_t> firstWithList;
				for (std::size_t i = 0; i < n; ++i) {
					auto it = g_idx.lvlnParents.find(genericNpcs[i].holder);
					if (it == g_idx.lvlnParents.end()) continue;
					for (auto l : it->second) {
						// a huge mixed list ("any enemy of the region") is not a family
						if (auto li = g_idx.lvlnLists.find(l); li != g_idx.lvlnLists.end() && li->second.entries.size() > 32) continue;
						auto [f, fresh] = firstWithList.try_emplace(l, i);
						if (!fresh) parent[find(i)] = find(f->second);
					}
				}
			}
			std::vector<std::vector<std::string>> words(n);
			std::unordered_map<std::string, int>  freq;  // across all generic NPCs of this search
			for (std::size_t i = 0; i < n; ++i) {
				auto w = Words(genericNpcs[i].title);
				std::sort(w.begin(), w.end());
				w.erase(std::unique(w.begin(), w.end()), w.end());
				for (auto& x : w) ++freq[x];
				words[i] = std::move(w);
			}
			std::map<std::size_t, std::vector<std::size_t>> families;
			for (std::size_t i = 0; i < n; ++i) families[find(i)].push_back(i);

			std::map<std::string, Source> npcGroups;  // by label
			for (auto& [root, members] : families) {
				// label: the word most members share; a lone NPC uses the word it
				// shares with the most other results; else its own name
				std::unordered_map<std::string, int> local;
				std::unordered_set<std::string>      titles;
				for (auto i : members) {
					titles.insert(genericNpcs[i].title);
					for (auto& w : words[i]) ++local[w];
				}
				std::string best;
				int         bestN = 0;
				const int   distinct = static_cast<int>(titles.size());
				for (auto& [w, c] : local) {
					const int score = distinct > 1 ? c : freq[w];
					if (score > bestN || (score == bestN && w.size() > best.size())) {
						best = w;
						bestN = score;
					}
				}
				const bool useWord = distinct > 1 ? bestN * 2 >= distinct : bestN > 1;
				auto&      first = genericNpcs[members.front()];
				std::string label = useWord ? AsWritten(first.title, best) : first.title;
				if (useWord) {
					// write it as one of the names does ("bandit" -> "Bandit")
					for (auto i : members) {
						auto w = AsWritten(genericNpcs[i].title, best);
						if (w != best) {
							label = w;
							break;
						}
					}
				}
				std::string key = label;
				std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				auto& g = npcGroups[key];
				if (g.members.empty()) {
					g.kind = Kind::kNpc;
					g.grouped = true;
					g.title = label;
					g.holder = first.holder;
				}
				for (auto i : members) AddGrouped(g, std::move(genericNpcs[i]));
			}
			for (auto& [k, g] : npcGroups) {
				// one NPC only: no group, its own card (its name opens its page)
				if (g.members.size() == 1) {
					g.grouped = false;
					g.title = g.members.front();
					g.members.clear();
				}
				out.push_back(std::move(g));
			}
			if (!containers.members.empty()) out.push_back(std::move(containers));
			for (auto& [k, g] : rules) out.push_back(std::move(g));
			for (auto& [k, g] : recycle) {
				std::sort(g.members.begin(), g.members.end());
				out.push_back(std::move(g));
			}
			for (auto& g : out) {
				if (!g.grouped) continue;
				std::sort(g.places.begin(), g.places.end(), [](const world::Place& x, const world::Place& y) { return x.ref < y.ref; });
				g.places.erase(std::unique(g.places.begin(), g.places.end(), [](const world::Place& x, const world::Place& y) { return x.ref == y.ref; }), g.places.end());
			}
			a_src = std::move(out);
		}

		void Merge(std::vector<Source>& a_src)
		{
			std::vector<Source>                     out;
			std::map<std::pair<int, std::string>, std::size_t> at;
			for (auto& s : a_src) {
				// distributor rules: identical text = one card (CID adds to the same chest from many files)
				const auto key = std::make_pair(static_cast<int>(s.kind), s.title);
				if (s.kind == Kind::kRecipe || s.grouped) {
					out.push_back(std::move(s));
					continue;
				}
				auto it = at.find(key);
				if (it == at.end()) {
					at[key] = out.size();
					out.push_back(std::move(s));
					continue;
				}
				auto& m = out[it->second];
				m.chance = std::max(m.chance, s.chance);
				m.minLevel = std::min(m.minLevel, s.minLevel);
				m.guaranteed = m.guaranteed && s.guaranteed;
				m.via |= s.via;
				m.variants += s.variants;
				m.places.insert(m.places.end(), s.places.begin(), s.places.end());
			}
			a_src = std::move(out);
		}

		// NPCs a SPID rule names by editor ID, name or form (wildcards and exclusions skipped)
		void SpidTargets(const rules::SpidRule& a_rule, std::vector<std::string>& a_names, std::unordered_set<RE::FormID>& a_ids)
		{
			auto add = [&](const catalog::Npc* a_c, RE::FormID a_only) {
				if (!a_c) return;
				if (std::find(a_names.begin(), a_names.end(), a_c->name) == a_names.end()) a_names.push_back(a_c->name);
				if (a_only) a_ids.insert(a_only);
				else
					for (auto id : a_c->ids) a_ids.insert(id);
			};
			auto addForm = [&](RE::TESForm* a_f) {
				if (auto* n = a_f ? a_f->As<RE::TESNPC>() : nullptr) add(catalog::NpcOf(n->GetFormID()), n->GetFormID());
			};
			auto tokens = [&](const std::string& a_field, bool a_forms) {
				std::size_t at = 0;
				while (at <= a_field.size() && a_names.size() < 16) {
					// "A+B" means A and B: inside such a group only an exact NPC (editor ID / form)
					// is trusted, a bare name like "Bandit" would credit every bandit
					const auto comma = a_field.find(',', at);
					const auto groupEnd = comma == std::string::npos ? a_field.size() : comma;
					std::size_t gs = at;
					while (gs > 0 && a_field[gs - 1] != ',') --gs;
					const auto plus = a_field.find('+', gs);
					const bool andGroup = plus != std::string::npos && plus < groupEnd;
					const auto end = a_field.find_first_of(",+", at);
					std::string tok = a_field.substr(at, end == std::string::npos ? std::string::npos : end - at);
					at = end == std::string::npos ? a_field.size() + 1 : end + 1;
					while (!tok.empty() && tok.front() == ' ') tok.erase(tok.begin());
					while (!tok.empty() && tok.back() == ' ') tok.pop_back();
					if (tok.empty() || tok == "NONE" || tok.front() == '-' || tok.find('*') != std::string::npos) continue;
					if (const auto tilde = tok.find('~'); tilde != std::string::npos) {
						if (!a_forms) continue;
						const auto id = static_cast<RE::FormID>(std::strtoul(tok.substr(0, tilde).c_str(), nullptr, 16));
						if (auto* dh = RE::TESDataHandler::GetSingleton()) addForm(dh->LookupForm(id, tok.substr(tilde + 1)));
						continue;
					}
					if (auto* f = RE::TESForm::LookupByEditorID(tok); f && f->Is(RE::FormType::NPC)) {
						addForm(f);
						continue;
					}
					if (!a_forms && !andGroup) add(catalog::NpcNamed(tok), 0);
				}
			};
			tokens(a_rule.strings, false);
			tokens(a_rule.forms, true);
		}

		std::shared_ptr<Result> Run(RE::FormID a_target, std::uint16_t a_level, const std::atomic<std::uint64_t>& a_gen, std::uint64_t a_myGen)
		{
			std::call_once(g_indexOnce, BuildIndexes);
			const auto t0 = std::chrono::steady_clock::now();
			auto       res = std::make_shared<Result>();
			res->target = a_target;
			res->playerLevel = a_level;
			const bool worldReady = world::GetState() == world::State::kReady;
			res->placesPending = !worldReady;
			auto* dh = RE::TESDataHandler::GetSingleton();
			auto* target = RE::TESForm::LookupByID(a_target);
			if (!dh || !target) return res;

			Job job(a_target, a_level);
			auto cancelled = [&] { return a_gen.load() != a_myGen; };

			auto placesOf = [&](std::initializer_list<RE::FormID> a_bases) {
				std::unordered_set<RE::FormID> s(a_bases);
				return worldReady ? world::PlacesOf(s) : std::vector<world::Place>{};
			};

			// lying in the world
			if (worldReady) {
				auto places = placesOf({ a_target });
				if (!places.empty()) {
					Source s;
					s.kind = Kind::kWorld;
					s.holder = a_target;
					s.title = T("src_world");
					s.guaranteed = true;
					s.places = std::move(places);
					res->sources.push_back(std::move(s));
				}
			}

			// containers
			std::unordered_map<RE::FormID, Hit> contHits;
			for (auto* c : dh->GetFormArray<RE::TESObjectCONT>()) {
				if (!c) continue;
				auto h = job.Container(c, kViaInventory);
				if (!h.Any()) continue;
				contHits[c->GetFormID()] = h;
				Source s;
				s.kind = Kind::kContainer;
				s.holder = c->GetFormID();
				s.title = NameOf(c);
				s.chance = h.chance;
				s.minLevel = h.minLevel;
				s.guaranteed = h.count && h.chance >= 0.995;
				s.count = h.count;
				s.detail = ChanceText(h, a_level);
				s.places = placesOf({ c->GetFormID() });
				res->sources.push_back(std::move(s));
			}
			if (cancelled()) return nullptr;

			// NPCs (+ leveled NPC lists that can spawn them)
			std::unordered_map<RE::FormID, Hit> npcHits;
			for (auto* n : dh->GetFormArray<RE::TESNPC>()) {
				if (!n) continue;
				auto h = job.Npc(n);
				if (!h.Any()) continue;
				npcHits[n->GetFormID()] = h;
				Source s;
				s.kind = Kind::kNpc;
				s.holder = n->GetFormID();
				s.title = NameOf(n);
				s.chance = h.chance;
				s.minLevel = h.minLevel;
				s.guaranteed = h.count && h.chance >= 0.995;
				s.count = h.count;
				s.via = h.via;
				s.detail = ChanceText(h, a_level);
				// where it stands: its own references + leveled NPC lists above it
				std::unordered_set<RE::FormID> bases{ n->GetFormID() };
				std::vector<RE::FormID>        stack{ n->GetFormID() };
				while (!stack.empty() && bases.size() < 2000) {
					const auto id = stack.back();
					stack.pop_back();
					if (auto it = g_idx.lvlnParents.find(id); it != g_idx.lvlnParents.end()) {
						for (auto p : it->second) {
							if (bases.insert(p).second) {
								stack.push_back(p);
								s.via |= kViaLeveledNpc;
							}
						}
					}
				}
				if (worldReady) s.places = world::PlacesOf(bases);
				res->sources.push_back(std::move(s));
			}
			if (cancelled()) return nullptr;

			// merchants: a vendor faction's chest holds it. One card per merchant
			// (an NPC can be in several vendor factions: shop + shared stall).
			std::map<RE::FormID, Source> vendors;
			for (auto& [fid, npcs] : g_idx.factionNpcs) {
				auto* f = RE::TESForm::LookupByID<RE::TESFaction>(fid);
				auto* chest = f ? f->vendorData.merchantContainer : nullptr;
				auto* base = chest ? chest->GetBaseObject() : nullptr;
				if (!base) continue;
				auto it = contHits.find(base->GetFormID());
				if (it == contHits.end()) continue;
				const auto& h = it->second;
				for (auto npc : npcs) {
					auto [vit, fresh] = vendors.try_emplace(npc);
					auto& s = vit->second;
					const bool g = h.count && h.chance >= 0.995;
					if (fresh) {
						s.kind = Kind::kVendor;
						s.holder = npc;
						s.title = NameOf(RE::TESForm::LookupByID(npc));
						s.chance = h.chance;
						s.minLevel = h.minLevel;
						s.guaranteed = g;
						s.count = h.count;
					} else {
						s.chance = std::max(s.chance, h.chance);
						s.minLevel = std::min(s.minLevel, h.minLevel);
						s.guaranteed = s.guaranteed || g;
						s.count = std::max(s.count, h.count);
					}
				}
			}
			for (auto& [npc, s] : vendors) {
				if (s.title.empty()) continue;
				if (worldReady) s.places = world::PlacesOf({ npc });
				res->sources.push_back(std::move(s));
			}

			// crafting / tempering / used in
			for (auto* c : dh->GetFormArray<RE::BGSConstructibleObject>()) {
				if (!c) continue;
				if (c->createdItem && c->createdItem->GetFormID() == a_target) {
					auto r = MakeRecipe(c);
					if (r.temper) {
						res->temper.push_back(std::move(r));
					} else {
						Source s;
						s.kind = Kind::kRecipe;
						s.holder = c->GetFormID();
						s.title = r.bench;
						s.guaranteed = true;
						s.count = r.yield;
						s.recipe = std::move(r);
						res->sources.push_back(std::move(s));
					}
					continue;
				}
				if (res->usedIn.size() < 300) {
					auto& req = c->requiredItems;
					for (std::uint32_t i = 0; i < req.numContainerObjects; ++i) {
						auto* e = req.containerObjects[i];
						if (e && e->obj && e->obj->GetFormID() == a_target) {
							auto r = MakeRecipe(c);
							if (!r.temper) res->usedIn.push_back(std::move(r));
							break;
						}
					}
				}
			}

			// plants
			auto produce = [&](RE::TESForm* a_base, RE::TESBoundObject* a_item) {
				if (!a_item) return;
				Hit h;
				if (!job.Entry(a_item->GetFormID(), 1, h, 0)) return;
				Source s;
				s.kind = Kind::kHarvest;
				s.holder = a_base->GetFormID();
				s.title = NameOf(a_base);
				s.chance = h.chance;
				s.minLevel = h.minLevel;
				s.guaranteed = h.count > 0;
				s.detail = ChanceText(h, a_level);
				s.places = placesOf({ a_base->GetFormID() });
				res->sources.push_back(std::move(s));
			};
			for (auto* f : dh->GetFormArray<RE::TESFlora>()) {
				if (f) produce(f, f->produceItem);
			}
			for (auto* t : dh->GetFormArray<RE::TESObjectTREE>()) {
				if (t) produce(t, t->produceItem);
			}
			if (cancelled()) return nullptr;

			// SPID rules
			auto givesTarget = [&](RE::TESForm* a_f, double& a_p) -> bool {
				if (!a_f) return false;
				if (a_f->GetFormID() == a_target) {
					a_p = 1.0;
					return true;
				}
				if (auto it = job.lists.find(a_f->GetFormID()); it != job.lists.end()) {
					a_p = it->second.chance;
					return true;
				}
				if (auto* o = a_f->As<RE::BGSOutfit>()) {
					for (auto* item : o->outfitItems) {
						if (item && item->GetFormID() == a_target) {
							a_p = 1.0;
							return true;
						}
						if (item) {
							if (auto it = job.lists.find(item->GetFormID()); it != job.lists.end()) {
								a_p = it->second.chance;
								return true;
							}
						}
					}
				}
				return false;
			};
			for (auto& file : g_idx.spid) {
				for (auto& r : file.rules) {
					double p = 0;
					if (!givesTarget(Resolve(r.form), p)) continue;
					Source s;
					s.kind = Kind::kSpid;
					s.title = std::format("SPID · {}", file.file);
					s.chance = p;
					s.guaranteed = p >= 0.995;
					auto field = [](const std::string& v) { return v.empty() || v == "NONE" ? std::string("-") : v; };
					s.detail = std::format("{} {} | {} {} | {} {} | {} {} | {} {} | {} {}", T("spid_who"), field(r.strings), T("spid_forms"), field(r.forms),
						T("spid_level"), field(r.levels), T("spid_traits"), field(r.traits), T("spid_count"), field(r.count), T("spid_chance"), field(r.chance));
					// who it names: "HousecarlWhiterun" / "Lydia" / "0xA2C94~Skyrim.esm" -> Lydia (+ where she stands)
					std::unordered_set<RE::FormID> npcIds;
					SpidTargets(r, s.npcs, npcIds);
					if (!npcIds.empty() && world::GetState() == world::State::kReady) {
						s.places = world::PlacesOf(npcIds);
						if (s.places.size() > 50) s.places.resize(50);
					}
					res->sources.push_back(std::move(s));
				}
			}
			// CID rules
			for (auto& file : g_idx.cid) {
				for (auto& r : file.rules) {
					double p = 0;
					if (!givesTarget(Resolve(r.item), p)) continue;
					auto*  where = Resolve(r.container);
					Source s;
					s.kind = Kind::kCid;
					s.title = std::format("CID · {} -> {}", file.file, NameOf(where));
					s.chance = p;
					s.guaranteed = p >= 0.995 && r.chance.empty();
					s.detail = std::format("{} {}{}{}", T("spid_count"), r.count.empty() ? "1" : r.count,
						r.chance.empty() ? "" : std::format(" · {} {} %", T("spid_chance"), r.chance),
						r.location.empty() && r.keyword.empty() ? "" : std::format(" · {} {}{}", T("cid_where"), r.location, r.keyword.empty() ? "" : " @" + r.keyword));
					if (worldReady && where) {
						if (where->As<RE::TESObjectREFR>()) {
							if (auto pl = world::PlaceOfRef(where->GetFormID())) s.places.push_back(*pl);
						} else {
							s.places = placesOf({ where->GetFormID() });
						}
					}
					res->sources.push_back(std::move(s));
				}
			}

			{
				std::unordered_set<RE::FormID> vendorChests;
				for (auto& [fid, npcs] : g_idx.factionNpcs) {
					auto* f = RE::TESForm::LookupByID<RE::TESFaction>(fid);
					auto* chest = f ? f->vendorData.merchantContainer : nullptr;
					if (auto* base = chest ? chest->GetBaseObject() : nullptr) vendorChests.insert(base->GetFormID());
				}
				Summarize(res->sources, vendorChests);
			}
			Merge(res->sources);
			{
				int per[static_cast<int>(Kind::kCount)]{};
				std::size_t nPlaces = 0;
				for (auto& src : res->sources) {
					++per[static_cast<int>(src.kind)];
					nPlaces += src.places.size();
				}
				logger::info("  by kind: world {} container {} npc {} vendor {} recipe {} harvest {} spid {} cid {}; {} places", per[0], per[1], per[2], per[3],
					per[4], per[5], per[6], per[7], nPlaces);
			}
			res->ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			logger::info("Search {:08X} '{}': {} sources, {} recipes using it, {} temper, {:.1f} ms{}", a_target, NameOf(target), res->sources.size(),
				res->usedIn.size(), res->temper.size(), res->ms, worldReady ? "" : " (places pending)");
			return res;
		}

		std::atomic<std::uint64_t>  g_gen{ 0 };
		std::atomic<int>            g_running{ 0 };
		std::mutex                  g_resMtx;
		std::shared_ptr<const Result> g_result;
	}

	NpcPage InspectNpc(const std::vector<RE::FormID>& a_ids)
	{
		std::call_once(g_indexOnce, BuildIndexes);
		NpcPage page;
		auto*   pc = RE::PlayerCharacter::GetSingleton();
		page.playerLevel = pc ? pc->GetLevel() : 1;
		odds::Calculator calc([](std::uint32_t id) -> const odds::List* {
			auto it = g_idx.lvliLists.find(id);
			return it == g_idx.lvliLists.end() ? nullptr : &it->second;
		},
			page.playerLevel);

		using Bag = std::unordered_map<RE::FormID, Loot>;
		auto put = [](Bag& a_bag, RE::FormID a_item, double a_p, std::uint16_t a_min, std::uint32_t a_count) {
			auto [it, fresh] = a_bag.try_emplace(a_item, Loot{ a_item, a_p, a_min, a_count });
			if (!fresh) {
				it->second.chance = std::max(it->second.chance, a_p);  // several bases: the best one
				it->second.minLevel = std::min(it->second.minLevel, a_min);
				it->second.count = std::max(it->second.count, a_count);
			}
		};
		auto entry = [&](Bag& a_bag, RE::TESForm* a_form, std::uint32_t a_count) {
			if (!a_form) return;
			if (a_form->Is(RE::FormType::LeveledItem)) {
				for (auto& [leaf, r] : calc.Leaves(a_form->GetFormID())) {
					const double p = a_count > 1 ? 1.0 - std::pow(1.0 - r.chance, a_count) : r.chance;
					put(a_bag, leaf, p, r.minLevel, 1);
				}
			} else {
				put(a_bag, a_form->GetFormID(), 1.0, 1, a_count);
			}
		};
		auto container = [&](Bag& a_bag, RE::TESContainer* a_c) {
			if (!a_c) return;
			for (std::uint32_t i = 0; i < a_c->numContainerObjects; ++i) {
				auto* e = a_c->containerObjects[i];
				if (e && e->obj) entry(a_bag, e->obj, static_cast<std::uint32_t>(std::max(e->count, 1)));
			}
		};

		Bag worn, carried, death, sold;
		// Variants (64 bandits...) each have their own gear: an item worn by every
		// one of variant A and never by variant B is worn by half of them, not "always".
		// Each variant counts the same; the page shows the share of all of them.
		Bag sumWorn, sumCarried, sumDeath;
		int variants = 0;
		auto fold = [](Bag& a_sum, const Bag& a_one) {
			for (auto& [id, l] : a_one) {
				auto [it, fresh] = a_sum.try_emplace(id, l);
				if (!fresh) {
					it->second.chance += l.chance;
					it->second.minLevel = std::min(it->second.minLevel, l.minLevel);
					it->second.count = std::max(it->second.count, l.count);
				}
			}
		};
		std::unordered_set<RE::FormID> bases;
		for (std::size_t k = 0; k < a_ids.size() && k < 64; ++k) {
			auto* n = RE::TESForm::LookupByID<RE::TESNPC>(a_ids[k]);
			if (!n) continue;
			if (page.name.empty()) {
				const char* nm = n->GetName();
				page.name = nm ? text::ToUtf8(nm) : std::string{};
				if (auto* file = n->GetFile(0)) page.plugin = std::string(file->GetFilename());
				if (n->race && n->race->GetName()) page.race = text::ToUtf8(n->race->GetName());
				if (n->npcClass && n->npcClass->GetName()) page.cls = text::ToUtf8(n->npcClass->GetName());
				page.female = n->IsFemale();
				page.essential = n->IsEssential();
				page.protect = n->IsProtected();
				page.levelMult = n->HasPCLevelMult();
				page.level = n->actorData.level;
				page.levelMin = n->actorData.calcLevelMin;
				page.levelMax = n->actorData.calcLevelMax;
			}
			page.unique = page.unique || n->IsUnique();
			++page.bases;
			bases.insert(n->GetFormID());
			auto* inv = n;
			for (int d = 0; d < 8 && inv && inv->UsesTemplate() && inv->actorData.templateUseFlags.all(RE::ACTOR_BASE_DATA::TEMPLATE_USE_FLAG::kInventory); ++d) {
				auto* t = inv->baseTemplateForm ? inv->baseTemplateForm->As<RE::TESNPC>() : nullptr;
				if (!t) break;
				inv = t;
			}
			{
				Bag w, c, d;
				container(c, inv);
				if (auto* o = n->defaultOutfit) {
					for (auto* f : o->outfitItems) entry(w, f, 1);
				}
				entry(d, n->deathItem, 1);
				fold(sumWorn, w);
				fold(sumCarried, c);
				fold(sumDeath, d);
				++variants;
			}
			for (auto& fr : n->factions) {
				auto* f = fr.faction;
				if (!f || !f->IsVendor() || !f->vendorData.merchantContainer) continue;
				if (auto* base = f->vendorData.merchantContainer->GetBaseObject()) container(sold, base->As<RE::TESContainer>());
			}
			// where it stands: own references + leveled NPC lists above it
			std::vector<RE::FormID> stack{ n->GetFormID() };
			while (!stack.empty() && bases.size() < 400) {
				const auto id = stack.back();
				stack.pop_back();
				if (auto it = g_idx.lvlnParents.find(id); it != g_idx.lvlnParents.end()) {
					for (auto p : it->second) {
						if (bases.insert(p).second) stack.push_back(p);
					}
				}
			}
		}
		if (variants > 0) {
			auto average = [variants](const Bag& a_sum, Bag& a_out) {
				for (auto& [id, l] : a_sum) {
					Loot avg = l;
					avg.chance = std::min(1.0, l.chance / variants);
					a_out.insert_or_assign(id, avg);
				}
			};
			average(sumWorn, worn);
			average(sumCarried, carried);
			average(sumDeath, death);
		}
		// SPID rules that name this NPC
		{
			const std::unordered_set<RE::FormID> mine(a_ids.begin(), a_ids.end());
			for (auto& file : g_idx.spid) {
				for (auto& r : file.rules) {
					std::vector<std::string>       names;
					std::unordered_set<RE::FormID> ids;
					SpidTargets(r, names, ids);
					bool hit = std::find(names.begin(), names.end(), page.name) != names.end();
					for (auto id : ids) hit = hit || mine.contains(id);
					if (!hit) continue;
					const auto n = static_cast<std::uint32_t>(std::max(1L, std::strtol(r.count.c_str(), nullptr, 10)));
					// the rule's own chance ("100" or empty = always)
					double ruleP = 1.0;
					if (!r.chance.empty() && r.chance != "NONE") ruleP = std::clamp(std::strtod(r.chance.c_str(), nullptr) / 100.0, 0.0, 1.0);
					auto* f = Resolve(r.form);
					Bag   tmp;
					Bag*  into = &carried;
					if (r.type == "Outfit" || r.type == "SleepOutfit") {
						into = &worn;
						if (auto* o = f ? f->As<RE::BGSOutfit>() : nullptr) {
							for (auto* it : o->outfitItems) entry(tmp, it, 1);
						}
					} else {
						if (r.type == "DeathItem") into = &death;
						entry(tmp, f, n);
					}
					for (auto& [id, l] : tmp) put(*into, id, l.chance * ruleP, l.minLevel, l.count);
				}
			}
		}
		auto out = [](Bag& a_bag) {
			std::vector<Loot> v;
			for (auto& [id, l] : a_bag) {
				if (l.minLevel == 0xFFFF) continue;
				v.push_back(l);
			}
			std::sort(v.begin(), v.end(), [](const Loot& a, const Loot& b) {
				if (a.chance != b.chance) return a.chance > b.chance;
				return a.item < b.item;
			});
			if (v.size() > 400) v.resize(400);
			return v;
		};
		page.worn = out(worn);
		page.carried = out(carried);
		page.death = out(death);
		page.sold = out(sold);
		if (world::GetState() == world::State::kReady) page.places = world::PlacesOf(bases);
		logger::info("NPC page '{}': {} bases, worn {} carried {} death {} sold {}, {} places", page.name, page.bases, page.worn.size(), page.carried.size(),
			page.death.size(), page.sold.size(), page.places.size());
		return page;
	}

	std::uint64_t Start(RE::FormID a_target)
	{
		const auto gen = ++g_gen;
		std::uint16_t level = 1;
		if (auto* pc = RE::PlayerCharacter::GetSingleton()) level = pc->GetLevel();
		++g_running;
		++g_liveThreads;  // Conduit: counted for the hot reload (Threads.h)
		const auto pin = PinModule();
		try {
			std::thread([a_target, level, gen, pin] {
				{
					ThreadDone threadDone;
					SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
					try {
						auto r = Run(a_target, level, g_gen, gen);
						if (r) {
							r->gen = gen;   // the request token the caller waits for
						}
						if (r && g_gen.load() == gen) {
							std::lock_guard l(g_resMtx);
							g_result = std::move(r);
						}
					} catch (const std::exception& e) {
						logger::error("Search failed: {}", e.what());
					}
					--g_running;
				}
				ExitPinned(pin);
			}).detach();
		} catch (...) {   // a failed thread start stranded both counters (the DLL could never unload)
			--g_running;
			--g_liveThreads;
			if (pin) FreeLibrary(pin);
			logger::error("Search: could not start the worker thread");
		}
		return gen;
	}

	bool Busy() { return g_running.load() > 0; }

	std::shared_ptr<const Result> Current()
	{
		std::lock_guard l(g_resMtx);
		return g_result;
	}
}
