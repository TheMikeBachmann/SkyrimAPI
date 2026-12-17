// Fuzzy "did you mean" suggestions for failed lookups.
#include "Suggest.h"
#include "Forms.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <unordered_set>
#include <vector>

namespace suggest
{
	// Similarity() against an already tokenized query; defined below it.
	double Score(const std::vector<std::string>& a_queryTokens, const std::string& a_queryJoined, std::string_view a_candidate);

	namespace
	{
		using FT = RE::FormType;

		constexpr double kMinScore = 0.55;

		// A name search runs on the game thread, which is frozen while it runs:
		// stop and return the best found so far after this long.
		constexpr auto kSearchBudget = std::chrono::milliseconds(300);

		// ---- string similarity ----------------------------------------------

		// Splits "IronSword", "iron_sword", "Iron Sword" and "fFOV" alike into
		// lower-case alphanumeric tokens.
		std::vector<std::string> Tokens(std::string_view a_text)
		{
			std::vector<std::string> out;
			std::string              cur;
			auto                     flush = [&] {
                if (!cur.empty()) {
                    out.push_back(std::move(cur));
                    cur.clear();
                }
			};
			for (std::size_t i = 0; i < a_text.size() && i < 128; ++i) {
				const auto c = static_cast<unsigned char>(a_text[i]);
				if (!std::isalnum(c)) {
					flush();
					continue;
				}
				if (std::isupper(c) && !cur.empty()) {
					const auto prev = static_cast<unsigned char>(a_text[i - 1]);
					const bool nextLower = i + 1 < a_text.size() && std::islower(static_cast<unsigned char>(a_text[i + 1]));
					if (std::islower(prev) || std::isdigit(prev) || (std::isupper(prev) && nextLower)) {
						flush();
					}
				} else if (std::isdigit(c) != 0 && !cur.empty() && !std::isdigit(static_cast<unsigned char>(cur.back()))) {
					flush();
				}
				cur.push_back(static_cast<char>(std::tolower(c)));
			}
			flush();
			return out;
		}

		std::size_t Levenshtein(std::string_view a, std::string_view b)
		{
			std::vector<std::size_t> prev(b.size() + 1), cur(b.size() + 1);
			for (std::size_t j = 0; j <= b.size(); ++j) {
				prev[j] = j;
			}
			for (std::size_t i = 1; i <= a.size(); ++i) {
				cur[0] = i;
				for (std::size_t j = 1; j <= b.size(); ++j) {
					const std::size_t sub = prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
					cur[j] = std::min({ prev[j] + 1, cur[j - 1] + 1, sub });
				}
				std::swap(prev, cur);
			}
			return prev[b.size()];
		}

		double Ratio(std::string_view a, std::string_view b)
		{
			const auto longest = std::max(a.size(), b.size());
			return longest == 0 ? 0.0 : 1.0 - static_cast<double>(Levenshtein(a, b)) / static_cast<double>(longest);
		}

		std::string Join(const std::vector<std::string>& a_tokens)
		{
			std::string s;
			for (const auto& t : a_tokens) {
				s += t;
			}
			return s;
		}

		double Clamp01(double v) { return std::clamp(v, 0.0, 1.0); }

		// A query tokenized once, for scoring against many candidates.
		struct Prepared
		{
			explicit Prepared(std::string_view a_query) :
				tokens(Tokens(a_query)), joined(Join(tokens)) {}

			[[nodiscard]] double Score(std::string_view a_candidate) const { return suggest::Score(tokens, joined, a_candidate); }

			std::vector<std::string> tokens;
			std::string              joined;
		};

		// ---- form helpers ---------------------------------------------------

