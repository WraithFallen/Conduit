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

#include "LevelOdds.h"

#include <algorithm>
#include <cmath>

namespace ifd::odds
{
	Result Calculator::Of(std::uint32_t a_list, std::uint32_t a_target)
	{
		return Rec(a_list, a_target, 0);
	}

	Result Calculator::Rec(std::uint32_t a_list, std::uint32_t a_target, int a_depth)
	{
		const std::uint64_t key = (static_cast<std::uint64_t>(a_list) << 32) | a_target;
		if (auto it = _memo.find(key); it != _memo.end()) return it->second;
		const List* list = _get(a_list);
		if (!list || a_depth > 24 || _onStack[a_list]) return {};
		_onStack[a_list] = true;

		Result res;
		// minimum level: any entry path that can reach the target
		std::vector<double> chances(list->entries.size(), 0.0);
		for (std::size_t i = 0; i < list->entries.size(); ++i) {
			const auto& e = list->entries[i];
			Result      sub;
			if (e.child == a_target) {
				sub.chance = 1.0;
				sub.minLevel = 1;
			} else {
				sub = Rec(e.child, a_target, a_depth + 1);
			}
			if (!sub.Possible()) continue;
			res.minLevel = std::min<std::uint16_t>(res.minLevel, std::max<std::uint16_t>(e.level, sub.minLevel));
			double p = sub.chance;
			if (e.child != a_target && (list->flags & kEachItem) && e.count > 1) {
				p = 1.0 - std::pow(1.0 - p, e.count);
			}
			chances[i] = p;
		}

		// which entries are rolled at the player's level
		std::uint16_t top = 0;
		bool          any = false;
		for (auto& e : list->entries) {
			if (e.level <= _level) {
				top = std::max(top, e.level);
				any = true;
			}
		}
		double p = 0.0;
		if (any) {
			std::size_t n = 0;
			double      sum = 0.0, none = 1.0;
			for (std::size_t i = 0; i < list->entries.size(); ++i) {
				const auto& e = list->entries[i];
				if (e.level > _level) continue;
				if (!(list->flags & kAllLevels) && e.level != top) continue;
				++n;
				sum += chances[i];
				none *= 1.0 - chances[i];
			}
			if (n) p = (list->flags & kUseAll) ? 1.0 - none : sum / static_cast<double>(n);
		}
		p *= 1.0 - std::clamp<int>(list->chanceNone, 0, 100) / 100.0;
		res.chance = res.Possible() ? p : 0.0;

		_onStack[a_list] = false;
		_memo[key] = res;
		return res;
	}

	const Calculator::LeafMap& Calculator::Leaves(std::uint32_t a_list)
	{
		return LeavesRec(a_list, 0);
	}

	const Calculator::LeafMap& Calculator::LeavesRec(std::uint32_t a_list, int a_depth)
	{
		if (auto it = _leaves.find(a_list); it != _leaves.end()) return it->second;
		const List* list = _get(a_list);
		if (!list || a_depth > 24 || _onStack[a_list]) return _empty;
		_onStack[a_list] = true;

		std::uint16_t top = 0;
		std::size_t   n = 0;
		for (auto& e : list->entries) {
			if (e.level <= _level) top = std::max(top, e.level);
		}
		auto rolled = [&](const Entry& e) { return e.level <= _level && ((list->flags & kAllLevels) || e.level == top); };
		for (auto& e : list->entries) {
			if (rolled(e)) ++n;
		}
		const bool   useAll = list->flags & kUseAll;
		const double keep = 1.0 - std::clamp<int>(list->chanceNone, 0, 100) / 100.0;
		const double w = useAll ? 1.0 : (n ? 1.0 / static_cast<double>(n) : 0.0);

		LeafMap out;
		auto add = [&](std::uint32_t a_leaf, double a_p, std::uint16_t a_min) {
			auto& r = out[a_leaf];
			r.chance = useAll ? 1.0 - (1.0 - r.chance) * (1.0 - a_p) : r.chance + a_p;  // pick-one entries exclude each other
			r.minLevel = std::min(r.minLevel, a_min);
		};
		for (auto& e : list->entries) {
			const double p = rolled(e) ? w : 0.0;
			if (_get(e.child)) {
				const auto& sub = LeavesRec(e.child, a_depth + 1);
				for (auto& [leaf, r] : sub) {
					double q = r.chance;
					if ((list->flags & kEachItem) && e.count > 1) q = 1.0 - std::pow(1.0 - q, e.count);
					add(leaf, p * q, std::max<std::uint16_t>(e.level, r.minLevel));
				}
			} else {
				add(e.child, p, e.level);
			}
		}
		for (auto& [leaf, r] : out) r.chance = std::clamp(r.chance * keep, 0.0, 1.0);

		_onStack[a_list] = false;
		return _leaves[a_list] = std::move(out);
	}
}
