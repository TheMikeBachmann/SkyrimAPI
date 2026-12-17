#include "Catalog.h"
#include "Forms.h"
#include "Suggest.h"

#include <unordered_set>

namespace catalog
{
	namespace
	{
		using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;

		constexpr std::array kItemTypes{
			RE::FormType::Weapon, RE::FormType::Armor, RE::FormType::Ammo, RE::FormType::AlchemyItem,
			RE::FormType::Ingredient, RE::FormType::Book, RE::FormType::Scroll, RE::FormType::SoulGem,
			RE::FormType::Misc, RE::FormType::KeyMaster, RE::FormType::Light
		};

		// Display order of categories in the catalog.
		constexpr std::array<std::string_view, 15> kCategoryOrder{
			"Weapons", "Ammo", "Heavy armor", "Light armor", "Clothing", "Jewelry", "Potions", "Poisons",
			"Food", "Ingredients", "Scrolls", "Books", "Soul gems", "Misc", "Keys"
		};

		std::size_t CategoryRank(std::string_view a_category)
		{
			auto it = std::ranges::find(kCategoryOrder, a_category);
			return static_cast<std::size_t>(it - kCategoryOrder.begin());
		}

		bool HasModel(const RE::TESBoundObject* a_item)
		{
			auto nonEmpty = [](const char* a_path) { return a_path && *a_path; };
			if (auto armor = a_item->As<RE::TESObjectARMO>()) {
				return std::ranges::any_of(armor->worldModels, [&](const auto& m) { return nonEmpty(m.GetModel()); });
			}
			auto model = a_item->As<RE::TESModel>();
			return model && nonEmpty(model->GetModel());
		}

		std::string_view WeaponGroup(const RE::TESObjectWEAP* a_weapon)
		{
			using T = RE::WEAPON_TYPE;
			switch (a_weapon->GetWeaponType()) {
			case T::kOneHandSword:
				return "Swords";
			case T::kOneHandDagger:
				return "Daggers";
			case T::kOneHandAxe:
				return "War axes";
			case T::kOneHandMace:
				return "Maces";
			case T::kTwoHandSword:
				return "Greatswords";
			case T::kTwoHandAxe:
				return a_weapon->HasKeywordString("WeapTypeWarhammer") ? "Warhammers" : "Battleaxes";
			case T::kBow:
				return "Bows";
			case T::kCrossbow:
				return "Crossbows";
			case T::kStaff:
				return "Staves";
			default:
				return {};  // unarmed "weapons" (claws, fists)
			}
		}

		std::string_view ArmorGroup(const RE::TESObjectARMO* a_armor, bool& a_jewelry)
		{
			const auto slots = a_armor->GetSlotMask();
			a_jewelry = true;
			if (slots.any(Slot::kRing)) {
				return "Rings";
			}
			if (slots.any(Slot::kAmulet)) {
				return "Necklaces";
			}
			if (slots.any(Slot::kCirclet) && slots.none(Slot::kHead, Slot::kHair)) {
				return "Circlets";
			}
			a_jewelry = false;
			if (slots.any(Slot::kShield)) {
				return "Shields";
			}
			if (slots.any(Slot::kBody)) {
				return "Body";
			}
			if (slots.any(Slot::kHead, Slot::kHair, Slot::kCirclet, Slot::kLongHair)) {
				return "Head";
			}
			if (slots.any(Slot::kHands, Slot::kForearms)) {
				return "Hands";
			}
			if (slots.any(Slot::kFeet, Slot::kCalves)) {
				return "Feet";
			}
			return "Other";
		}

		std::string FirstEffectName(RE::MagicItem* a_item)
		{
			for (auto e : a_item->effects) {
				const char* name = e && e->baseEffect ? e->baseEffect->GetName() : nullptr;
				if (name && *name) {
					return name;
				}
			}
			return "Other";
		}

