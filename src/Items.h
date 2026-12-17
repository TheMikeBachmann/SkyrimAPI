#pragma once

// Per-item properties (custom name, tempering, enchantment, charge, poison)
// and leveled item rolling. Must run on the game's main thread.
//
// Safety rules: enchantment effects, ready-made enchantments and poisons must
// be ones the game itself puts on normal player items (see EnchantingOptions),
// and numbers are clamped to sane ranges (reported in "adjusted").
namespace items
{
	struct EffectSpec
	{
		RE::EffectSetting* effect{ nullptr };
		float              magnitude{ 0.0f };
		std::uint32_t      duration{ 0 };
	};

	struct Properties
	{
		std::optional<std::string>   name;
		std::optional<float>         temper;                  // ExtraHealth: 1.0 normal ... 1.6 Legendary
		RE::EnchantmentItem*         enchantment{ nullptr };  // a ready-made ENCH form
		std::vector<EffectSpec>      customEffects;           // or a new enchantment from effects
		std::optional<std::uint16_t> charge;                  // weapon enchantment capacity
		RE::AlchemyItem*             poison{ nullptr };
		std::uint32_t                poisonCount{ 1 };
		std::vector<std::string>     adjusted;                // values Parse() clamped, as messages

		[[nodiscard]] bool empty() const
		{
			return !name && !temper && !enchantment && customEffects.empty() && !charge && !poison;
		}
	};

	// Parses, resolves and clamps the "properties" request object. Throws
	// api::ApiError for anything outside the safe lists.
	Properties Parse(const json& a_properties);

	// Why these properties cannot go on this item; empty when they all fit.
	std::vector<std::string> Problems(const Properties& a_props, const RE::TESBoundObject* a_item);

	// Same-named effects or enchantments that would fit a_item, for
	// enchantment problems (names like "Fire Damage" exist in several kinds).
	json Alternatives(const Properties& a_props, const RE::TESBoundObject* a_item);

	struct Given
	{
		RE::ExtraDataList* list{ nullptr };  // the new copy's extra data (null for a plain copy)
		json               applied;          // what was set, plus "ignored"/"adjusted" notes
	};

	// Adds one copy of a_item carrying a_props to a_container's inventory,
	// enchanting it the way the game's enchanting table does. Properties that
	// don't fit the item are skipped and listed under "ignored".
	Given Give(RE::TESObjectREFR* a_container, RE::TESBoundObject* a_item, const Properties& a_props);

	// What a picker UI can offer, all safe to use: magic effects for weapon and
	// for armor enchantments (with the game's strongest magnitude/duration,
	// the allowed maximums and a description), the game's ready-made
	// enchantments, and poisons.
	const json& EnchantingOptions();

	// A leveled item list (LVLI) rolled a_times at the player's level; any
	// other item is repeated a_times. Rolls can come up empty.
	std::vector<RE::TESBoundObject*> Expand(RE::TESBoundObject* a_item, int a_times);
}
