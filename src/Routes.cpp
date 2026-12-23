// REST routes. Dispatch() runs on a network thread; every handler body runs on
// the game's main thread via SKSE's task interface.
#include "Api.h"
#include "Catalog.h"
#include "Errors.h"
#include "Items.h"
#include "Forms.h"
#include "Game.h"
#include "Suggest.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
	using api::Response;

	using api::ApiError;

	// How long a dead actor must lie still before it may be deleted.
	constexpr float kSettleAfterDeath = 10.0f;

	// Longest on-screen message accepted by /notify; the HUD cuts off longer ones.
	constexpr std::size_t kMaxNotifyLength = 200;

	struct Ctx
	{
		json params = json::object();  // from the path, e.g. {ref}
		json query = json::object();
		json body = json::object();

		// Looks in path params, then body, then query string.
		[[nodiscard]] const json* find(const char* a_key) const
		{
			for (const json* src : { &params, &body, &query }) {
				if (src->is_object()) {
					if (auto it = src->find(a_key); it != src->end() && !it->is_null()) {
						return &*it;
					}
				}
			}
			return nullptr;
		}

		[[nodiscard]] const json& require(const char* a_key) const
		{
			if (auto v = find(a_key)) {
				return *v;
			}
			throw ApiError(400, std::format("missing required field '{}'", a_key));
		}

		template <class T>
		[[nodiscard]] T get(const char* a_key, T a_default) const
		{
			auto v = find(a_key);
			if (!v) {
				return a_default;
			}
			if constexpr (std::is_arithmetic_v<T> && !std::is_same_v<T, bool>) {
				if (v->is_string()) {  // query-string values arrive as text
					try {
						return static_cast<T>(std::stod(v->get<std::string>()));
					} catch (...) {
						throw ApiError(400, std::format("field '{}' must be a number", a_key));
					}
				}
			}
			if constexpr (std::is_same_v<T, bool>) {
				if (v->is_string()) {
					auto s = v->get<std::string>();
					return s == "1" || s == "true" || s == "yes";
				}
			}
			try {
				return v->get<T>();
			} catch (const json::exception&) {
				throw ApiError(400, std::format("field '{}' has the wrong type", a_key));
			}
		}
	};

	using Handler = std::function<json(Ctx&)>;

	struct Route
	{
		std::string              method;
		std::vector<std::string> segments;
		bool                     needsWorld;
		Handler                  handler;
	};

	std::vector<std::string> Split(std::string_view a_path)
	{
		std::vector<std::string> out;
		std::size_t              start = 0;
		while (start <= a_path.size()) {
			auto end = a_path.find('/', start);
			if (end == std::string_view::npos) {
				end = a_path.size();
			}
			if (end > start) {
				out.emplace_back(a_path.substr(start, end - start));
			}
			start = end + 1;
		}
		return out;
	}

	std::string Lower(std::string s)
	{
		std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	}

	// ---- lookups that turn request fields into game objects ---------------

	RE::Actor* RequireActor(const Ctx& c, const char* a_key = "ref")
	{
		const auto& id = c.require(a_key);
		auto        actor = forms::ResolveActor(id);
		if (!actor) {
			throw ApiError(404, std::format("no loaded actor matches {} (use a reference ID from GET /api/v1/actors, or \"player\")", id.dump()),
				"actor_not_found", suggest::Refs(id));
		}
		return actor;
	}

	RE::TESObjectREFR* RequireRef(const Ctx& c, const char* a_key = "ref")
	{
		const auto& id = c.require(a_key);
		auto        ref = forms::ResolveRef(id);
		if (!ref) {
			throw ApiError(404, std::format("no loaded reference matches {} (use a reference ID from GET /api/v1/actors, or \"player\")", id.dump()),
				"ref_not_found", suggest::Refs(id));
		}
		return ref;
	}

	using api::ThrowFormNotFound;

	template <class T>
	T* RequireForm(const Ctx& c, const char* a_key, std::string_view a_what, suggest::Want a_want)
	{
		return api::RequireFormAs<T>(c.require(a_key), a_key, a_what, a_want);
	}

	items::Properties PropertiesOf(const Ctx& c)
	{
		auto j = c.find("properties");
		return items::Parse(j ? *j : json());
	}

	// For an item the caller chose directly, properties that don't fit are an
	// error. (For items rolled from a leveled list they are skipped instead.)
	void RequireFits(const items::Properties& a_props, const RE::TESBoundObject* a_item)
	{
		auto problems = items::Problems(a_props, a_item);
		if (problems.empty()) {
			return;
		}
		std::string msg = "properties don't fit this item: ";
		for (std::size_t i = 0; i < problems.size(); ++i) {
			msg += (i ? "; " : "") + problems[i];
		}
		ApiError e(400, msg);
		e.extra = { { "code", "invalid_properties" }, { "problems", problems }, { "suggestions", items::Alternatives(a_props, a_item) } };
		throw e;
	}

	bool IsLeveledItem(const RE::TESForm* a_form) { return a_form && a_form->Is(RE::FormType::LeveledItem); }

	// Items handed out must be normal player items (see catalog::Classify):
	// skins, unnamed test objects and model-less records can break the game.
	void RequireCatalogItem(const RE::TESBoundObject* a_item)
	{
		if (!a_item || IsLeveledItem(a_item) || !catalog::IsItemType(a_item) || catalog::Classify(a_item)) {
			return;
		}
		const char* name = a_item->GetName();
		throw ApiError(400, std::format("{} ({}) is not an item players can normally carry (it is unnamed, flagged non-playable, has no model or is a bound weapon), so it can't be added safely; GET /api/v1/catalog lists the items that can",
								forms::FormIDString(a_item->GetFormID()), name && *name ? name : "unnamed"),
			"unsafe_item", catalog::Similar(a_item));
	}

	// The per-copy data this API can set, for one stack of an inventory entry.
	json DescribeInstance(RE::ExtraDataList* a_list)
	{
		json j = json::object();
		if (!a_list) {
			return j;
		}
		if (auto x = a_list->GetByType<RE::ExtraTextDisplayData>(); x && x->IsPlayerSet() && !x->displayName.empty()) {
			j["name"] = x->displayName.c_str();
		}
		if (auto x = a_list->GetByType<RE::ExtraHealth>(); x && x->health != 1.0f) {
			j["temper"] = x->health;
		}
		if (auto x = a_list->GetByType<RE::ExtraEnchantment>(); x && x->enchantment) {
			j["enchantment"] = forms::Describe(x->enchantment);
			if (x->charge) {
				j["maxCharge"] = x->charge;
			}
		}
		if (auto x = a_list->GetByType<RE::ExtraCharge>()) {
			j["charge"] = x->charge;
		}
		if (auto x = a_list->GetByType<RE::ExtraPoison>(); x && x->poison) {
			j["poison"] = forms::Describe(x->poison);
			j["poison"]["count"] = x->count;
		}
		if (!j.empty()) {
			j["count"] = a_list->GetCount();
			j["worn"] = a_list->GetWorn();
		}
		return j;
	}

	// ---- perks --------------------------------------------------------------

	struct PerkPlace
	{
		std::string   skill;  // "One-Handed"
		std::uint32_t order;  // position in the skill's tree walk, for stable listing
		std::uint8_t  rank;   // 1-based rank within its chain
		std::uint8_t  ranks;  // ranks in the chain
	};

	// Every perk reachable from the 18 skill trees, with its skill and rank.
	// Built once; the trees don't change after data load.
	const std::vector<std::pair<RE::BGSPerk*, PerkPlace>>& PerkTrees()
	{
		static const auto trees = [] {
			std::vector<std::pair<RE::BGSPerk*, PerkPlace>> out;
			std::unordered_set<RE::BGSPerk*>                 seen;
			std::uint32_t                                    order = 0;
			for (auto av = static_cast<int>(RE::ActorValue::kOneHanded); av <= static_cast<int>(RE::ActorValue::kEnchanting); ++av) {
				auto info = RE::ActorValueList::GetActorValueInfo(static_cast<RE::ActorValue>(av));
				if (!info || !info->perkTree) {
					continue;
				}
				const char* fullName = info->GetFullName();
				std::string skill = fullName && *fullName ? fullName : (info->enumName ? info->enumName : "");

				std::vector<RE::BGSSkillPerkTreeNode*>          queue{ info->perkTree };
				std::unordered_set<RE::BGSSkillPerkTreeNode*> visited{ info->perkTree };
				for (std::size_t i = 0; i < queue.size(); ++i) {
					auto node = queue[i];
					if (node->perk && !seen.contains(node->perk)) {
						// A multi-rank perk is a chain of perk forms linked by nextPerk.
						std::vector<RE::BGSPerk*> chain;
						for (auto p = node->perk; p && !seen.contains(p) && chain.size() < 10; p = p->nextPerk) {
							seen.insert(p);
							chain.push_back(p);
						}
						for (std::size_t r = 0; r < chain.size(); ++r) {
							out.push_back({ chain[r], { skill, order++, static_cast<std::uint8_t>(r + 1), static_cast<std::uint8_t>(chain.size()) } });
						}
					}
					for (auto child : node->children) {
						if (child && visited.insert(child).second) {
							queue.push_back(child);
						}
					}
				}
			}
			return out;
		}();
		return trees;
	}

	const PerkPlace* FindPerkPlace(const RE::BGSPerk* a_perk)
	{
		static const auto index = [] {
			std::unordered_map<const RE::BGSPerk*, const PerkPlace*> m;
			for (auto& [perk, place] : PerkTrees()) {
				m.emplace(perk, &place);
			}
			return m;
		}();
		auto it = index.find(a_perk);
		return it == index.end() ? nullptr : it->second;
	}

	json DescribePerk(RE::BGSPerk* a_perk, RE::Actor* a_actor, bool a_details)
	{
		json j = forms::Describe(a_perk);
		const char* name = a_perk->GetName();
		if (auto place = FindPerkPlace(a_perk)) {
			j["skill"] = place->skill;
			j["rank"] = place->rank;
			j["ranks"] = place->ranks;
		} else {
			j["skill"] = nullptr;
		}
		// Perks outside the skill trees without a name are the game's own
		// bookkeeping (racial bonuses, skill boosts...), not player-facing perks.
		j["internal"] = !FindPerkPlace(a_perk) && (!name || !*name || a_perk->data.hidden || !a_perk->data.playable);
		j["has"] = a_actor->HasPerk(a_perk);
		if (a_details) {
			j["requirementsMet"] = !a_perk->perkConditions.head || a_perk->perkConditions.IsTrue(a_actor, a_actor);
			RE::BSString text;
			a_perk->GetDescription(text, a_perk);
			if (!text.empty()) {
				j["description"] = text.c_str();
			}
		}
		return j;
	}

	RE::ActorValue RequireActorValue(const Ctx& c)
	{
		const auto name = c.require("name").get<std::string>();
		auto       av = RE::ActorValueList::LookupActorValueByName(name.c_str());
		if (av == RE::ActorValue::kNone) {
			throw ApiError(404, std::format("unknown actor value '{}'", name), "unknown_actor_value", suggest::ActorValues(name));
		}
		return av;
	}

	// ---- settings ----------------------------------------------------------

	struct FoundSetting
	{
		RE::Setting*     setting{ nullptr };
		std::string_view collection;
	};

	FoundSetting FindSetting(const std::string& a_name)
	{
		if (auto prefs = RE::INIPrefSettingCollection::GetSingleton()) {
			if (auto s = prefs->GetSetting(a_name)) {
				return { s, "prefs" };
			}
		}
		if (auto ini = RE::INISettingCollection::GetSingleton()) {
			if (auto s = ini->GetSetting(a_name)) {
				return { s, "ini" };
			}
		}
		if (auto gmst = RE::GameSettingCollection::GetSingleton()) {
			if (auto s = gmst->GetSetting(a_name.c_str())) {
				return { s, "game" };
			}
		}
		return {};
	}

	json SettingValue(const RE::Setting* s)
	{
		using T = RE::Setting::Type;
		switch (s->GetType()) {
		case T::kBool:
			return s->GetBool();
		case T::kCharacter:
			return s->GetCharacter();
		case T::kUnsignedCharacter:
			return s->GetUnsignedCharacter();
		case T::kInteger:
			return s->GetInteger();
		case T::kUnsignedInteger:
			return s->GetUnsignedInteger();
		case T::kFloat:
			return s->GetFloat();
		case T::kString:
			return s->GetString() ? json(s->GetString()) : json(nullptr);
		case T::kColorRGB:
		case T::kColorRGBA:
			return std::format("0x{:08X}", s->GetColor());
		default:
			return nullptr;
		}
	}

	json DescribeSetting(const RE::Setting* s, std::string_view a_collection)
	{
		return { { "name", s->GetName() }, { "collection", a_collection }, { "value", SettingValue(s) } };
	}

	void AssignSetting(RE::Setting* s, const json& v)
	{
		using T = RE::Setting::Type;
		try {
			switch (s->GetType()) {
			case T::kBool:
				s->data.b = v.is_boolean() ? v.get<bool>() : v.get<double>() != 0.0;
				break;
			case T::kCharacter:
				s->data.c = static_cast<std::int8_t>(v.get<int>());
				break;
			case T::kUnsignedCharacter:
				s->data.h = static_cast<std::uint8_t>(v.get<int>());
				break;
			case T::kInteger:
				s->data.i = v.get<std::int32_t>();
				break;
			case T::kUnsignedInteger:
				s->data.u = v.get<std::uint32_t>();
				break;
			case T::kFloat:
				s->data.f = v.get<float>();
				break;
			default:
				throw ApiError(400, std::format("setting '{}' has a type this API cannot change", s->GetName()));
			}
		} catch (const json::exception&) {
			throw ApiError(400, std::format("value {} does not fit setting '{}'", v.dump(), s->GetName()));
		}
	}

	bool PersistSetting(RE::Setting* s, std::string_view a_collection)
	{
		if (a_collection == "prefs") {
			return RE::INIPrefSettingCollection::GetSingleton()->WriteSetting(s);
		}
		if (a_collection == "ini") {
			return RE::INISettingCollection::GetSingleton()->WriteSetting(s);
		}
		return false;  // game settings live in plugins, not INI files
	}

	// ---- route table -------------------------------------------------------

	std::vector<Route> BuildRoutes()
	{
		std::vector<Route> r;
		auto add = [&](std::string m, std::string_view path, bool needsWorld, Handler h) {
			r.push_back({ std::move(m), Split(path), needsWorld, std::move(h) });
		};

		// -- meta ----------------------------------------------------------

		// -- messages --------------------------------------------------------
		add("POST", "/api/v1/notify", true, [](Ctx& c) -> json {
			const auto& t = c.require("text");
			if (!t.is_string()) {
				throw ApiError(400, "'text' must be a string");
			}
			auto text = t.get<std::string>();
			if (text.empty()) {
				throw ApiError(400, "'text' is empty");
			}
			if (text.size() > kMaxNotifyLength) {
				throw ApiError(400, std::format("'text' is {} characters; at most {} fit on screen", text.size(), kMaxNotifyLength));
			}
			const auto sound = c.get<std::string>("sound", "");
			if (c.get<bool>("box", false)) {
				// A message box pauses the game until the player closes it.
				RE::DebugMessageBox(text.c_str());
				if (!sound.empty()) {
					RE::PlaySound(sound.c_str());
				}
				return { { "shown", "box" }, { "text", text } };
			}
			// Don't drop a message just because another one is still on screen.
			RE::SendHUDMessage::ShowHUDMessage(text.c_str(), sound.empty() ? nullptr : sound.c_str(), false);
			return { { "shown", "notification" }, { "text", text } };
		});

		// -- map marker (experimental) -------------------------------------
		// The player's custom map marker is a reference the game moves when the
		// player places it on the map. Moving it puts a waypoint on the map and
		// compass. It only exists once the player has placed a marker at least
		// once in this save, so PUT refuses until then.
		add("GET", "/api/v1/map/marker", true, [](Ctx&) -> json {
			auto ref = RE::PlayerCharacter::GetSingleton()->GetInfoRuntimeData().playerMapMarker.get();
			if (!ref) {
				return { { "placed", false } };
			}
			const auto pos = ref->GetPosition();
			return { { "placed", !ref->IsDisabled() }, { "position", { pos.x, pos.y, pos.z } }, { "worldspace", forms::Describe(ref->GetWorldspace()) } };
		});

		add("PUT", "/api/v1/map/marker", true, [](Ctx& c) -> json {
			const auto& pos = c.require("position");
			if (!pos.is_array() || pos.size() != 3 || !pos[0].is_number() || !pos[1].is_number() || !pos[2].is_number()) {
				throw ApiError(400, "'position' must be [x, y, z]");
			}
			auto ref = RE::PlayerCharacter::GetSingleton()->GetInfoRuntimeData().playerMapMarker.get();
			if (!ref) {
				throw ApiError(409, "this save has no custom map marker yet: place one on the map once (anywhere), then it can be moved",
					"no_marker", json::array());
			}
			ref->SetPosition(RE::NiPoint3{ pos[0].get<float>(), pos[1].get<float>(), pos[2].get<float>() });
			if (ref->IsDisabled()) {
				ref->Enable(false);
			}
			const auto now = ref->GetPosition();
			return { { "placed", true }, { "position", { now.x, now.y, now.z } } };
		});

		// -- forms ---------------------------------------------------------
		add("GET", "/api/v1/forms/{id}", false, [](Ctx& c) -> json {
			const auto& id = c.require("id");
			auto        form = forms::Resolve(id);
			if (!form) {
				ThrowFormNotFound(id, suggest::Want::Any);
			}
			return forms::Describe(form);
		});

		add("GET", "/api/v1/forms", false, [](Ctx& c) -> json {
			const auto needle = Lower(c.get<std::string>("name", ""));
			const auto typeStr = c.get<std::string>("type", "");
			const auto limit = std::clamp(c.get<int>("limit", 50), 1, 1000);
			if (needle.empty() && typeStr.empty()) {
				throw ApiError(400, "give at least one of 'name' or 'type' (e.g. ?type=WEAP&name=iron)");
			}
			std::optional<RE::FormType> type;
			if (!typeStr.empty()) {
				type = RE::StringToFormType(typeStr);
				if (*type == RE::FormType::None) {
					throw ApiError(400, std::format("unknown form type '{}' (use a record signature such as WEAP, ARMO, NPC_, PERK, SPEL, MISC, ALCH, BOOK)", typeStr),
						"unknown_form_type", suggest::FormTypes(typeStr));
				}
			}

			// Runs on the game thread, which is frozen meanwhile: stop after a
			// budget and say the results are partial (narrow it with ?type=).
			json       out = json::array();
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
			std::size_t checked = 0;
			bool        partial = false;
			auto        collect = [&](RE::TESForm* f) {
				if (!f || partial || static_cast<int>(out.size()) >= limit) {
					return;
				}
				if (++checked % 1024 == 0 && std::chrono::steady_clock::now() > deadline) {
					partial = true;
					return;
				}
				if (!needle.empty()) {
					const char* name = f->GetName();
					const char* edid = f->GetFormEditorID();
					const bool  hit = (name && Lower(name).find(needle) != std::string::npos) ||
					                 (edid && Lower(edid).find(needle) != std::string::npos);
					if (!hit) {
						return;
					}
				}
				out.push_back(forms::Describe(f));
			};

			if (type) {
				for (auto f : RE::TESDataHandler::GetSingleton()->GetFormArray(*type)) {
					collect(f);
				}
			} else {
				const auto& [map, lock] = RE::TESForm::GetAllForms();
				RE::BSReadLockGuard guard{ lock.get() };
				if (map) {
					for (auto& [id, f] : *map) {
						collect(f);
						if (partial || static_cast<int>(out.size()) >= limit) {
							break;
						}
					}
				}
			}
			json result = { { "results", out }, { "count", out.size() } };
			if (partial) {
				result["partial"] = true;
				spdlog::warn("forms: search for '{}' stopped after 500 ms ({} forms checked)", needle, checked);
			}
			if (out.empty() && !needle.empty() && !partial) {
				// No substring hit: offer fuzzy matches (typos, word order, "IronSword"),
				// of the requested type only. Time-limited in suggest.
				const auto name = c.get<std::string>("name", "");
				const auto n = static_cast<std::size_t>(std::min(limit, 20));
				result["suggestions"] = type ? suggest::FormsOfType(name, *type, n) : suggest::Forms(json(name), suggest::Want::Any, n);
			}
			return result;
		});

		// -- player / actors --------------------------------------------------
		add("GET", "/api/v1/player", true, [](Ctx&) -> json {
			auto player = RE::PlayerCharacter::GetSingleton();
			auto j = forms::DescribeRef(player);
			if (auto loc = player->GetCurrentLocation()) {
				j["location"] = forms::Describe(loc);
			}
			return j;
		});

		add("GET", "/api/v1/actors", true, [](Ctx& c) -> json {
			const float radius = c.get<float>("radius", 4096.0f);
			auto        player = RE::PlayerCharacter::GetSingleton();
			const auto  origin = player->GetPosition();
			json        out = json::array();
			RE::ProcessLists::GetSingleton()->ForEachHighActor([&](RE::Actor* a) {
				if (a && a->GetPosition().GetDistance(origin) <= radius) {
					out.push_back(forms::DescribeRef(a));
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return { { "actors", out }, { "radius", radius } };
		});

		add("GET", "/api/v1/actors/{ref}", true, [](Ctx& c) -> json {
			return forms::DescribeRef(RequireRef(c));
		});

		add("DELETE", "/api/v1/actors/{ref}", true, [](Ctx& c) -> json {
			auto ref = RequireRef(c);
			if (ref->IsPlayerRef()) {
				throw ApiError(400, "refusing to delete the player");
			}
			// Crash guard: deleting an actor mid death animation / ragdoll / kill
			// move crashes the game (seen: a Draugr deleted ~1.5 s after dying).
			if (auto actor = ref->As<RE::Actor>()) {
				const auto state = actor->AsActorState();
				const bool dying = state && state->GetLifeState() == RE::ACTOR_LIFE_STATE::kDying;
				const auto since = game::SecondsSinceDeath(actor->GetFormID());
				if (dying || actor->IsInKillMove() || (since && *since < kSettleAfterDeath)) {
					const char*      n = actor->GetDisplayFullName();
					const std::string name = n && *n ? n : forms::FormIDString(actor->GetFormID());
					spdlog::warn("guard: refused to delete {}: still dying", name);
					throw ApiError(409,
						std::format("refusing to delete {} while it is still dying (that crashes the game); try again in {:.0f} s",
							name, std::max(1.0f, kSettleAfterDeath - (since ? *since : 0.0f))),
						"actor_dying", json::array());
				}
			}
			ref->Disable();
			ref->SetDelete(true);
			return { { "deleted", forms::FormIDString(ref->GetFormID()) } };
		});

		add("POST", "/api/v1/actors/{ref}/kill", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			actor->KillImmediate();
			return forms::DescribeRef(actor);
		});

		add("POST", "/api/v1/actors/{ref}/resurrect", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			actor->Resurrect(c.get<bool>("resetInventory", false), true);
			return forms::DescribeRef(actor);
		});

		add("POST", "/api/v1/actors/{ref}/combat", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			auto target = c.find("target") ? RequireActor(c, "target") : RE::PlayerCharacter::GetSingleton();
			const bool started = actor->StartCombat(target);
			return { { "started", started }, { "actor", forms::FormIDString(actor->GetFormID()) }, { "target", forms::FormIDString(target->GetFormID()) } };
		});

		add("POST", "/api/v1/actors/{ref}/moveto", true, [](Ctx& c) -> json {
			auto ref = RequireRef(c);
			if (auto pos = c.find("position")) {
				if (!pos->is_array() || pos->size() != 3) {
					throw ApiError(400, "'position' must be [x, y, z]");
				}
				const RE::NiPoint3 to{ (*pos)[0].get<float>(), (*pos)[1].get<float>(), (*pos)[2].get<float>() };
				if (auto actor = ref->As<RE::Actor>()) {
					// Actors (the player included) need their character controller
					// moved too, or they snap straight back to where they were.
					actor->SetPosition(to, true);
				} else {
					ref->SetPosition(to);
				}
			} else {
				ref->MoveTo(RequireRef(c, "target"));
			}
			return forms::DescribeRef(ref);
		});

		// -- actor values ----------------------------------------------------
		add("GET", "/api/v1/actors/{ref}/av/{name}", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			auto av = RequireActorValue(c);
			auto avo = actor->AsActorValueOwner();
			return {
				{ "name", RE::ActorValueList::GetActorValueName(av) },
				{ "current", avo->GetActorValue(av) },
				{ "base", avo->GetBaseActorValue(av) },
				{ "permanent", avo->GetPermanentActorValue(av) },
			};
		});

		add("POST", "/api/v1/actors/{ref}/av", true, [](Ctx& c) -> json {
			auto       actor = RequireActor(c);
			auto       av = RequireActorValue(c);
			const auto value = c.require("value").get<float>();
			const auto op = c.get<std::string>("op", "set");
			auto       avo = actor->AsActorValueOwner();
			if (op == "set") {
				avo->SetActorValue(av, value);
			} else if (op == "setBase") {
				avo->SetBaseActorValue(av, value);
			} else if (op == "mod") {
				avo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kPermanent, av, value);
			} else if (op == "restore") {
				avo->RestoreActorValue(av, std::abs(value));
			} else if (op == "damage") {
				avo->DamageActorValue(av, std::abs(value));
			} else {
				throw ApiError(400, "op must be one of: set, setBase, mod, restore, damage");
			}
			return { { "name", RE::ActorValueList::GetActorValueName(av) }, { "current", avo->GetActorValue(av) }, { "base", avo->GetBaseActorValue(av) } };
		});

		// -- perks -----------------------------------------------------------
		add("GET", "/api/v1/actors/{ref}/perks", true, [](Ctx& c) -> json {
			auto       actor = RequireActor(c);
			const bool all = c.get<bool>("all", false);
			const auto skill = Lower(c.get<std::string>("skill", ""));
			json       out = json::array();
			if (all) {
				// Every skill-tree perk, in tree order, plus perks the actor has outside the trees.
				for (auto& [perk, place] : PerkTrees()) {
					if (skill.empty() || Lower(place.skill) == skill) {
						out.push_back(DescribePerk(perk, actor, true));
					}
				}
			}
			if (!all || skill.empty()) {
				for (auto perk : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::BGSPerk>()) {
					if (perk && actor->HasPerk(perk) && (!all || !FindPerkPlace(perk))) {
						if (skill.empty() || (FindPerkPlace(perk) && Lower(FindPerkPlace(perk)->skill) == skill)) {
							out.push_back(DescribePerk(perk, actor, all));
						}
					}
				}
			}
			return { { "perks", out } };
		});

		add("POST", "/api/v1/actors/{ref}/perks", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			auto perk = RequireForm<RE::BGSPerk>(c, "perk", "a perk (PERK)", suggest::Want::Perk);
			actor->AddPerk(perk, c.get<std::uint32_t>("rank", 0));
			return { { "perk", DescribePerk(perk, actor, false) }, { "hasPerk", actor->HasPerk(perk) } };
		});

		add("DELETE", "/api/v1/actors/{ref}/perks/{perk}", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			auto perk = RequireForm<RE::BGSPerk>(c, "perk", "a perk (PERK)", suggest::Want::Perk);
			actor->RemovePerk(perk);
			return { { "perk", forms::Describe(perk) }, { "hasPerk", actor->HasPerk(perk) } };
		});

		// -- spells ----------------------------------------------------------
		add("POST", "/api/v1/actors/{ref}/spells", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			auto spell = RequireForm<RE::SpellItem>(c, "spell", "a spell (SPEL)", suggest::Want::Spell);
			actor->AddSpell(spell);
			return { { "spell", forms::Describe(spell) }, { "hasSpell", actor->HasSpell(spell) } };
		});

		add("DELETE", "/api/v1/actors/{ref}/spells/{spell}", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			auto spell = RequireForm<RE::SpellItem>(c, "spell", "a spell (SPEL)", suggest::Want::Spell);
			actor->RemoveSpell(spell);
			return { { "spell", forms::Describe(spell) }, { "hasSpell", actor->HasSpell(spell) } };
		});

		// -- inventory -------------------------------------------------------
		add("GET", "/api/v1/actors/{ref}/inventory", true, [](Ctx& c) -> json {
			auto ref = RequireRef(c);
			json out = json::array();
			for (auto& [obj, data] : ref->GetInventory()) {
				auto& [count, entry] = data;
				if (count <= 0) {
					continue;
				}
				auto item = forms::Describe(obj);
				item["count"] = count;
				item["worn"] = entry && entry->IsWorn();
				if (entry && entry->extraLists) {
					json instances = json::array();
					for (auto xList : *entry->extraLists) {
						if (auto inst = DescribeInstance(xList); !inst.empty()) {
							instances.push_back(std::move(inst));
						}
					}
					if (!instances.empty()) {
						item["instances"] = std::move(instances);  // copies with a custom name, temper, enchantment or poison
					}
				}
				out.push_back(std::move(item));
			}
			return { { "items", out } };
		});

		add("POST", "/api/v1/actors/{ref}/inventory", true, [](Ctx& c) -> json {
			auto       ref = RequireRef(c);
			auto       item = RequireForm<RE::TESBoundObject>(c, "item", "an item", suggest::Want::Item);
			RequireCatalogItem(item);
			const auto count = c.get<int>("count", 1);
			if (count <= 0 || count > 100000) {
				throw ApiError(400, "count must be from 1 to 100000");
			}
			const auto props = PropertiesOf(c);
			const bool leveled = IsLeveledItem(item);
			if (!leveled && props.empty()) {
				ref->AddObjectToContainer(item, nullptr, count, nullptr);
				return { { "item", forms::Describe(item) }, { "added", count } };
			}
			if (!leveled) {
				RequireFits(props, item);
			}
			if (count > 100) {
				throw ApiError(400, "count must be at most 100 with properties or a leveled list");
			}

			// Each copy gets its own extra data, so each is one inventory stack entry.
			json added = json::array();
			for (auto obj : items::Expand(item, count)) {
				json entry = { { "item", forms::Describe(obj) } };
				if (props.empty()) {
					ref->AddObjectToContainer(obj, nullptr, 1, nullptr);
				} else {
					entry["properties"] = items::Give(ref, obj, props).applied;
				}
				added.push_back(std::move(entry));
			}
			json out = { { "item", forms::Describe(item) }, { "added", added.size() }, { "items", added } };
			if (leveled && added.empty()) {
				out["note"] = "the leveled list rolled nothing this time (it has a chance of none); try again";
			}
			return out;
		});

		add("DELETE", "/api/v1/actors/{ref}/inventory/{item}", true, [](Ctx& c) -> json {
			auto ref = RequireRef(c);
			auto item = RequireForm<RE::TESBoundObject>(c, "item", "an item", suggest::Want::Item);
			auto inv = ref->GetInventory([item](RE::TESBoundObject& o) { return &o == item; });
			const int have = inv.empty() ? 0 : inv.begin()->second.first;
			const int count = std::min(c.get<int>("count", have), have);
			if (count > 0) {
				ref->RemoveItem(item, count, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
			}
			return { { "item", forms::Describe(item) }, { "removed", count } };
		});

		add("GET", "/api/v1/enchanting", false, [](Ctx&) -> json {
			return items::EnchantingOptions();
		});

		add("GET", "/api/v1/catalog", false, [](Ctx& c) -> json {
			const auto& all = catalog::Items();
			const auto  category = Lower(c.get<std::string>("category", ""));
			const auto  needle = Lower(c.get<std::string>("name", ""));
			if (category.empty() && needle.empty()) {
				return all;
			}
			json items = json::array();
			for (const auto& e : all["items"]) {
				if ((category.empty() || Lower(e["category"].get<std::string>()) == category) &&
					(needle.empty() || Lower(e["name"].get<std::string>()).find(needle) != std::string::npos)) {
					items.push_back(e);
				}
			}
			return { { "items", items }, { "count", items.size() } };
		});

		// -- equipment -------------------------------------------------------
		add("POST", "/api/v1/actors/{ref}/equip", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			const auto& itemId = c.require("item");
			auto        form = forms::Resolve(itemId);
			if (!form) {
				ThrowFormNotFound(itemId, suggest::Want::Equipable);
			}

			const RE::BGSEquipSlot* slot = nullptr;
			const auto              hand = c.get<std::string>("hand", "");
			if (!hand.empty()) {
				auto dom = RE::BGSDefaultObjectManager::GetSingleton();
				slot = dom->GetObject<RE::BGSEquipSlot>(hand == "left" ? RE::DEFAULT_OBJECTS::kLeftHandEquip : RE::DEFAULT_OBJECTS::kRightHandEquip);
			}

			auto mgr = RE::ActorEquipManager::GetSingleton();
			if (auto spell = form->As<RE::SpellItem>()) {
				mgr->EquipSpell(actor, spell, slot);
				return { { "equipped", forms::Describe(spell) } };
			}
			auto item = form->As<RE::TESBoundObject>();
			json rolledFrom;
			if (IsLeveledItem(item)) {
				auto rolled = items::Expand(item, 1);
				if (rolled.empty()) {
					throw ApiError(409, "the leveled list rolled nothing this time (it has a chance of none); try again");
				}
				rolledFrom = forms::Describe(item);
				item = rolled.front();
			}
			if (!item) {
				const char* name = form->GetName();
				throw ApiError(400, std::format("form {} is a {} and cannot be equipped", forms::FormIDString(form->GetFormID()), RE::FormTypeToString(form->GetFormType())),
					"wrong_form_type", name && *name ? suggest::Forms(name, suggest::Want::Equipable) : json::array());
			}
			RequireCatalogItem(item);
			const auto props = PropertiesOf(c);
			if (!props.empty()) {
				// Always a new copy carrying the properties, equipped directly.
				if (rolledFrom.is_null()) {
					RequireFits(props, item);
				}
				auto given = items::Give(actor, item, props);
				mgr->EquipObject(actor, item, given.list, 1, slot, false, c.get<bool>("force", false), true, true);
				json out = { { "equipped", forms::Describe(item) }, { "properties", given.applied } };
				if (!rolledFrom.is_null()) {
					out["rolledFrom"] = rolledFrom;
				}
				return out;
			}

			auto inv = actor->GetInventory([item](RE::TESBoundObject& o) { return &o == item; });
			if (inv.empty() || inv.begin()->second.first <= 0) {
				if (!c.get<bool>("addIfMissing", true) && rolledFrom.is_null()) {
					throw ApiError(409, "actor does not have that item (pass addIfMissing=true)");
				}
				actor->AddObjectToContainer(item, nullptr, 1, nullptr);
			}
			mgr->EquipObject(actor, item, nullptr, 1, slot, false, c.get<bool>("force", false), true, true);
			json out = { { "equipped", forms::Describe(item) } };
			if (!rolledFrom.is_null()) {
				out["rolledFrom"] = rolledFrom;
			}
			return out;
		});

		add("POST", "/api/v1/actors/{ref}/unequip", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			// Spells aren't inventory items: take them out of the hands instead.
			if (auto form = forms::Resolve(c.require("item")); form && form->Is(RE::FormType::Spell)) {
				auto spell = form->As<RE::SpellItem>();
				actor->InterruptCast(false);
				actor->DeselectSpell(spell);
				return { { "unequipped", forms::Describe(spell) }, { "ok", true } };
			}
			auto item = RequireForm<RE::TESBoundObject>(c, "item", "an item", suggest::Want::Equipable);
			const bool ok = RE::ActorEquipManager::GetSingleton()->UnequipObject(actor, item, nullptr, 1, nullptr, false, false, true, true);
			return { { "unequipped", forms::Describe(item) }, { "ok", ok } };
		});

		add("POST", "/api/v1/actors/{ref}/unequip-all", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			auto mgr = RE::ActorEquipManager::GetSingleton();
			json out = json::array();
			for (auto& [obj, data] : actor->GetInventory()) {
				auto& entry = data.second;
				if (entry && entry->IsWorn()) {
					mgr->UnequipObject(actor, obj, nullptr, 1, nullptr, false, false, false, true);
					out.push_back(forms::Describe(obj));
				}
			}
			return { { "unequipped", out } };
		});

		// -- world -----------------------------------------------------------
		add("POST", "/api/v1/spawn", true, [](Ctx& c) -> json {
			auto       base = RequireForm<RE::TESBoundObject>(c, "form", "something placeable (NPC_, LVLN, WEAP, ...)", suggest::Want::Spawnable);
			auto       anchor = c.find("at") ? RequireRef(c, "at") : RE::PlayerCharacter::GetSingleton();
			const int  count = std::clamp(c.get<int>("count", 1), 1, 50);
			const auto distance = c.get<float>("distance", 200.0f);
			const bool persist = c.get<bool>("persist", false);
			const bool combat = c.get<bool>("combat", false);

			RequireCatalogItem(base);
			const auto props = PropertiesOf(c);
			const bool leveled = IsLeveledItem(base);
			if (!props.empty() && !leveled) {
				if (base->Is(RE::FormType::NPC) || base->Is(RE::FormType::LeveledNPC)) {
					throw ApiError(400, "properties apply to items, not to NPCs");
				}
				RequireFits(props, base);
			}

			// Leveled item lists are rolled here so the dropped items are real items.
			const auto toPlace = leveled ? items::Expand(base, count) : std::vector<RE::TESBoundObject*>(static_cast<std::size_t>(count), base);
			json out = json::array();
			for (int i = 0; i < static_cast<int>(toPlace.size()); ++i) {
				RE::NiPointer<RE::TESObjectREFR> ref;
				json                             applied;
				if (props.empty()) {
					ref = anchor->PlaceObjectAtMe(toPlace[i], persist);
				} else {
					// Made in the player's inventory the normal way, then dropped,
					// so the dropped item carries the game's own extra data.
					auto player = RE::PlayerCharacter::GetSingleton();
					auto given = items::Give(player, toPlace[i], props);
					applied = std::move(given.applied);
					const auto at = game::PointInFront(anchor, std::max(distance, 50.0f));
					ref = player->RemoveItem(toPlace[i], 1, RE::ITEM_REMOVE_REASON::kDropping, given.list, nullptr, &at).get();
				}
				if (!ref) {
					continue;
				}
				if (distance > 0.0f) {
					// Fan multiple spawns out so they don't stack inside each other.
					auto pos = game::PointInFront(anchor, distance);
					pos.x += (i % 5) * 80.0f - 160.0f * (count > 1);
					pos.y += (i / 5) * 80.0f;
					ref->SetPosition(pos);
				}
				if (auto actor = ref->As<RE::Actor>(); actor && combat) {
					actor->StartCombat(RE::PlayerCharacter::GetSingleton());
				}
				auto desc = forms::DescribeRef(ref.get());
				if (!applied.is_null()) {
					desc["properties"] = std::move(applied);
				}
				out.push_back(std::move(desc));
			}
			json result = { { "spawned", out } };
			if (leveled) {
				result["rolledFrom"] = forms::Describe(base);
				if (toPlace.empty()) {
					result["note"] = "the leveled list rolled nothing this time (it has a chance of none); try again";
				}
			}
			return result;
		});

		add("GET", "/api/v1/world/time", true, [](Ctx&) -> json {
			auto cal = RE::Calendar::GetSingleton();
			return { { "hour", cal->GetHour() }, { "daysPassed", cal->GetDaysPassed() } };
		});

		add("PUT", "/api/v1/world/time", true, [](Ctx& c) -> json {
			const float hour = c.require("hour").get<float>();
			if (hour < 0.0f || hour >= 24.0f) {
				throw ApiError(400, "hour must be in [0, 24)");
			}
			auto cal = RE::Calendar::GetSingleton();
			cal->gameHour->value = hour;
			return { { "hour", cal->GetHour() } };
		});

		add("GET", "/api/v1/world/weather", true, [](Ctx&) -> json {
			auto sky = RE::Sky::GetSingleton();
			return { { "current", forms::Describe(sky ? sky->currentWeather : nullptr) } };
		});

		add("PUT", "/api/v1/world/weather", true, [](Ctx& c) -> json {
			auto weather = RequireForm<RE::TESWeather>(c, "weather", "a weather (WTHR)", suggest::Want::Weather);
			auto sky = RE::Sky::GetSingleton();
			if (c.get<bool>("immediate", true)) {
				sky->ForceWeather(weather, true);
			} else {
				sky->SetWeather(weather, true, true);
			}
			return { { "current", forms::Describe(weather) } };
		});

		// -- console ---------------------------------------------------------
		add("POST", "/api/v1/console", false, [](Ctx& c) -> json {
			if (!server::GetConfig().allowConsole) {
				throw ApiError(403, "console access is disabled in SkyrimAPI.json (allowConsole)");
			}
			const auto         command = c.require("command").get<std::string>();
			RE::TESObjectREFR* target = c.find("target") ? RequireRef(c, "target") : nullptr;
			spdlog::info("console: {}", command);
			return { { "command", command }, { "output", game::ExecuteConsole(command, target) } };
		});

		// -- settings --------------------------------------------------------
		add("GET", "/api/v1/settings", false, [](Ctx& c) -> json {
			const auto needle = Lower(c.get<std::string>("name", ""));
			const auto which = c.get<std::string>("collection", "");
			json       out = json::array();
			auto       consider = [&](RE::Setting* s, std::string_view col) {
                if (s && s->GetName() && (needle.empty() || Lower(s->GetName()).find(needle) != std::string::npos)) {
                    out.push_back(DescribeSetting(s, col));
                }
			};
			if (which.empty() || which == "prefs") {
				for (auto s : RE::INIPrefSettingCollection::GetSingleton()->settings) {
					consider(s, "prefs");
				}
			}
			if (which.empty() || which == "ini") {
				for (auto s : RE::INISettingCollection::GetSingleton()->settings) {
					consider(s, "ini");
				}
			}
			if (which.empty() || which == "game") {
				for (auto& item : RE::GameSettingCollection::GetSingleton()->settings) {
					consider(item.second, "game");
				}
			}
			return { { "settings", out }, { "count", out.size() } };
		});

		add("GET", "/api/v1/settings/{name}", false, [](Ctx& c) -> json {
			const auto name = c.require("name").get<std::string>();
			auto [s, col] = FindSetting(name);
			if (!s) {
				throw ApiError(404, std::format("no setting named '{}' (INI settings use 'name:Section', e.g. fDefaultWorldFOV:Display)", name),
					"unknown_setting", suggest::Settings(name));
			}
			return DescribeSetting(s, col);
		});

		add("PUT", "/api/v1/settings/{name}", false, [](Ctx& c) -> json {
			const auto name = c.require("name").get<std::string>();
			auto [s, col] = FindSetting(name);
			if (!s) {
				throw ApiError(404, std::format("no setting named '{}' (INI settings use 'name:Section', e.g. fDefaultWorldFOV:Display)", name),
					"unknown_setting", suggest::Settings(name));
			}
			AssignSetting(s, c.require("value"));
			json j = DescribeSetting(s, col);
			if (c.get<bool>("persist", false)) {
				j["persisted"] = PersistSetting(s, col);
			}
			j["note"] = "many renderer/display settings are only read at startup; persist and restart to apply them";
			return j;
		});

		// -- camera ----------------------------------------------------------
		add("GET", "/api/v1/camera/fov", true, [](Ctx&) -> json {
			auto& cam = RE::PlayerCamera::GetSingleton()->GetRuntimeData2();
			return { { "world", cam.worldFOV }, { "firstPerson", cam.firstPersonFOV } };
		});

		add("PUT", "/api/v1/camera/fov", true, [](Ctx& c) -> json {
			auto&       cam = RE::PlayerCamera::GetSingleton()->GetRuntimeData2();
			const float world = c.get<float>("world", cam.worldFOV);
			const float first = c.get<float>("firstPerson", cam.firstPersonFOV);
			if (world < 10.0f || world > 170.0f || first < 10.0f || first > 170.0f) {
				throw ApiError(400, "FOV must be between 10 and 170");
			}
			// The console 'fov' command updates the camera and the renderer together.
			game::ExecuteConsole(std::format("fov {} {}", world, first));
			json j{ { "world", cam.worldFOV }, { "firstPerson", cam.firstPersonFOV } };
			if (c.get<bool>("persist", false)) {
				for (auto [key, val] : { std::pair{ "fDefaultWorldFOV:Display", world }, std::pair{ "fDefault1stPersonFOV:Display", first } }) {
					auto [s, col] = FindSetting(key);
					if (s) {
						s->data.f = val;
						PersistSetting(s, col);
					}
				}
				j["persisted"] = true;
			}
			return j;
		});

		add("POST", "/api/v1/camera/view", true, [](Ctx& c) -> json {
			const auto mode = c.require("mode").get<std::string>();
			auto       cam = RE::PlayerCamera::GetSingleton();
			if (mode == "first") {
				cam->ForceFirstPerson();
			} else if (mode == "third") {
				cam->ForceThirdPerson();
			} else {
				throw ApiError(400, "mode must be 'first' or 'third'");
			}
			return { { "mode", mode } };
		});

		return r;
	}

	const std::vector<Route>& Routes()
	{
		static const auto routes = BuildRoutes();
		return routes;
	}

	constexpr std::string_view kNotUpdating =
		"The game isn't updating, usually because it is in the background (alt-tabbed). Switch back to it, or set "
		"bAlwaysActive=1 under [General] in Skyrim.ini so it keeps running unfocused.";

	Response RunOnGameThread(std::function<Response()> a_fn, std::string a_what)
	{
		auto promise = std::make_shared<std::promise<Response>>();
		auto future = promise->get_future();
		// A task the caller stopped waiting for is dropped rather than run late:
		// the caller was told it failed and may well retry, so running it too would
		// apply it twice (e.g. gold given twice). The game thread starting it and
		// the caller giving up race on `state`; exactly one of them wins.
		enum : int { kWaiting, kStarted, kDropped };
		auto state = std::make_shared<std::atomic_int>(kWaiting);
		SKSE::GetTaskInterface()->AddTask([promise, state, what = std::move(a_what), fn = std::move(a_fn)]() {
			int expected = kWaiting;
			if (!state->compare_exchange_strong(expected, kStarted)) {
				spdlog::warn("dropped: {} (timed out before the game could run it)", what);
				return;
			}
			try {
				promise->set_value(fn());
			} catch (const ApiError& e) {
				json body = { { "error", e.what() } };
				body.update(e.extra);
				promise->set_value({ e.status, std::move(body) });
			} catch (const std::exception& e) {
				promise->set_value({ 500, { { "error", e.what() } } });
			}
		});

		const auto timeout = std::chrono::milliseconds(server::GetConfig().taskTimeoutMs);
		if (future.wait_for(timeout) != std::future_status::ready) {
			int expected = kWaiting;
			if (state->compare_exchange_strong(expected, kDropped)) {
				const auto since = game::MsSinceLastUpdate();
				if (since > 2500) {
					return { 504, { { "error", std::format("{} The request was not run.", kNotUpdating) }, { "code", "game_not_updating" } } };
				}
				return { 504, { { "error", "game did not process the request in time (loading?); it was not run" }, { "code", "not_run" } } };
			}
			// It started just now: it will finish, so wait for its answer.
			if (future.wait_for(timeout) != std::future_status::ready) {
				return { 504, { { "error", "the game started the request but it has not finished" }, { "code", "still_running" } } };
			}
		}
		return future.get();
	}
}