		json Entry(const RE::TESBoundObject* a_item, const Info& a_info)
		{
			json j = {
				{ "formId", forms::FormIDString(a_item->GetFormID()) },
				{ "name", a_item->GetName() },
				{ "category", a_info.category },
				{ "group", a_info.group },
				{ "value", a_item->GetGoldValue() },
				{ "weight", std::round(a_item->GetWeight() * 10.0f) / 10.0f },
				{ "canTemper", a_info.canTemper },
				{ "canEnchant", a_info.canEnchant },
				{ "canPoison", a_info.canPoison },
			};
			if (a_info.canEnchant) {
				j["enchantKind"] = a_info.weapon ? "weapon" : "armor";
			}
			if (a_info.questRisk) {
				j["questRisk"] = true;
			}
			if (auto weapon = a_item->As<RE::TESObjectWEAP>()) {
				j["damage"] = weapon->attackDamage;
			} else if (auto armor = a_item->As<RE::TESObjectARMO>(); armor && armor->armorRating > 0) {
				j["armor"] = armor->armorRating / 100;
			}
			auto enchantable = a_item->As<RE::TESEnchantableForm>();
			if (enchantable && enchantable->formEnchanting) {
				const char* name = enchantable->formEnchanting->GetName();
				j["enchantment"] = name && *name ? name : "enchanted";
			}
			return j;
		}
	}

	bool IsItemType(const RE::TESForm* a_form)
	{
		return a_form && std::ranges::find(kItemTypes, a_form->GetFormType()) != kItemTypes.end();
	}

	std::optional<Info> Classify(const RE::TESBoundObject* a_item)
	{
		if (!a_item || a_item->IsDeleted() || !IsItemType(a_item)) {
			return std::nullopt;
		}
		const char* name = a_item->GetName();
		if (!name || !*name || !HasModel(a_item)) {
			return std::nullopt;
		}

		Info info;
		switch (a_item->GetFormType()) {
		case RE::FormType::Weapon:
			{
				auto       w = a_item->As<RE::TESObjectWEAP>();
				using Flag = RE::TESObjectWEAP::Data::Flag;
				const auto group = WeaponGroup(w);
				if (group.empty() || w->IsBound() || w->weaponData.flags.any(Flag::kNonPlayable, Flag::kCantDrop)) {
					return std::nullopt;
				}
				const bool staff = w->IsStaff();
				info.category = "Weapons";
				info.group = group;
				info.weapon = true;
				info.canTemper = !staff;
				info.canPoison = !staff;
				info.canEnchant = !staff && !w->formEnchanting;
				break;
			}
		case RE::FormType::Armor:
			{
				auto a = a_item->As<RE::TESObjectARMO>();
				if ((a->GetFormFlags() & RE::TESObjectARMO::RecordFlags::kNonPlayable) || a->GetSlotMask().underlying() == 0) {
					return std::nullopt;
				}
				bool jewelry = false;
				info.group = ArmorGroup(a, jewelry);
				if (a->IsHeavyArmor()) {
					info.category = "Heavy armor";
				} else if (a->IsLightArmor()) {
					info.category = "Light armor";
				} else {
					info.category = jewelry ? "Jewelry" : "Clothing";
				}
				info.canTemper = a->IsHeavyArmor() || a->IsLightArmor();
				info.canEnchant = !a->formEnchanting;
				break;
			}
		case RE::FormType::Ammo:
			{
				auto ammo = const_cast<RE::TESAmmo*>(a_item->As<RE::TESAmmo>());
				if (ammo->GetRuntimeData().data.flags.any(RE::AMMO_DATA::Flag::kNonPlayable)) {
					return std::nullopt;
				}
				info.category = "Ammo";
				info.group = ammo->IsBolt() ? "Bolts" : "Arrows";
				break;
			}
		case RE::FormType::AlchemyItem:
			{
				auto alch = const_cast<RE::AlchemyItem*>(a_item->As<RE::AlchemyItem>());
				info.category = alch->IsPoison() ? "Poisons" : alch->IsFood() ? "Food" :
				                                                                 "Potions";
				info.group = info.category == "Food" ? "Food" : FirstEffectName(alch);
				break;
			}
		case RE::FormType::Ingredient:
			info.category = "Ingredients";
			info.group = "Ingredients";
			break;
		case RE::FormType::Book:
			{
				auto book = a_item->As<RE::TESObjectBOOK>();
				if (!book->CanBeTaken()) {
					return std::nullopt;
				}
				info.category = "Books";
				if (book->TeachesSpell()) {
					info.group = "Spell tomes";
				} else if (book->TeachesSkill()) {
					info.group = "Skill books";
				} else {
					info.group = book->IsNoteScroll() ? "Notes and letters" : "Books";
					info.questRisk = a_item->GetGoldValue() <= 0;
				}
				break;
			}
		case RE::FormType::Scroll:
			info.category = "Scrolls";
			info.group = FirstEffectName(const_cast<RE::ScrollItem*>(a_item->As<RE::ScrollItem>()));
			break;
		case RE::FormType::SoulGem:
			info.category = "Soul gems";
			info.group = "Soul gems";
			break;
		case RE::FormType::Misc:
			info.category = "Misc";
			info.group = a_item->GetFormID() == 0xF ? "Gold" : "Misc";
			info.questRisk = a_item->GetGoldValue() <= 0;
			break;
		case RE::FormType::KeyMaster:
			info.category = "Keys";
			info.group = "Keys";
			info.questRisk = true;
			break;
		case RE::FormType::Light:
			if (!a_item->As<RE::TESObjectLIGH>()->CanBeCarried()) {
				return std::nullopt;
			}
			info.category = "Misc";
			info.group = "Torches";
			break;
		default:
			return std::nullopt;
		}
		return info;
	}

