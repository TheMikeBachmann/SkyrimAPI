#pragma once

namespace forms
{
	// Accepts:
	//   "0x00012EB7" / "12EB7"            full (load-order) form ID, hex
	//   "Skyrim.esm|0x12EB7"             plugin + local form ID (also "Skyrim.esm:12EB7")
	//   "IronSword"                      editor ID (only for forms whose editor IDs the game keeps)
	//   a JSON number                    full form ID
	RE::TESForm* Resolve(const json& a_id);

	template <class T>
	T* Resolve(const json& a_id)
	{
		auto form = Resolve(a_id);
		return form ? form->As<T>() : nullptr;
	}

	// "player" / "0x14" / any reference form ID.
	RE::TESObjectREFR* ResolveRef(const json& a_id);
	RE::Actor*         ResolveActor(const json& a_id);

	std::string FormIDString(RE::FormID a_id);
	json        Describe(const RE::TESForm* a_form);
	json        DescribeRef(RE::TESObjectREFR* a_ref);
}
