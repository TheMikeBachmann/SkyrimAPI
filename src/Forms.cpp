#include "Forms.h"

#include <charconv>

namespace forms
{
	namespace
	{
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
	}

	RE::TESForm* Resolve(const json& a_id)
	{
		if (a_id.is_number_unsigned() || a_id.is_number_integer()) {
			return RE::TESForm::LookupByID(a_id.get<RE::FormID>());
		}
		if (!a_id.is_string()) {
			return nullptr;
		}
		const auto text = a_id.get<std::string>();
		if (text.empty()) {
			return nullptr;
		}

		if (auto sep = text.find_first_of("|:"); sep != std::string::npos) {
			auto plugin = std::string_view(text).substr(0, sep);
			auto local = ParseHex(std::string_view(text).substr(sep + 1));
			if (!local) {
				return nullptr;
			}
			auto dh = RE::TESDataHandler::GetSingleton();
			return dh ? dh->LookupForm(*local & 0x00FFFFFF, plugin) : nullptr;
		}

		// A bare string is treated as hex only with a 0x prefix or when it is
		// exactly 8 hex digits; otherwise it is an editor ID ("Ale", "Bed"...).
		const bool looksHex = text.starts_with("0x") || text.starts_with("0X") || text.size() == 8;
		if (looksHex) {
			if (auto id = ParseHex(text)) {
				if (auto form = RE::TESForm::LookupByID(*id)) {
					return form;
				}
			}
		}
		return RE::TESForm::LookupByEditorID(text);
	}

	RE::TESObjectREFR* ResolveRef(const json& a_id)
	{
		if (a_id.is_string()) {
			const auto text = a_id.get<std::string>();
			if (text == "player" || text == "me") {
				return RE::PlayerCharacter::GetSingleton();
			}
			if (text == "crosshair") {
				// Not tracked by CommonLib's public API in a version-stable way;
				// fall through to normal resolution.
			}
			// Reference IDs are usually given as plain hex.
			if (auto id = ParseHex(text)) {
				if (auto ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(*id)) {
					return ref;
				}
			}
		}
		auto form = Resolve(a_id);
		return form ? form->As<RE::TESObjectREFR>() : nullptr;
	}

	RE::Actor* ResolveActor(const json& a_id)
	{
		auto ref = ResolveRef(a_id);
		return ref ? ref->As<RE::Actor>() : nullptr;
	}

	std::string FormIDString(RE::FormID a_id)
	{
		return std::format("0x{:08X}", a_id);
	}

	json Describe(const RE::TESForm* a_form)
	{
		if (!a_form) {
			return nullptr;
		}
		json j{
			{ "formId", FormIDString(a_form->GetFormID()) },
			{ "type", std::string(RE::FormTypeToString(a_form->GetFormType())) },
		};
		if (const char* name = a_form->GetName(); name && *name) {
			j["name"] = name;
		}
		if (const char* edid = a_form->GetFormEditorID(); edid && *edid) {
			j["editorId"] = edid;
		}
		if (auto file = a_form->GetFile(0)) {
			j["plugin"] = std::string(file->GetFilename());
		}
		return j;
	}

	json DescribeRef(RE::TESObjectREFR* a_ref)
	{
		if (!a_ref) {
			return nullptr;
		}
		const auto pos = a_ref->GetPosition();
		json j{
			{ "refId", FormIDString(a_ref->GetFormID()) },
			{ "base", Describe(a_ref->GetBaseObject()) },
			{ "position", { pos.x, pos.y, pos.z } },
			{ "angleZ", a_ref->GetAngleZ() },
			{ "disabled", a_ref->IsDisabled() },
		};
		if (const char* name = a_ref->GetDisplayFullName(); name && *name) {
			j["name"] = name;
		}
		if (auto cell = a_ref->GetParentCell()) {
			j["cell"] = Describe(cell);
		}
		if (auto ws = a_ref->GetWorldspace()) {  // null indoors
			j["worldspace"] = Describe(ws);
		}
		if (auto actor = a_ref->As<RE::Actor>()) {
			auto avo = actor->AsActorValueOwner();
			j["actor"] = {
				{ "level", actor->GetLevel() },
				{ "dead", actor->IsDead() },
				{ "hostileToPlayer", actor->IsHostileToActor(RE::PlayerCharacter::GetSingleton()) },
				{ "health", avo->GetActorValue(RE::ActorValue::kHealth) },
				{ "magicka", avo->GetActorValue(RE::ActorValue::kMagicka) },
				{ "stamina", avo->GetActorValue(RE::ActorValue::kStamina) },
			};
			if (auto race = actor->GetRace()) {
				j["actor"]["race"] = Describe(race);
			}
		}
		return j;
	}
}