		std::vector<FT> TypesFor(Want a_want)
		{
			static constexpr std::array items{ FT::Weapon, FT::Armor, FT::Ammo, FT::Misc, FT::AlchemyItem, FT::Ingredient,
				FT::Book, FT::KeyMaster, FT::SoulGem, FT::Scroll, FT::Light, FT::LeveledItem };
			std::vector<FT> out;
			auto            addItems = [&] { out.insert(out.end(), items.begin(), items.end()); };
			switch (a_want) {
			case Want::Item:
				addItems();
				break;
			case Want::Equipable:
				addItems();
				out.push_back(FT::Spell);
				break;
			case Want::Spawnable:
				out = { FT::NPC, FT::LeveledNPC };
				addItems();
				break;
			case Want::Perk:
				out = { FT::Perk };
				break;
			case Want::Spell:
				out = { FT::Spell };
				break;
			case Want::Weather:
				out = { FT::Weather };
				break;
			case Want::Enchantment:
				out = { FT::Enchantment };
				break;
			case Want::MagicEffect:
				out = { FT::MagicEffect };
				break;
			case Want::Poison:
				out = { FT::AlchemyItem };
				break;
			case Want::Any:
				out = { FT::NPC, FT::LeveledNPC, FT::Perk, FT::Spell, FT::Shout, FT::Weather, FT::Race, FT::Enchantment, FT::MagicEffect };
				addItems();
				break;
			}
			return out;
		}

		bool TypeOk(const RE::TESForm* a_form, const std::vector<FT>& a_types)
		{
			return a_form && std::ranges::find(a_types, a_form->GetFormType()) != a_types.end();
		}

		std::optional<RE::FormID> ParseHex(std::string_view a_text)
		{
			if (a_text.starts_with("0x") || a_text.starts_with("0X")) {
				a_text.remove_prefix(2);
			}
			if (a_text.empty() || a_text.size() > 8) {
				return std::nullopt;
			}
			RE::FormID id{};
			auto [ptr, ec] = std::from_chars(a_text.data(), a_text.data() + a_text.size(), id, 16);
			if (ec != std::errc{} || ptr != a_text.data() + a_text.size()) {
				return std::nullopt;
			}
			return id;
		}

		std::vector<const RE::TESFile*> LoadedPlugins()
		{
			std::vector<const RE::TESFile*> out;
			if (auto dh = RE::TESDataHandler::GetSingleton()) {
				const auto mods = dh->GetLoadedMods();
				for (std::uint8_t i = 0; i < dh->GetLoadedModCount(); ++i) {
					out.push_back(mods[i]);
				}
				const auto light = dh->GetLoadedLightMods();
				for (std::uint16_t i = 0; i < dh->GetLoadedLightModCount(); ++i) {
					out.push_back(light[i]);
				}
			}
			return out;
		}

		RE::FormID Compose(const RE::TESFile* a_file, RE::FormID a_local)
		{
			return a_file->IsLight() ?
			           (0xFE000000u | (static_cast<RE::FormID>(a_file->GetSmallFileCompileIndex()) << 12) | (a_local & 0xFFF)) :
			           ((static_cast<RE::FormID>(a_file->GetCompileIndex()) << 24) | (a_local & 0xFFFFFF));
		}

		// Collects scored suggestions, keeping one entry per form.
		struct Collector
		{
			struct Entry
			{
				json                value;
				double              score;
				const RE::TESForm*  form{ nullptr };  // described in Finish, only if it makes the cut
				std::string         reason;
			};
			std::vector<Entry>             entries;
			std::unordered_set<RE::FormID> seen;
			std::unordered_set<std::string> seenKeys;

			void AddForm(const RE::TESForm* a_form, double a_score, std::string a_reason)
			{
				if (!a_form || !seen.insert(a_form->GetFormID()).second) {
					return;
				}
				entries.push_back({ json{}, a_score, a_form, std::move(a_reason) });
			}

			void AddValue(json a_value, const std::string& a_key, double a_score)
			{
				if (!seenKeys.insert(a_key).second) {
					return;
				}
				a_value["score"] = std::round(Clamp01(a_score) * 100.0) / 100.0;
				entries.push_back({ std::move(a_value), a_score });
			}

			json Finish(std::size_t a_limit)
			{
				std::ranges::stable_sort(entries, [](const Entry& a, const Entry& b) { return a.score > b.score; });
				json out = json::array();
				for (std::size_t i = 0; i < entries.size() && i < a_limit; ++i) {
					auto& e = entries[i];
					if (e.form) {
						e.value = forms::Describe(e.form);
						e.value["score"] = std::round(Clamp01(e.score) * 100.0) / 100.0;
						e.value["reason"] = std::move(e.reason);
					}
					out.push_back(std::move(e.value));
				}
				return out;
			}
		};

