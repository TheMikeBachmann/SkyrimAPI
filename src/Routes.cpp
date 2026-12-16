// REST routes. Dispatch() runs on a network thread; every handler body runs on
// the game's main thread via SKSE's task interface.
#include "Api.h"
#include "Forms.h"
#include "Game.h"
#include "Suggest.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <vector>

namespace
{
	using api::Response;

	struct ApiError : std::runtime_error
	{
		ApiError(int a_status, const std::string& a_msg) :
			std::runtime_error(a_msg), status(a_status) {}

		// Machine-readable error code plus "did you mean" candidates, merged
		// into the error body as {"code": ..., "suggestions": [...]}.
		ApiError(int a_status, const std::string& a_msg, std::string a_code, json a_suggestions) :
			std::runtime_error(a_msg), status(a_status)
		{
			extra["code"] = std::move(a_code);
			extra["suggestions"] = a_suggestions.is_array() ? std::move(a_suggestions) : json::array();
		}

		int  status;
		json extra = json::object();
	};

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

	[[noreturn]] void ThrowFormNotFound(const json& a_id, suggest::Want a_want)
	{
		throw ApiError(404, std::format("no form matches {}", a_id.dump()), "form_not_found", suggest::Forms(a_id, a_want));
	}

	template <class T>
	T* RequireForm(const Ctx& c, const char* a_key, std::string_view a_what, suggest::Want a_want)
	{
		const auto& id = c.require(a_key);
		auto        form = forms::Resolve(id);
		if (!form) {
			ThrowFormNotFound(id, a_want);
		}
		auto typed = form->As<T>();
		if (!typed) {
			// Right name, wrong record type: suggest same-named forms that fit.
			json        suggestions = json::array();
			const char* name = form->GetName();
			if (name && *name) {
				suggestions = suggest::Forms(name, a_want);
			}
			throw ApiError(400, std::format("form {} ({}) is a {}, not {}", forms::FormIDString(form->GetFormID()), name ? name : "",
									RE::FormTypeToString(form->GetFormType()), a_what),
				"wrong_form_type", std::move(suggestions));
		}
		return typed;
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
		add("GET", "/api/v1/status", false, [](Ctx&) -> json {
			auto ui = RE::UI::GetSingleton();
			return {
				{ "api", "SkyrimAPI" },
				{ "pluginVersion", "0.1.0" },
				{ "gameVersion", REL::Module::get().version().string() },
				{ "dataLoaded", game::g_dataLoaded.load() },
				{ "inWorld", game::g_inWorld.load() },
				{ "paused", ui ? ui->GameIsPaused() : false },
			};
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

			json out = json::array();
			auto collect = [&](RE::TESForm* f) {
				if (!f || static_cast<int>(out.size()) >= limit) {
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
						if (static_cast<int>(out.size()) >= limit) {
							break;
						}
					}
				}
			}
			json result = { { "results", out }, { "count", out.size() } };
			if (out.empty() && !needle.empty()) {
				// No substring hit: offer fuzzy matches (typos, word order, "IronSword").
				json fuzzy = json::array();
				for (auto& f : suggest::Forms(c.require("name"), suggest::Want::Any, static_cast<std::size_t>(limit))) {
					if (!type || f.value("type", "") == RE::FormTypeToString(*type)) {
						fuzzy.push_back(std::move(f));
					}
				}
				result["suggestions"] = std::move(fuzzy);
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
				ref->SetPosition((*pos)[0].get<float>(), (*pos)[1].get<float>(), (*pos)[2].get<float>());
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
			auto actor = RequireActor(c);
			json out = json::array();
			for (auto perk : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::BGSPerk>()) {
				if (perk && actor->HasPerk(perk)) {
					out.push_back(forms::Describe(perk));
				}
			}
			return { { "perks", out } };
		});

		add("POST", "/api/v1/actors/{ref}/perks", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			auto perk = RequireForm<RE::BGSPerk>(c, "perk", "a perk (PERK)", suggest::Want::Perk);
			actor->AddPerk(perk, c.get<std::uint32_t>("rank", 0));
			return { { "perk", forms::Describe(perk) }, { "hasPerk", actor->HasPerk(perk) } };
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
				out.push_back(std::move(item));
			}
			return { { "items", out } };
		});

		add("POST", "/api/v1/actors/{ref}/inventory", true, [](Ctx& c) -> json {
			auto       ref = RequireRef(c);
			auto       item = RequireForm<RE::TESBoundObject>(c, "item", "an item", suggest::Want::Item);
			const auto count = c.get<int>("count", 1);
			if (count <= 0) {
				throw ApiError(400, "count must be positive");
			}
			ref->AddObjectToContainer(item, nullptr, count, nullptr);
			return { { "item", forms::Describe(item) }, { "added", count } };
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
			if (!item) {
				const char* name = form->GetName();
				throw ApiError(400, std::format("form {} is a {} and cannot be equipped", forms::FormIDString(form->GetFormID()), RE::FormTypeToString(form->GetFormType())),
					"wrong_form_type", name && *name ? suggest::Forms(name, suggest::Want::Equipable) : json::array());
			}
			auto inv = actor->GetInventory([item](RE::TESBoundObject& o) { return &o == item; });
			if (inv.empty() || inv.begin()->second.first <= 0) {
				if (!c.get<bool>("addIfMissing", true)) {
					throw ApiError(409, "actor does not have that item (pass addIfMissing=true)");
				}
				actor->AddObjectToContainer(item, nullptr, 1, nullptr);
			}
			mgr->EquipObject(actor, item, nullptr, 1, slot, false, c.get<bool>("force", false), true, true);
			return { { "equipped", forms::Describe(item) } };
		});

		add("POST", "/api/v1/actors/{ref}/unequip", true, [](Ctx& c) -> json {
			auto actor = RequireActor(c);
			auto item = RequireForm<RE::TESBoundObject>(c, "item", "an item", suggest::Want::Item);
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

			json out = json::array();
			for (int i = 0; i < count; ++i) {
				auto ref = anchor->PlaceObjectAtMe(base, persist);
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
				out.push_back(forms::DescribeRef(ref.get()));
			}
			return { { "spawned", out } };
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

	Response RunOnGameThread(std::function<Response()> a_fn)
	{
		auto promise = std::make_shared<std::promise<Response>>();
		auto future = promise->get_future();
		SKSE::GetTaskInterface()->AddTask([promise, fn = std::move(a_fn)]() {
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
			// The task stays queued and will still run; the caller just stops waiting.
			return { 504, { { "error", "game did not process the request in time (loading screen?)" } } };
		}
		return future.get();
	}
}

namespace api
{
	Response Dispatch(const std::string& a_method, const std::string& a_path, const json& a_query, const json& a_body)
	{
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
			return RunOnGameThread([ctx = std::move(ctx), &handler]() mutable {
				return Response{ 200, handler(ctx) };
			});
		}

		if (pathMatched) {
			return { 405, { { "error", "method not allowed" } } };
		}
		return { 404, { { "error", "no such endpoint" }, { "path", a_path } } };
	}
}
