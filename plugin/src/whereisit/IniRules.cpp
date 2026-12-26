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

#include "IniRules.h"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace ifd::rules
{
	std::string_view Trim(std::string_view a_s)
	{
		while (!a_s.empty() && std::isspace(static_cast<unsigned char>(a_s.front()))) a_s.remove_prefix(1);
		while (!a_s.empty() && std::isspace(static_cast<unsigned char>(a_s.back()))) a_s.remove_suffix(1);
		return a_s;
	}

	namespace
	{
		bool ParseHex(std::string_view a_s, std::uint32_t& a_out)
		{
			a_s = Trim(a_s);
			if (a_s.size() > 2 && a_s[0] == '0' && (a_s[1] == 'x' || a_s[1] == 'X')) a_s.remove_prefix(2);
			if (a_s.empty() || a_s.size() > 8) return false;
			auto [p, ec] = std::from_chars(a_s.data(), a_s.data() + a_s.size(), a_out, 16);
			return ec == std::errc{} && p == a_s.data() + a_s.size();
		}

		bool IsPluginName(std::string_view a_s)
		{
			a_s = Trim(a_s);
			if (a_s.size() < 5) return false;
			std::string ext(a_s.substr(a_s.size() - 4));
			std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return ext == ".esp" || ext == ".esm" || ext == ".esl";
		}

		std::vector<std::string_view> Split(std::string_view a_s, char a_sep)
		{
			std::vector<std::string_view> out;
			std::size_t                   b = 0;
			for (std::size_t i = 0; i <= a_s.size(); ++i) {
				if (i == a_s.size() || a_s[i] == a_sep) {
					out.push_back(Trim(a_s.substr(b, i - b)));
					b = i + 1;
				}
			}
			return out;
		}

		template <class F>
		void ForEachLine(std::string_view a_text, F&& a_fn)
		{
			if (a_text.starts_with("\xEF\xBB\xBF")) a_text.remove_prefix(3);  // UTF-8 BOM
			int         n = 0;
			std::size_t b = 0;
			for (std::size_t i = 0; i <= a_text.size(); ++i) {
				if (i == a_text.size() || a_text[i] == '\n') {
					++n;
					auto line = a_text.substr(b, i - b);
					if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
					b = i + 1;
					// comments: ';' or '#' at the start, or " ;" later
					auto t = Trim(line);
					if (t.empty() || t[0] == ';' || t[0] == '#' || t[0] == '[') continue;
					if (auto c = t.find(';'); c != std::string_view::npos) t = Trim(t.substr(0, c));
					if (!t.empty()) a_fn(t, n);
				}
			}
		}

		std::string Lower(std::string_view a_s)
		{
			std::string s(a_s);
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return s;
		}
	}

	Ident ParseIdent(std::string_view a_text)
	{
		Ident id;
		auto  t = Trim(a_text);
		if (t.empty()) return id;
		// FormID~Plugin
		if (auto p = t.find('~'); p != std::string_view::npos) {
			std::uint32_t v = 0;
			if (ParseHex(t.substr(0, p), v) && IsPluginName(t.substr(p + 1))) {
				id.localId = v;
				id.plugin = std::string(Trim(t.substr(p + 1)));
			}
			return id;
		}
		// FormID - Plugin (old SPID syntax)
		if (auto p = t.find(" - "); p != std::string_view::npos) {
			std::uint32_t v = 0;
			if (ParseHex(t.substr(0, p), v) && IsPluginName(t.substr(p + 3))) {
				id.localId = v;
				id.plugin = std::string(Trim(t.substr(p + 3)));
				return id;
			}
		}
		// a bare hex FormID means a vanilla (Skyrim.esm) form for SPID
		if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
			std::uint32_t v = 0;
			if (ParseHex(t, v)) {
				id.localId = v & 0x00FFFFFF;
				id.plugin = "Skyrim.esm";
			}
			return id;
		}
		id.editorId = std::string(t);
		return id;
	}

	std::vector<SpidRule> ParseSpid(std::string_view a_text)
	{
		std::vector<SpidRule> out;
		ForEachLine(a_text, [&](std::string_view a_line, int a_n) {
			const auto eq = a_line.find('=');
			if (eq == std::string_view::npos) return;
			const auto type = Lower(Trim(a_line.substr(0, eq)));
			if (type != "item" && type != "outfit" && type != "deathitem" && type != "sleepoutfit") return;
			const auto fields = Split(a_line.substr(eq + 1), '|');
			if (fields.empty()) return;
			SpidRule r;
			r.type = type;
			r.form = ParseIdent(fields[0]);
			if (!r.form.Valid()) return;
			auto at = [&](std::size_t i) { return i < fields.size() ? std::string(fields[i]) : std::string(); };
			r.strings = at(1);
			r.forms = at(2);
			r.levels = at(3);
			r.traits = at(4);
			r.count = at(5);
			r.chance = at(6);
			r.line = a_n;
			r.raw = std::string(a_line);
			out.push_back(std::move(r));
		});
		return out;
	}

	std::vector<CidRule> ParseCid(std::string_view a_text)
	{
		std::vector<CidRule> out;
		ForEachLine(a_text, [&](std::string_view a_line, int a_n) {
			const auto eq = a_line.find('=');
			if (eq == std::string_view::npos) return;
			CidRule r;
			r.container = ParseIdent(a_line.substr(0, eq));
			auto value = Trim(a_line.substr(eq + 1));
			if (auto q = value.rfind('?'); q != std::string_view::npos) {
				r.chance = std::string(Trim(value.substr(q + 1)));
				value = Trim(value.substr(0, q));
			}
			if (auto k = value.rfind('@'); k != std::string_view::npos) {
				r.keyword = std::string(Trim(value.substr(k + 1)));
				value = Trim(value.substr(0, k));
			}
			const auto fields = Split(value, '|');
			if (fields.empty()) return;
			r.item = ParseIdent(fields[0]);
			if (fields.size() > 1) r.count = std::string(fields[1]);
			if (fields.size() > 2) r.location = std::string(fields[2]);
			if (!r.container.Valid() || !r.item.Valid()) return;
			r.line = a_n;
			r.raw = std::string(a_line);
			out.push_back(std::move(r));
		});
		return out;
	}
}