		// Forms whose hex ID is one typo away from a_id (one digit changed, two
		// neighbouring digits swapped) or that share its local ID in another plugin.
		void HexNeighbours(Collector& a_out, RE::FormID a_id, const std::vector<FT>& a_types)
		{
			auto consider = [&](RE::FormID a_candidate, double a_score, const std::string& a_reason) {
				if (a_candidate == a_id) {
					return;
				}
				auto form = RE::TESForm::LookupByID(a_candidate);
				if (TypeOk(form, a_types)) {
					a_out.AddForm(form, a_score, a_reason);
				}
			};

			for (auto file : LoadedPlugins()) {
				consider(Compose(file, a_id), 0.8, std::format("same local ID in {}", file->GetFilename()));
			}
			for (int digit = 0; digit < 8; ++digit) {
				const int shift = digit * 4;
				for (RE::FormID v = 0; v < 16; ++v) {
					consider((a_id & ~(0xFu << shift)) | (v << shift), 0.6, "one hex digit different");
				}
			}
			for (int digit = 0; digit < 7; ++digit) {
				const int  shift = digit * 4;
				const auto lo = (a_id >> shift) & 0xF;
				const auto hi = (a_id >> (shift + 4)) & 0xF;
				const auto swapped = (a_id & ~(0xFFu << shift)) | (lo << (shift + 4)) | (hi << shift);
				consider(swapped, 0.65, "two hex digits swapped");
			}
		}

		void NameSearch(Collector& a_out, std::string_view a_query, const std::vector<FT>& a_types)
		{
			auto dh = RE::TESDataHandler::GetSingleton();
			if (!dh) {
				return;
			}
			const Prepared    query(a_query);
			const auto        deadline = std::chrono::steady_clock::now() + kSearchBudget;
			std::size_t       seen = 0;
			for (auto type : a_types) {
				for (auto form : dh->GetFormArray(type)) {
					if (!form) {
						continue;
					}
					if (++seen % 256 == 0 && std::chrono::steady_clock::now() > deadline) {
						spdlog::warn("suggest: name search for '{}' stopped after {} ms ({} forms checked)", a_query, kSearchBudget.count(), seen);
						return;
					}
					const char* name = form->GetName();
					const char* edid = form->GetFormEditorID();
					double      best = 0.0;
					const char* how = "name";
					if (name && *name) {
						best = query.Score(name);
					}
					if (edid && *edid) {
						if (auto s = query.Score(edid); s > best) {
							best = s;
							how = "editorId";
						}
					}
					if (best >= kMinScore) {
						a_out.AddForm(form, best, std::format("similar {}", how));
					}
				}
			}
		}

		template <class Range, class NameOf, class Make>
		json StringSearch(std::string_view a_query, const Range& a_range, NameOf a_nameOf, Make a_make, std::size_t a_limit)
		{
			Collector c;
			for (const auto& item : a_range) {
				const std::string name = a_nameOf(item);
				if (name.empty()) {
					continue;
				}
				const auto s = Similarity(a_query, name);
				if (s >= kMinScore) {
					c.AddValue(a_make(item), name, s);
				}
			}
			return c.Finish(a_limit);
		}
	}

	double Similarity(std::string_view a_query, std::string_view a_candidate)
	{
		return Prepared(a_query).Score(a_candidate);
	}

