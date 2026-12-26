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

#include "Fuzzy.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace ifd::fuzzy
{
	namespace
	{
		// Decodes one UTF-8 code point; advances a_i. Invalid bytes -> U+FFFD.
		char32_t Next(std::string_view a_s, std::size_t& a_i)
		{
			const auto c = static_cast<std::uint8_t>(a_s[a_i]);
			int        n = 0;
			char32_t   cp = 0;
			if (c < 0x80) {
				++a_i;
				return c;
			} else if ((c >> 5) == 6) {
				n = 1;
				cp = c & 0x1F;
			} else if ((c >> 4) == 14) {
				n = 2;
				cp = c & 0x0F;
			} else if ((c >> 3) == 30) {
				n = 3;
				cp = c & 0x07;
			} else {
				++a_i;
				return 0xFFFD;
			}
			if (a_i + n >= a_s.size()) {  // truncated sequence
				a_i = a_s.size();
				return 0xFFFD;
			}
			for (int k = 1; k <= n; ++k) {
				const auto b = static_cast<std::uint8_t>(a_s[a_i + k]);
				if ((b >> 6) != 2) {
					a_i += k;
					return 0xFFFD;
				}
				cp = (cp << 6) | (b & 0x3F);
			}
			a_i += n + 1;
			return cp;
		}

		void Put(std::string& a_out, char32_t a_cp)
		{
			if (a_cp < 0x80) {
				a_out.push_back(static_cast<char>(a_cp));
			} else if (a_cp < 0x800) {
				a_out.push_back(static_cast<char>(0xC0 | (a_cp >> 6)));
				a_out.push_back(static_cast<char>(0x80 | (a_cp & 0x3F)));
			} else if (a_cp < 0x10000) {
				a_out.push_back(static_cast<char>(0xE0 | (a_cp >> 12)));
				a_out.push_back(static_cast<char>(0x80 | ((a_cp >> 6) & 0x3F)));
				a_out.push_back(static_cast<char>(0x80 | (a_cp & 0x3F)));
			} else {
				a_out.push_back(static_cast<char>(0xF0 | (a_cp >> 18)));
				a_out.push_back(static_cast<char>(0x80 | ((a_cp >> 12) & 0x3F)));
				a_out.push_back(static_cast<char>(0x80 | ((a_cp >> 6) & 0x3F)));
				a_out.push_back(static_cast<char>(0x80 | (a_cp & 0x3F)));
			}
		}

		// Latin-1 supplement + Latin Extended-A folded to ASCII; returns 0 to drop.
		const char* Fold(char32_t a_cp)
		{
			switch (a_cp) {
			case U'à': case U'á': case U'â': case U'ã': case U'ä': case U'å': case U'À': case U'Á': case U'Â': case U'Ã': case U'Ä': case U'Å':
			case U'ā': case U'ă': case U'ą': case U'Ā': case U'Ă': case U'Ą':
				return "a";
			case U'æ': case U'Æ': return "ae";
			case U'ç': case U'Ç': case U'ć': case U'č': case U'Ć': case U'Č': return "c";
			case U'ď': case U'Ď': case U'đ': case U'Đ': case U'ð': case U'Ð': return "d";
			case U'è': case U'é': case U'ê': case U'ë': case U'È': case U'É': case U'Ê': case U'Ë': case U'ē': case U'ę': case U'ě': case U'Ę': case U'Ě':
				return "e";
			case U'ì': case U'í': case U'î': case U'ï': case U'Ì': case U'Í': case U'Î': case U'Ï': return "i";
			case U'ł': case U'Ł': case U'ľ': case U'Ľ': return "l";
			case U'ñ': case U'Ñ': case U'ń': case U'ň': case U'Ń': case U'Ň': return "n";
			case U'ò': case U'ó': case U'ô': case U'õ': case U'ö': case U'ø': case U'Ò': case U'Ó': case U'Ô': case U'Õ': case U'Ö': case U'Ø': case U'ő': case U'Ő':
				return "o";
			case U'œ': case U'Œ': return "oe";
			case U'ř': case U'Ř': return "r";
			case U'ś': case U'š': case U'Ś': case U'Š': return "s";
			case U'ß': return "ss";
			case U'ť': case U'Ť': return "t";
			case U'ù': case U'ú': case U'û': case U'ü': case U'Ù': case U'Ú': case U'Û': case U'Ü': case U'ů': case U'ű': case U'Ů': case U'Ű':
				return "u";
			case U'ý': case U'ÿ': case U'Ý': return "y";
			case U'ź': case U'ż': case U'ž': case U'Ź': case U'Ż': case U'Ž': return "z";
			case U'þ': case U'Þ': return "th";
			default: return nullptr;
			}
		}

		std::vector<std::string_view> Words(std::string_view a_s)
		{
			std::vector<std::string_view> w;
			std::size_t                   i = 0;
			while (i < a_s.size()) {
				while (i < a_s.size() && a_s[i] == ' ') ++i;
				const auto b = i;
				while (i < a_s.size() && a_s[i] != ' ') ++i;
				if (i > b) w.push_back(a_s.substr(b, i - b));
			}
			return w;
		}

		// Damerau-Levenshtein distance <= 1 between a word prefix of a_word and a_q
		// (a_q is a full query word, a_word a name word).
		bool OneTypo(std::string_view a_word, std::string_view a_q)
		{
			if (a_q.size() < 4) return false;
			const auto n = a_q.size();
			auto       within = [&](std::string_view w) {
                if (w.size() + 1 < n || w.size() > n + 1) return false;
                // classic O(n) check for edit distance <= 1 (incl. transposition)
                std::size_t i = 0;
                while (i < w.size() && i < n && w[i] == a_q[i]) ++i;
                if (i == w.size() && i == n) return true;
                auto rest = [&](std::size_t a, std::size_t b) { return w.substr(a) == a_q.substr(b); };
                if (w.size() == n) {
                    if (rest(i + 1, i + 1)) return true;  // substitution
                    if (i + 1 < n && w[i] == a_q[i + 1] && w[i + 1] == a_q[i] && rest(i + 2, i + 2)) return true;  // swap
                    return false;
                }
                if (w.size() == n + 1) return rest(i + 1, i);  // extra letter in word
                return rest(i, i + 1);                          // missing letter in word
			};
			// compare against the word prefix of similar length (typing in progress)
			for (std::size_t len : { n - 1, n, n + 1 }) {
				if (len <= a_word.size() && within(a_word.substr(0, len))) return true;
			}
			return false;
		}
	}

	std::string Normalize(std::string_view a_utf8)
	{
		std::string out;
		out.reserve(a_utf8.size());
		bool space = true;  // collapse leading spaces
		std::size_t i = 0;
		while (i < a_utf8.size()) {
			char32_t cp = Next(a_utf8, i);
			if (cp < 0x80) {
				char c = static_cast<char>(cp);
				if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
				const bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
				if (!alnum) {
					if (!space) {
						out.push_back(' ');
						space = true;
					}
					continue;
				}
				out.push_back(c);
				space = false;
				continue;
			}
			if (const char* f = Fold(cp)) {
				out += f;
				space = false;
				continue;
			}
			// simple lower-casing for Cyrillic / Greek
			if (cp >= 0x410 && cp <= 0x42F) cp += 0x20;
			else if (cp >= 0x400 && cp <= 0x40F) cp += 0x50;
			else if (cp >= 0x391 && cp <= 0x3A9) cp += 0x20;
			if (cp == 0x2019 || cp == 0x2018 || cp == 0xFFFD || cp == 0xA0 || (cp >= 0x2000 && cp <= 0x206F)) {
				if (!space) {
					out.push_back(' ');
					space = true;
				}
				continue;
			}
			Put(out, cp);
			space = false;
		}
		while (!out.empty() && out.back() == ' ') out.pop_back();
		return out;
	}

	namespace
	{
		// Calls a_fn(word) for each space-separated word; stops when it returns true.
		template <class F>
		bool AnyWord(std::string_view a_s, F&& a_fn)
		{
			std::size_t i = 0;
			while (i < a_s.size()) {
				while (i < a_s.size() && a_s[i] == ' ') ++i;
				const auto b = i;
				while (i < a_s.size() && a_s[i] != ' ') ++i;
				if (i > b && a_fn(a_s.substr(b, i - b))) return true;
			}
			return false;
		}
	}

	Matcher::Matcher(std::string a_normalizedQuery) :
		_q(std::move(a_normalizedQuery))
	{
		_words = Words(_q);  // views into _q (not moved again)
	}

	int Matcher::Score(std::string_view a_name) const
	{
		if (_q.empty()) return 0;
		if (a_name.size() < _words.size()) return -1;
		if (a_name == _q) return 1000;
		const int shorter = static_cast<int>(std::min<std::size_t>(a_name.size(), 200));  // tie-break: shorter names first
		if (a_name.starts_with(_q)) return 900 - shorter;
		// every query word starts some name word, in order
		{
			std::size_t k = 0;
			AnyWord(a_name, [&](std::string_view w) {
				if (k < _words.size() && w.starts_with(_words[k])) ++k;
				return k == _words.size();
			});
			if (k == _words.size()) return 700 - shorter;
		}
		if (a_name.find(_q) != std::string_view::npos) return 600 - shorter;
		// every query word found somewhere (any order); typos allowed on long words
		int typos = 0;
		for (auto& q : _words) {
			if (a_name.find(q) != std::string_view::npos) continue;
			if (AnyWord(a_name, [&](std::string_view w) { return OneTypo(w, q); })) {
				++typos;
				continue;
			}
			return -1;
		}
		return (typos ? 300 - 50 * std::min(typos, 4) : 450) - shorter;
	}

	int Score(std::string_view a_name, std::string_view a_query)
	{
		return Matcher(std::string(a_query)).Score(a_name);
	}
}