	const json& Items()
	{
		static const json cached = [] {
			auto dh = RE::TESDataHandler::GetSingleton();

			struct Row
			{
				std::size_t rank;
				json        entry;
			};
			std::vector<Row>                rows;
			std::unordered_set<std::string> seen;
			for (auto type : kItemTypes) {
				for (auto form : dh->GetFormArray(type)) {
					auto item = form ? form->As<RE::TESBoundObject>() : nullptr;
					auto info = Classify(item);
					if (!info) {
						continue;
					}
					auto entry = Entry(item, *info);
					// The game has many copies of the same item (one per quest or
					// leveled list); show each look-alike once.
					const auto key = std::format("{}|{}|{}|{}|{}|{}", info->category, info->group, entry["name"].get<std::string>(),
						entry.value("damage", 0), entry.value("armor", 0u), entry.value("enchantment", ""));
					if (seen.insert(key).second) {
						rows.push_back({ CategoryRank(info->category), std::move(entry) });
					}
				}
			}
			std::ranges::stable_sort(rows, [](const Row& a, const Row& b) {
				if (a.rank != b.rank) {
					return a.rank < b.rank;
				}
				const auto& ga = a.entry["group"].get_ref<const std::string&>();
				const auto& gb = b.entry["group"].get_ref<const std::string&>();
				if (ga != gb) {
					return ga < gb;
				}
				return a.entry["name"].get_ref<const std::string&>() < b.entry["name"].get_ref<const std::string&>();
			});
			json items = json::array();
			for (auto& r : rows) {
				items.push_back(std::move(r.entry));
			}
			spdlog::info("catalog: {} items", items.size());
			return json{ { "items", items }, { "count", items.size() } };
		}();
		return cached;
	}

	json Similar(const RE::TESForm* a_item, std::size_t a_limit)
	{
		json        out = json::array();
		const char* name = a_item ? a_item->GetName() : nullptr;
		if (!name || !*name) {
			return out;
		}
		std::vector<std::pair<double, const json*>> scored;
		for (const auto& e : Items()["items"]) {
			const double s = suggest::Similarity(name, e["name"].get_ref<const std::string&>());
			if (s >= 0.55) {
				scored.emplace_back(s, &e);
			}
		}
		std::ranges::stable_sort(scored, [](auto& a, auto& b) { return a.first > b.first; });
		for (std::size_t i = 0; i < scored.size() && i < a_limit; ++i) {
			auto j = *scored[i].second;
			j["score"] = scored[i].first;
			j["reason"] = "a normal item with a similar name";
			out.push_back(std::move(j));
		}
		return out;
	}
}