	double Score(const std::vector<std::string>& qt, const std::string& q, std::string_view a_candidate)
	{
		// q is the query tokens joined, c the candidate's (see Similarity).
		const auto ct = Tokens(a_candidate);
		if (qt.empty() || ct.empty()) {
			return 0.0;
		}
		const auto c = Join(ct);
		if (q == c) {
			return 1.0;
		}

		double best = Ratio(q, c);

		// One string inside the other ("iron sword" in "Iron Sword of Burning").
		if (q.size() >= 3 && c.find(q) != std::string::npos) {
			best = std::max(best, 0.7 + 0.25 * static_cast<double>(q.size()) / static_cast<double>(c.size()));
		} else if (c.size() >= 3 && q.find(c) != std::string::npos) {
			best = std::max(best, 0.55 + 0.25 * static_cast<double>(c.size()) / static_cast<double>(q.size()));
		}

		// Word by word, tolerant of typos, order and prefixes ("dragn bone swrd").
		double sum = 0.0;
		for (const auto& qw : qt) {
			double w = 0.0;
			for (const auto& cw : ct) {
				if (qw == cw) {
					w = 1.0;
					break;
				}
				if (qw.size() >= 3 && cw.starts_with(qw)) {
					w = std::max(w, 0.9);
				}
				if (qw.size() >= 3 && cw.size() >= 3) {
					if (auto r = Ratio(qw, cw); r >= 0.6) {
						w = std::max(w, r);
					}
				}
			}
			sum += w;
		}
		const double coverage = sum / static_cast<double>(qt.size());
		const double extra = std::min(1.0, static_cast<double>(qt.size()) / static_cast<double>(ct.size()));
		best = std::max(best, coverage * (0.8 + 0.15 * extra));

		return Clamp01(best);
	}

	json Forms(const json& a_query, Want a_want, std::size_t a_limit)
	{
		const auto types = TypesFor(a_want);
		Collector  out;

		if (a_query.is_number_integer() || a_query.is_number_unsigned()) {
			HexNeighbours(out, a_query.get<RE::FormID>(), types);
			return out.Finish(a_limit);
		}
		if (!a_query.is_string()) {
			return json::array();
		}
		const auto text = a_query.get<std::string>();

		// "Plugin.esp|0x123" / "Plugin.esp:123"
		if (auto sep = text.find_first_of("|:"); sep != std::string::npos) {
			const auto plugin = text.substr(0, sep);
			const auto local = ParseHex(std::string_view(text).substr(sep + 1));
			auto       dh = RE::TESDataHandler::GetSingleton();
			if (dh && dh->LookupModByName(plugin)) {
				if (local) {
					// Plugin is fine, the ID is not: try typos of the local ID
					// in that plugin and the same ID in other plugins.
					const auto file = dh->LookupModByName(plugin);
					HexNeighbours(out, Compose(file, *local), types);
				}
			} else {
				// Unknown plugin name: suggest loaded plugins with a similar name,
				// with the form they hold under that ID when there is one.
				for (auto file : LoadedPlugins()) {
					const auto name = std::string(file->GetFilename());
					const auto s = std::max(Similarity(plugin, name), Similarity(plugin, name.substr(0, name.rfind('.'))));
					if (s < kMinScore) {
						continue;
					}
					auto form = local ? RE::TESForm::LookupByID(Compose(file, *local)) : nullptr;
					if (TypeOk(form, types)) {
						out.AddForm(form, s, std::format("plugin '{}' is not loaded; '{}' is", plugin, name));
					} else {
						out.AddValue({ { "plugin", name }, { "reason", "loaded plugin with a similar name" } }, name, s * 0.9);
					}
				}
			}
			return out.Finish(a_limit);
		}

		if (auto id = ParseHex(text); id && (text.starts_with("0x") || text.starts_with("0X") || text.size() >= 5)) {
			HexNeighbours(out, *id, types);
		}
		NameSearch(out, text, types);
		return out.Finish(a_limit);
	}

	json FormsOfType(std::string_view a_name, RE::FormType a_type, std::size_t a_limit)
	{
		Collector out;
		NameSearch(out, a_name, { a_type });
		return out.Finish(a_limit);
	}

