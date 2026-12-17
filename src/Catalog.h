#pragma once

// The items a player could normally carry, grouped the way the game's own
// menus group them. The API only hands out items that pass Classify(), so a
// caller who knows nothing about the game's data can't add a creature skin,
// an unnamed test object or an item without a model. Main thread only.
namespace catalog
{
	struct Info
	{
		std::string_view category;  // "Weapons", "Light armor", "Potions", ...
		std::string      group;     // "Swords", "Body", "Restore Health", ...
		bool             canTemper{ false };
		bool             canEnchant{ false };  // enchantable and not already enchanted
		bool             canPoison{ false };
		bool             weapon{ false };     // enchantments for it are weapon ones
		bool             questRisk{ false };  // keys, notes and worthless misc items that quests may track
	};

	// Why a_item is in the catalog, or nullopt when it is not a normal player
	// item (unnamed, flagged non-playable, no model, bound weapon, ...).
	std::optional<Info> Classify(const RE::TESBoundObject* a_item);

	// Record types the catalog covers (WEAP, ARMO, AMMO, ALCH, INGR, BOOK,
	// SCRL, SLGM, MISC, KEYM, LIGH).
	bool IsItemType(const RE::TESForm* a_form);

	// {"items": [...], "count": n}: every catalog item once (same-looking
	// duplicates folded), sorted by category, group and name. Cached.
	const json& Items();

	// Catalog items whose names are close to a_item's, for error suggestions.
	json Similar(const RE::TESForm* a_item, std::size_t a_limit = 5);
}
