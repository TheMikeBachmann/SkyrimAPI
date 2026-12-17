#include "Items.h"
#include "Catalog.h"
#include "Errors.h"

#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace items
{
	namespace
	{
		using api::ApiError;
		using CastingType = RE::MagicSystem::CastingType;
		using Delivery = RE::MagicSystem::Delivery;

		// Display tiers the game derives from ExtraHealth.
		constexpr std::array<std::pair<std::string_view, float>, 7> kTemperTiers{ {
			{ "none", 1.0f },
			{ "fine", 1.1f },
			{ "superior", 1.2f },
			{ "exquisite", 1.3f },
			{ "flawless", 1.4f },
			{ "epic", 1.5f },
			{ "legendary", 1.6f },
		} };

		constexpr std::uint16_t kDefaultWeaponCharge = 3000;  // a grand soul gem
		constexpr std::uint16_t kMinCharge = 100;
		constexpr std::uint16_t kMaxCharge = 10000;
		constexpr std::size_t   kMaxEffects = 4;
		constexpr float         kMagnitudeFactor = 5.0f;  // custom magnitudes up to 5x the game's strongest
		constexpr std::uint32_t kDurationFactor = 3;      // durations up to 3x the game's longest
		constexpr std::uint32_t kMaxPoisonHits = 100;

		std::string Lower(std::string s)
		{
			std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return s;
		}

		std::string Trim(std::string s)
		{
			// Control characters would end up in the item menus as-is.
			std::erase_if(s, [](unsigned char c) { return c < 0x20 || c == 0x7F; });
			const auto first = s.find_first_not_of(' ');
			if (first == std::string::npos) {
				return {};
			}
			return s.substr(first, s.find_last_not_of(' ') - first + 1);
		}

		float ParseTemper(const json& a_value)
		{
			if (a_value.is_number()) {
				const auto v = a_value.get<float>();
				if (v < 1.0f || v > 5.0f) {
					throw ApiError(400, "'properties.temper' must be between 1.0 (none) and 5.0; 1.6 is Legendary");
				}
				return v;
			}
			if (a_value.is_string()) {
				const auto text = Lower(a_value.get<std::string>());
				for (auto& [tier, value] : kTemperTiers) {
					if (text == tier) {
						return value;
					}
				}
			}
			json tiers = json::array();
			for (auto& [tier, value] : kTemperTiers) {
				tiers.push_back({ { "name", tier }, { "value", value } });
			}
			throw ApiError(400, std::format("'properties.temper' must be a tier name or a number, got {}", a_value.dump()),
				"invalid_temper", std::move(tiers));
		}

		const RE::EnchantmentItem* BaseEnchantment(const RE::TESBoundObject* a_item)
		{
			auto enchantable = a_item ? a_item->As<RE::TESEnchantableForm>() : nullptr;
			return enchantable ? enchantable->formEnchanting : nullptr;
		}

		bool IsStaff(const RE::TESBoundObject* a_item)
		{
			auto weapon = a_item->As<RE::TESObjectWEAP>();
			return weapon && weapon->IsStaff();
		}

		// Weapon enchantments are fire-and-forget on contact; armor ones are
		// constant effects on self.
		std::optional<std::string> MagicMismatch(bool a_weapon, CastingType a_casting, Delivery a_delivery, std::string_view a_what)
		{
			if (a_weapon && !(a_casting == CastingType::kFireAndForget && a_delivery == Delivery::kTouch)) {
				return std::format("{} is an armor effect, not a weapon one", a_what);
			}
			if (!a_weapon && !(a_casting == CastingType::kConstantEffect && a_delivery == Delivery::kSelf)) {
				return std::format("{} is a weapon effect, not an armor one", a_what);
			}
			return std::nullopt;
		}

		std::string Label(const RE::TESForm* a_form)
		{
			const char* name = a_form->GetName();
			return std::format("{} ({})", name && *name ? name : "unnamed", forms::FormIDString(a_form->GetFormID()));
		}

		// ---- safe lists -------------------------------------------------------
		// Built from the enchantments on normal player items, so every effect
		// here is one the game already runs on a weapon or worn armor.

		struct SafeEffect
		{
			RE::EffectSetting* effect;
			bool               weapon;
			std::string        name;
			float              maxMagnitude{ 0.0f };
			std::uint32_t      maxDuration{ 0 };

			[[nodiscard]] bool hasMagnitude() const
			{
				return maxMagnitude > 0.0f && effect->data.flags.none(RE::EffectSetting::EffectSettingData::Flag::kNoMagnitude);
			}
			[[nodiscard]] bool hasDuration() const
			{
				return maxDuration > 0 && effect->data.flags.none(RE::EffectSetting::EffectSettingData::Flag::kNoDuration);
			}
			[[nodiscard]] float         magnitudeCap() const { return std::max(10.0f, std::ceil(maxMagnitude * kMagnitudeFactor)); }
			[[nodiscard]] std::uint32_t durationCap() const { return std::max<std::uint32_t>(10, maxDuration * kDurationFactor); }
		};

		struct SafeLists
		{
			std::vector<SafeEffect>                                   effects;
			std::unordered_map<const RE::EffectSetting*, std::size_t> effectIndex;
			std::vector<RE::EnchantmentItem*>                         enchantments;
			std::unordered_set<const RE::EnchantmentItem*>            enchantmentSet;
			std::vector<RE::AlchemyItem*>                             poisons;
			std::unordered_set<const RE::AlchemyItem*>                poisonSet;
		};

		const SafeLists& Safe()
		{
			static const SafeLists lists = [] {
				SafeLists s;
				auto      dh = RE::TESDataHandler::GetSingleton();
				// Effects that share a name with one already listed for the same
				// kind are left out, so each name means one effect.
				std::unordered_set<std::string> names;

				for (auto type : { RE::FormType::Weapon, RE::FormType::Armor }) {
					for (auto form : dh->GetFormArray(type)) {
						auto item = form ? form->As<RE::TESBoundObject>() : nullptr;
						auto ench = const_cast<RE::EnchantmentItem*>(BaseEnchantment(item));
						if (!ench || ench->IsDynamicForm() || IsStaff(item) || !catalog::Classify(item)) {
							continue;
						}
						const bool weapon = type == RE::FormType::Weapon;
						if (MagicMismatch(weapon, ench->GetCastingType(), ench->GetDelivery(), "")) {
							continue;
						}
						bool allSafe = !ench->effects.empty();
						for (auto e : ench->effects) {
							auto m = e ? e->baseEffect : nullptr;
							const bool ok = m && !MagicMismatch(weapon, m->data.castingType, m->data.delivery, "") &&
							                (weapon || (!m->IsDetrimental() && !m->IsHostile()));  // nothing that harms the wearer
							if (!ok) {
								allSafe = false;
								continue;
							}
							auto it = s.effectIndex.find(m);
							if (it == s.effectIndex.end()) {
								const char* n = m->GetName();
								if (!n || !*n || !names.insert(std::format("{}|{}", weapon, Lower(n))).second) {
									continue;
								}
								s.effects.push_back({ m, weapon, n });
								it = s.effectIndex.emplace(m, s.effects.size() - 1).first;
							}
							auto& info = s.effects[it->second];
							info.maxMagnitude = std::max(info.maxMagnitude, e->effectItem.magnitude);
							info.maxDuration = std::max(info.maxDuration, e->effectItem.duration);
						}
						const char* n = ench->GetName();
						if (allSafe && n && *n && s.enchantmentSet.insert(ench).second) {
							s.enchantments.push_back(ench);
						}
					}
				}
				for (auto form : dh->GetFormArray(RE::FormType::AlchemyItem)) {
					auto alch = form ? form->As<RE::AlchemyItem>() : nullptr;
					if (alch && alch->IsPoison() && catalog::Classify(alch) && s.poisonSet.insert(alch).second) {
						s.poisons.push_back(alch);
					}
				}
				// Rebuild the index after sorting by name.
				std::ranges::sort(s.effects, {}, &SafeEffect::name);
				s.effectIndex.clear();
				for (std::size_t i = 0; i < s.effects.size(); ++i) {
					s.effectIndex.emplace(s.effects[i].effect, i);
				}
				spdlog::info("items: {} safe enchantment effects, {} enchantments, {} poisons", s.effects.size(), s.enchantments.size(), s.poisons.size());
				return s;
			}();
			return lists;
		}

		const SafeEffect* FindSafeEffect(const RE::EffectSetting* a_effect)
		{
			const auto& s = Safe();
			auto        it = s.effectIndex.find(a_effect);
			return it == s.effectIndex.end() ? nullptr : &s.effects[it->second];
		}

		json EffectJson(const SafeEffect& a_e)
		{
			json j = {
				{ "formId", forms::FormIDString(a_e.effect->GetFormID()) },
				{ "name", a_e.name },
				{ "kind", a_e.weapon ? "weapon" : "armor" },
				{ "hasMagnitude", a_e.hasMagnitude() },
				{ "hasDuration", a_e.hasDuration() },
			};
			if (a_e.hasMagnitude()) {
				j["maxMagnitude"] = a_e.maxMagnitude;  // the strongest the game uses; the default
				j["magnitudeCap"] = a_e.magnitudeCap();
			}
			if (a_e.hasDuration()) {
				j["maxDuration"] = a_e.maxDuration;
				j["durationCap"] = a_e.durationCap();
			}
			// Uses <mag> and <dur> placeholders, as in the game's menus.
			if (const char* d = a_e.effect->magicItemDescription.c_str(); d && *d) {
				j["description"] = d;
			}
			return j;
		}

		// Safe entries whose names are close to a_name, for error suggestions.
		template <class Range, class ToJson>
		json Closest(std::string_view a_name, const Range& a_range, ToJson a_toJson)
		{
			std::vector<std::pair<double, json>> scored;
			for (const auto& entry : a_range) {
				auto         j = a_toJson(entry);
				const double s = suggest::Similarity(a_name, j.value("name", ""));
				if (s >= 0.5) {
					j["score"] = s;
					scored.emplace_back(s, std::move(j));
				}
			}
			std::ranges::stable_sort(scored, [](auto& a, auto& b) { return a.first > b.first; });
			json out = json::array();
			for (std::size_t i = 0; i < scored.size() && i < 5; ++i) {
				out.push_back(std::move(scored[i].second));
			}
			return out;
		}

		// The game's spell cost formula; the enchantment's charge use follows it.
		float EffectCost(const EffectSpec& a_spec)
		{
			const float magnitude = std::max(a_spec.magnitude, 1.0f);
			const float duration = a_spec.duration > 0 ? static_cast<float>(a_spec.duration) : 10.0f;
			return a_spec.effect->data.baseCost * std::pow(magnitude * duration / 10.0f, 1.1f);
		}

		RE::EnchantmentItem* CreateEnchantment(const std::vector<EffectSpec>& a_specs, bool a_weapon)
		{
			RE::BSTArray<RE::Effect> effects;
			for (const auto& spec : a_specs) {
				auto& e = effects.emplace_back();
				e.baseEffect = spec.effect;
				e.effectItem.magnitude = spec.magnitude;
				e.effectItem.duration = spec.duration;
				e.effectItem.area = 0;
				e.cost = EffectCost(spec);
			}
			auto mgr = RE::BGSCreatedObjectManager::GetSingleton();
			if (!mgr) {
				return nullptr;
			}
			return a_weapon ? mgr->AddWeaponEnchantment(effects) : mgr->AddArmorEnchantment(effects);
		}
	}

	Properties Parse(const json& a_j)
	{
		Properties p;
		if (a_j.is_null()) {
			return p;
		}
		if (!a_j.is_object()) {
			throw ApiError(400, "'properties' must be an object");
		}

		static constexpr std::array known{ "name", "temper", "enchantment", "charge", "poison" };
		for (auto& [key, value] : a_j.items()) {
			if (std::ranges::find(known, key) == known.end()) {
				throw ApiError(400, std::format("unknown property '{}' (supported: name, temper, enchantment, charge, poison)", key));
			}
		}
		const auto& safe = Safe();

		if (auto it = a_j.find("name"); it != a_j.end() && !it->is_null()) {
			auto name = it->is_string() ? Trim(it->get<std::string>()) : std::string();
			if (name.empty() || name.size() > 100) {
				throw ApiError(400, "'properties.name' must be text of 1 to 100 characters");
			}
			p.name = std::move(name);
		}

		if (auto it = a_j.find("temper"); it != a_j.end() && !it->is_null()) {
			p.temper = ParseTemper(*it);
		}

		if (auto it = a_j.find("enchantment"); it != a_j.end() && !it->is_null()) {
			if (it->is_object()) {
				// {"effects": [{"effect": <MGEF>, "magnitude": 10, "duration": 5}, ...]}
				const auto effects = it->find("effects");
				if (effects == it->end() || !effects->is_array() || effects->empty() || effects->size() > kMaxEffects) {
					throw ApiError(400, std::format("'properties.enchantment.effects' must be an array of 1 to {} effects", kMaxEffects));
				}
				for (const auto& e : *effects) {
					if (!e.is_object() || !e.contains("effect")) {
						throw ApiError(400, "each enchantment effect needs an 'effect' (a magic effect from GET /api/v1/enchanting)");
					}
					auto mgef = api::RequireFormAs<RE::EffectSetting>(e["effect"], "effect", "a magic effect (MGEF)", suggest::Want::MagicEffect);
					auto info = FindSafeEffect(mgef);
					if (!info) {
						throw ApiError(400, std::format("effect {} is not one the game puts on player weapons or armor, so it can't be used; GET /api/v1/enchanting lists the ones that can", Label(mgef)),
							"unsafe_effect", Closest(mgef->GetName() ? mgef->GetName() : "", safe.effects, EffectJson));
					}
					if (std::ranges::any_of(p.customEffects, [&](const EffectSpec& s) { return s.effect == mgef; })) {
						throw ApiError(400, std::format("effect {} is listed twice; give each effect once", Label(mgef)));
					}

					EffectSpec spec{ mgef };
					auto       number = [&](const char* a_key, double a_default) {
                        auto v = e.find(a_key);
                        if (v == e.end() || v->is_null()) {
                            return a_default;
                        }
                        if (!v->is_number()) {
                            throw ApiError(400, std::format("effect '{}' must be a number", a_key));
                        }
                        return v->get<double>();
					};
					// Missing values default to the strongest the game itself uses.
					if (info->hasMagnitude()) {
						const double want = number("magnitude", info->maxMagnitude);
						const double got = std::clamp(want, 1.0, static_cast<double>(info->magnitudeCap()));
						if (got != want) {
							p.adjusted.push_back(std::format("{} magnitude {} changed to {} (allowed 1 to {})", info->name, want, got, info->magnitudeCap()));
						}
						spec.magnitude = static_cast<float>(got);
					} else {
						spec.magnitude = info->maxMagnitude;
					}
					if (info->hasDuration()) {
						const double want = std::round(number("duration", info->maxDuration));
						const double got = std::clamp(want, 1.0, static_cast<double>(info->durationCap()));
						if (got != want) {
							p.adjusted.push_back(std::format("{} duration {} changed to {} (allowed 1 to {})", info->name, want, got, info->durationCap()));
						}
						spec.duration = static_cast<std::uint32_t>(got);
					} else {
						spec.duration = info->maxDuration;
					}
					p.customEffects.push_back(spec);
				}
				const bool weapon = FindSafeEffect(p.customEffects.front().effect)->weapon;
				if (std::ranges::any_of(p.customEffects, [&](const EffectSpec& s) { return FindSafeEffect(s.effect)->weapon != weapon; })) {
					throw ApiError(400, "an enchantment can't mix weapon effects and armor effects");
				}
			} else {
				auto ench = api::RequireFormAs<RE::EnchantmentItem>(*it, "enchantment", "an enchantment (ENCH)", suggest::Want::Enchantment);
				if (!safe.enchantmentSet.contains(ench)) {
					throw ApiError(400, std::format("enchantment {} is not one the game puts on player weapons or armor, so it can't be used; GET /api/v1/enchanting lists the ones that can", Label(ench)),
						"unsafe_enchantment", Closest(ench->GetName() ? ench->GetName() : "", safe.enchantments, [](auto e) { return forms::Describe(e); }));
				}
				p.enchantment = ench;
			}
		}

		if (auto it = a_j.find("charge"); it != a_j.end() && !it->is_null()) {
			if (!it->is_number()) {
				throw ApiError(400, "'properties.charge' must be a number");
			}
			const double want = it->get<double>();
			const double got = std::clamp(std::round(want), static_cast<double>(kMinCharge), static_cast<double>(kMaxCharge));
			if (got != want) {
				p.adjusted.push_back(std::format("charge {} changed to {} (allowed {} to {})", want, got, kMinCharge, kMaxCharge));
			}
			p.charge = static_cast<std::uint16_t>(got);
		}

		if (auto it = a_j.find("poison"); it != a_j.end() && !it->is_null()) {
			// "<ALCH>" or {"poison": "<ALCH>", "count": 1}
			const json& id = it->is_object() ? it->value("poison", json()) : *it;
			if (it->is_object() && it->contains("count")) {
				const auto& c = (*it)["count"];
				if (!c.is_number()) {
					throw ApiError(400, "'properties.poison.count' must be a number");
				}
				const double want = c.get<double>();
				const double got = std::clamp(std::round(want), 1.0, static_cast<double>(kMaxPoisonHits));
				if (got != want) {
					p.adjusted.push_back(std::format("poison hits {} changed to {} (allowed 1 to {})", want, got, kMaxPoisonHits));
				}
				p.poisonCount = static_cast<std::uint32_t>(got);
			}
			auto alch = api::RequireFormAs<RE::AlchemyItem>(id, "poison", "a poison (ALCH)", suggest::Want::Poison);
			if (!safe.poisonSet.contains(alch)) {
				throw ApiError(400, std::format("{} is not a poison players can use; GET /api/v1/enchanting lists the ones that can", Label(alch)),
					"unsafe_poison", Closest(alch->GetName() ? alch->GetName() : "", safe.poisons, [](auto a) { return forms::Describe(a); }));
			}
			p.poison = alch;
		}
		return p;
	}

	std::vector<std::string> Problems(const Properties& a_p, const RE::TESBoundObject* a_item)
	{
		std::vector<std::string> out;
		const auto               info = catalog::Classify(a_item);
		const bool               weapon = a_item->IsWeapon();
		const bool               armor = a_item->IsArmor();
		const auto               itemName = Label(a_item);

		if (a_p.temper && !(info ? info->canTemper : (weapon || armor) && !IsStaff(a_item))) {
			out.push_back(std::format("temper: {} can't be tempered (only weapons other than staves, and heavy or light armor can)", itemName));
		}

		const bool enchanting = a_p.enchantment || !a_p.customEffects.empty();
		if (enchanting) {
			if (!weapon && !armor) {
				out.push_back(std::format("enchantment: only weapons and armor can be enchanted, not {}", itemName));
			} else if (BaseEnchantment(a_item)) {
				out.push_back(std::format("enchantment: {} already has an enchantment of its own; pick a plain version", itemName));
			} else if (IsStaff(a_item)) {
				out.push_back("enchantment: staves can't take weapon enchantments");
			} else if (a_p.enchantment) {
				if (MagicMismatch(weapon, a_p.enchantment->GetCastingType(), a_p.enchantment->GetDelivery(), "")) {
					out.push_back(std::format("enchantment: {} is for {}, not {}", Label(a_p.enchantment), weapon ? "armor" : "weapons", weapon ? "weapons" : "armor"));
				}
			} else {
				for (const auto& spec : a_p.customEffects) {
					if (auto why = MagicMismatch(weapon, spec.effect->data.castingType, spec.effect->data.delivery, Label(spec.effect))) {
						out.push_back("enchantment: " + *why);
					}
				}
			}
		}

		if (a_p.charge) {
			if (!weapon) {
				out.push_back("charge: only weapons have enchantment charge");
			} else if (!enchanting) {
				out.push_back("charge: charge only applies together with a new enchantment");
			}
		}

		if (a_p.poison && !(info ? info->canPoison : weapon && !IsStaff(a_item))) {
			out.push_back("poison: only weapons other than staves can be poisoned");
		}
		return out;
	}

	json Alternatives(const Properties& a_p, const RE::TESBoundObject* a_item)
	{
		json       out = json::array();
		const bool weapon = a_item->IsWeapon();
		if (!weapon && !a_item->IsArmor()) {
			return out;
		}
		const auto& safe = Safe();
		auto        fits = [&](CastingType a_c, Delivery a_d) { return !MagicMismatch(weapon, a_c, a_d, "").has_value(); };
		auto        sameName = [](const RE::TESForm* a, const RE::TESForm* b) {
            const char* x = a->GetName();
            const char* y = b->GetName();
            return x && y && *x && _stricmp(x, y) == 0;
		};

		if (a_p.enchantment && !fits(a_p.enchantment->GetCastingType(), a_p.enchantment->GetDelivery())) {
			for (auto e : safe.enchantments) {
				if (e != a_p.enchantment && sameName(e, a_p.enchantment) && fits(e->GetCastingType(), e->GetDelivery()) && out.size() < 10) {
					auto j = forms::Describe(e);
					j["reason"] = std::format("same name, fits {}", weapon ? "weapons" : "armor");
					out.push_back(std::move(j));
				}
			}
		}
		for (const auto& spec : a_p.customEffects) {
			if (fits(spec.effect->data.castingType, spec.effect->data.delivery)) {
				continue;
			}
			for (const auto& e : safe.effects) {
				if (e.weapon == weapon && sameName(e.effect, spec.effect) && out.size() < 10) {
					auto j = EffectJson(e);
					j["reason"] = std::format("same name as {}, fits {}", forms::FormIDString(spec.effect->GetFormID()), weapon ? "weapons" : "armor");
					out.push_back(std::move(j));
				}
			}
		}
		return out;
	}

	Given Give(RE::TESObjectREFR* a_container, RE::TESBoundObject* a_item, const Properties& a_p)
	{
		json applied = json::object();
		json ignored = json::array();
		for (auto& why : Problems(a_p, a_item)) {
			ignored.push_back(why);
		}
		auto skipped = [&](std::string_view a_key) {
			return std::ranges::any_of(ignored, [&](const json& j) { return j.get<std::string>().starts_with(a_key); });
		};
		const bool weapon = a_item->IsWeapon();

		// Name, temper and poison are plain extra data on the new copy.
		RE::ExtraDataList* list = nullptr;
		auto               ensureList = [&] {
            if (!list) {
                list = new RE::ExtraDataList();
            }
            return list;
		};
		if (a_p.temper && !skipped("temper")) {
			ensureList()->Add(new RE::ExtraHealth(*a_p.temper));
			applied["temper"] = *a_p.temper;
		}
		if (a_p.poison && !skipped("poison")) {
			ensureList()->Add(new RE::ExtraPoison(a_p.poison, static_cast<std::int32_t>(a_p.poisonCount)));
			applied["poison"] = forms::Describe(a_p.poison);
			applied["poison"]["count"] = a_p.poisonCount;
		}
		if (a_p.name) {
			ensureList()->SetOverrideName(a_p.name->c_str());
			applied["name"] = *a_p.name;
		}
		spdlog::info("items: adding {} to {}", Label(a_item), forms::FormIDString(a_container->GetFormID()));
		a_container->AddObjectToContainer(a_item, list, 1, nullptr);

		// Enchanting goes through the same game function the enchanting table
		// uses, on the copy just added; it creates and tracks the extra data.
		if ((a_p.enchantment || !a_p.customEffects.empty()) && !skipped("enchantment")) {
			auto ench = a_p.enchantment;
			if (!ench) {
				ench = CreateEnchantment(a_p.customEffects, weapon);
			}
			auto changes = a_container->GetInventoryChanges();
			if (!ench || !changes) {
				ignored.push_back("enchantment: the game could not create it");
			} else {
				const std::uint16_t maxCharge = weapon ? a_p.charge.value_or(kDefaultWeaponCharge) : 0;
				spdlog::info("items: enchanting it with {} (charge {})", Label(ench), maxCharge);
				if (auto enchanted = changes->EnchantObject(a_item, list, ench, maxCharge)) {
					list = enchanted;
					if (a_p.name) {
						list->SetOverrideName(a_p.name->c_str());  // the enchanted copy may be a new entry
					}
					applied["enchantment"] = forms::Describe(ench);
					if (!a_p.customEffects.empty()) {
						json effects = json::array();
						for (const auto& s : a_p.customEffects) {
							json e = { { "effect", forms::Describe(s.effect) }, { "magnitude", s.magnitude } };
							if (s.duration) {
								e["duration"] = s.duration;
							}
							effects.push_back(std::move(e));
						}
						applied["enchantment"]["effects"] = std::move(effects);
					}
					if (weapon) {
						applied["charge"] = maxCharge;
					}
				} else {
					ignored.push_back("enchantment: the game refused to enchant this item");
				}
			}
			spdlog::info("items: done");
		}

		if (!ignored.empty()) {
			applied["ignored"] = std::move(ignored);
		}
		if (!a_p.adjusted.empty()) {
			applied["adjusted"] = a_p.adjusted;
		}
		return { list, std::move(applied) };
	}

	const json& EnchantingOptions()
	{
		static const json cached = [] {
			const auto& s = Safe();
			json        weapon = json::array(), armor = json::array();
			for (const auto& e : s.effects) {
				(e.weapon ? weapon : armor).push_back(EffectJson(e));
			}
			json weaponEnch = json::array(), armorEnch = json::array(), poisons = json::array();
			for (auto e : s.enchantments) {
				const bool isWeapon = e->GetCastingType() == CastingType::kFireAndForget;
				(isWeapon ? weaponEnch : armorEnch).push_back(forms::Describe(e));
			}
			for (auto a : s.poisons) {
				poisons.push_back(forms::Describe(a));
			}
			auto byName = [](json& a) {
				std::stable_sort(a.begin(), a.end(), [](const json& x, const json& y) { return x.value("name", "") < y.value("name", ""); });
			};
			byName(weaponEnch);
			byName(armorEnch);
			byName(poisons);

			json tiers = json::array();
			for (auto& [tier, value] : kTemperTiers) {
				tiers.push_back({ { "name", tier }, { "value", value } });
			}
			return json{
				{ "weapon", { { "effects", weapon }, { "enchantments", weaponEnch } } },
				{ "armor", { { "effects", armor }, { "enchantments", armorEnch } } },
				{ "poisons", poisons },
				{ "temper", tiers },
				{ "maxEffects", kMaxEffects },
				{ "charge", { { "default", kDefaultWeaponCharge }, { "min", kMinCharge }, { "max", kMaxCharge } } },
				{ "maxPoisonHits", kMaxPoisonHits },
			};
		}();
		return cached;
	}

	std::vector<RE::TESBoundObject*> Expand(RE::TESBoundObject* a_item, int a_times)
	{
		std::vector<RE::TESBoundObject*> out;
		auto                             lev = a_item->As<RE::TESLevItem>();
		if (!lev) {
			out.assign(static_cast<std::size_t>(a_times), a_item);
			return out;
		}

		const auto level = RE::PlayerCharacter::GetSingleton()->GetLevel();
		// Rolls nested lists too, with a depth limit against cycles.
		std::function<void(RE::TESLevItem*, int)> roll = [&](RE::TESLevItem* a_list, int a_depth) {
			RE::BSScrapArray<RE::CALCED_OBJECT> calced;
			a_list->CalculateCurrentFormList(level, 1, calced, 0, true);
			for (auto& c : calced) {
				auto bound = c.form ? c.form->As<RE::TESBoundObject>() : nullptr;
				if (!bound) {
					continue;
				}
				if (auto nested = bound->As<RE::TESLevItem>()) {
					if (a_depth < 8) {
						for (int i = 0; i < std::max<int>(c.count, 1); ++i) {
							roll(nested, a_depth + 1);
						}
					}
					continue;
				}
				// Only normal player items come out of a roll.
				if (!catalog::Classify(bound)) {
					continue;
				}
				for (int i = 0; i < std::max<int>(c.count, 1); ++i) {
					out.push_back(bound);
				}
			}
		};
		for (int i = 0; i < a_times; ++i) {
			roll(lev, 0);
		}
		return out;
	}
}