	json Refs(const json& a_query, std::size_t a_limit)
	{
		Collector c;
		auto      describe = [&](RE::TESObjectREFR* a_ref, double a_score, std::string a_reason) {
            if (!a_ref || !c.seen.insert(a_ref->GetFormID()).second) {
                return;
            }
            json j = {
                { "refId", forms::FormIDString(a_ref->GetFormID()) },
                { "base", forms::Describe(a_ref->GetBaseObject()) },
                { "score", std::round(Clamp01(a_score) * 100.0) / 100.0 },
                { "reason", std::move(a_reason) },
            };
            if (const char* name = a_ref->GetDisplayFullName(); name && *name) {
                j["name"] = name;
            }
            c.entries.push_back({ std::move(j), a_score });
		};

		std::vector<RE::Actor*> actors;
		actors.push_back(RE::PlayerCharacter::GetSingleton());
		if (auto pl = RE::ProcessLists::GetSingleton()) {
			pl->ForEachHighActor([&](RE::Actor* a) {
				if (a) {
					actors.push_back(a);
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}

		// A base form ID (NPC_) where a reference was expected: point at the
		// loaded actors made from it.
		if (auto form = forms::Resolve(a_query)) {
			if (auto npc = form->As<RE::TESNPC>()) {
				for (auto a : actors) {
					if (a->GetActorBase() == npc) {
						describe(a, 0.95, "loaded actor whose base is this NPC_ form (actor routes take a reference ID)");
					}
				}
			}
		}

		if (a_query.is_string()) {
			const auto text = a_query.get<std::string>();
			for (auto a : actors) {
				const char* name = a->GetDisplayFullName();
				if (name && *name) {
					if (auto s = Similarity(text, name); s >= kMinScore) {
						describe(a, s, "loaded actor with a similar name");
					}
				}
			}
		}
		return c.Finish(a_limit);
	}

	json ActorValues(std::string_view a_query, std::size_t a_limit)
	{
		std::vector<std::string> names;
		for (auto i = 0; i < static_cast<int>(RE::ActorValue::kTotal); ++i) {
			if (auto info = RE::ActorValueList::GetActorValueInfo(static_cast<RE::ActorValue>(i)); info && info->enumName) {
				names.emplace_back(info->enumName);
			}
		}
		return StringSearch(
			a_query, names, [](const std::string& s) { return s; },
			[](const std::string& s) { return json{ { "name", s } }; }, a_limit);
	}

	json Settings(std::string_view a_query, std::size_t a_limit)
	{
		struct Item
		{
			std::string name;
			const char* collection;
		};
		std::vector<Item> all;
		if (auto prefs = RE::INIPrefSettingCollection::GetSingleton()) {
			for (auto s : prefs->settings) {
				if (s && s->GetName()) {
					all.push_back({ s->GetName(), "prefs" });
				}
			}
		}
		if (auto ini = RE::INISettingCollection::GetSingleton()) {
			for (auto s : ini->settings) {
				if (s && s->GetName()) {
					all.push_back({ s->GetName(), "ini" });
				}
			}
		}
		if (auto gmst = RE::GameSettingCollection::GetSingleton()) {
			for (auto& item : gmst->settings) {
				if (item.second && item.second->GetName()) {
					all.push_back({ item.second->GetName(), "game" });
				}
			}
		}

		// INI names carry their section ("fDefaultWorldFOV:Display"); a query
		// without one is compared against the name part only.
		const bool queryHasSection = a_query.find(':') != std::string_view::npos;
		Collector  c;
		for (const auto& item : all) {
			std::string_view compare = item.name;
			if (!queryHasSection) {
				compare = compare.substr(0, compare.find(':'));
			}
			const auto s = Similarity(a_query, compare);
			if (s >= kMinScore) {
				c.AddValue({ { "name", item.name }, { "collection", item.collection } }, item.name, s);
			}
		}
		return c.Finish(a_limit);
	}

	json FormTypes(std::string_view a_query, std::size_t a_limit)
	{
		Collector c;
		for (auto i = 1; i < static_cast<int>(RE::FormType::Max); ++i) {
			const auto sig = std::string(RE::FormTypeToString(static_cast<RE::FormType>(i)));
			if (sig.empty()) {
				continue;
			}
			// Signatures are 4 letters; compare case-insensitively, plain ratio.
			std::string q(a_query), s(sig);
			std::ranges::transform(q, q.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
			const double score = Ratio(q, s);
			if (score >= 0.5) {
				c.AddValue({ { "type", sig } }, sig, score);
			}
		}
		return c.Finish(a_limit);
	}
}
