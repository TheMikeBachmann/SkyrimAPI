#pragma once

// "Did you mean" support for failed lookups. Everything here must run on the
// game's main thread (route handlers already do).
namespace suggest
{
	// Kinds of form a request field expects; used to narrow the search.
	enum class Want
	{
		Any,
		Item,       // TESBoundObject inventory items
		Equipable,  // items + spells
		Spawnable,  // NPCs, leveled NPCs, items
		Perk,
		Spell,
		Weather,
		Enchantment,  // ENCH
		MagicEffect,  // MGEF
		Poison,       // ALCH
	};

	// Forms a failed form reference (hex ID, plugin|ID, editor ID or name) may
	// have meant. Each entry is forms::Describe() plus "score" (0-1) and "reason".
	json Forms(const json& a_query, Want a_want, std::size_t a_limit = 5);

	// Forms of one type whose name or editor ID resembles a_name.
	json FormsOfType(std::string_view a_name, RE::FormType a_type, std::size_t a_limit = 5);

	// Loaded actors (the player included) a failed reference may have meant.
	json Refs(const json& a_query, std::size_t a_limit = 5);

	// Plain-string candidates: actor values, setting names, form types.
	json ActorValues(std::string_view a_query, std::size_t a_limit = 5);
	json Settings(std::string_view a_query, std::size_t a_limit = 5);
	json FormTypes(std::string_view a_query, std::size_t a_limit = 5);

	// 0-1 similarity of two names; exposed for the form search endpoint.
	double Similarity(std::string_view a_query, std::string_view a_candidate);
}