namespace api
{
	// Answered on the network thread, so it works even while the game is frozen.
	Response Status()
	{
		const auto since = game::MsSinceLastUpdate();
		const bool updating = since >= 0 && since < 2500;
		json       body = {
            { "api", "SkyrimAPI" },
            { "pluginVersion", "0.1.0" },
            { "gameVersion", REL::Module::get().version().string() },
            { "dataLoaded", game::g_dataLoaded.load() },
            { "inWorld", game::g_inWorld.load() },
            { "paused", game::LastSeenPaused() },
            { "updating", updating || since < 0 },
            { "msSinceLastUpdate", since },
		};
		if (since >= 2500) {
			body["note"] = kNotUpdating;
		}
		return { 200, std::move(body) };
	}

	Response Dispatch(const std::string& a_method, const std::string& a_path, const json& a_query, const json& a_body)
	{
		if (a_method == "GET" && (a_path == "/api/v1/status" || a_path == "/api/v1/status/")) {
			return Status();
		}
		if (a_method != "GET") {
			auto body = a_body.dump();
			if (body.size() > 500) {
				body = body.substr(0, 500) + "...";
			}
			spdlog::info("request: {} {} {}", a_method, a_path, body);
		}
		const auto parts = Split(a_path);
		bool       pathMatched = false;

		for (const auto& route : Routes()) {
			if (route.segments.size() != parts.size()) {
				continue;
			}
			Ctx  ctx;
			bool match = true;
			for (std::size_t i = 0; i < parts.size(); ++i) {
				const auto& seg = route.segments[i];
				if (seg.size() > 2 && seg.front() == '{' && seg.back() == '}') {
					ctx.params[seg.substr(1, seg.size() - 2)] = parts[i];
				} else if (seg != parts[i]) {
					match = false;
					break;
				}
			}
			if (!match) {
				continue;
			}
			pathMatched = true;
			if (route.method != a_method) {
				continue;
			}

			if (!game::g_dataLoaded) {
				return { 503, { { "error", "game data is still loading" } } };
			}
			if (route.needsWorld && !game::g_inWorld) {
				return { 409, { { "error", "no game loaded; load a save or start a new game first" } } };
			}

			ctx.query = a_query;
			ctx.body = a_body.is_object() ? a_body : json::object();
			const auto& handler = route.handler;
			// Crash log: changes are logged (and flushed) on the game thread right
			// before they run. A "run:" line with no "done:" after it at the end of
			// SkyrimAPI.log names the request that crashed the game.
			const bool logIt = a_method != "GET";
			const auto what = std::format("{} {}", a_method, a_path);
			const auto sent = std::chrono::steady_clock::now();
			return RunOnGameThread([ctx = std::move(ctx), &handler, logIt, what, sent]() mutable {
				const auto start = std::chrono::steady_clock::now();
				const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(start - sent).count();
				if (logIt) {
					spdlog::info("run: {}{}", what, waited > 1000 ? std::format(" (queued {} ms)", waited) : "");
				}
				Response r{ 200, json{} };
				try {
					r.body = handler(ctx);
				} catch (const ApiError& e) {
					if (logIt) {
						spdlog::info("done: {} -> {} {}", what, e.status, e.what());
					}
					throw;
				}
				if (logIt) {
					const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
					spdlog::info("done: {} -> 200 in {} ms", what, took);
				}
				return r;
			}, what);
		}

		if (pathMatched) {
			return { 405, { { "error", "method not allowed" } } };
		}
		return { 404, { { "error", "no such endpoint" }, { "path", a_path } } };
	}
}
