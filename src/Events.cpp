// Forwards game events to WebSocket clients. Sinks fire on the game thread;
// server::Broadcast is thread safe and only serializes + queues.
#include "Api.h"
#include "Forms.h"
#include "Game.h"

namespace
{
	using Ctrl = RE::BSEventNotifyControl;

	std::string Id(const RE::TESObjectREFR* a_ref)
	{
		return a_ref ? forms::FormIDString(a_ref->GetFormID()) : std::string{};
	}

	std::string Name(RE::TESObjectREFR* a_ref)
	{
		const char* n = a_ref ? a_ref->GetDisplayFullName() : nullptr;
		return n ? n : "";
	}

	bool IsPlayer(const RE::TESObjectREFR* a_ref) { return a_ref && a_ref->IsPlayerRef(); }

	void Send(std::string_view a_name, json a_data)
	{
		server::Broadcast({ { "type", "event" }, { "event", a_name }, { "data", std::move(a_data) } });
	}

	class Sinks final :
		public RE::BSTEventSink<RE::TESDeathEvent>,
		public RE::BSTEventSink<RE::TESHitEvent>,
		public RE::BSTEventSink<RE::TESEquipEvent>,
		public RE::BSTEventSink<RE::TESContainerChangedEvent>,
		public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		static Sinks* Get()
		{
			static Sinks instance;
			return &instance;
		}

		Ctrl ProcessEvent(const RE::TESDeathEvent* e, RE::BSTEventSource<RE::TESDeathEvent>*) override
		{
			if (e && e->dead) {
				if (auto dying = e->actorDying.get()) {
					game::NoteDeath(dying->GetFormID());
				}
				Send("death", { { "actor", Id(e->actorDying.get()) }, { "name", Name(e->actorDying.get()) }, { "killer", Id(e->actorKiller.get()) } });
			}
			return Ctrl::kContinue;
		}

		Ctrl ProcessEvent(const RE::TESHitEvent* e, RE::BSTEventSource<RE::TESHitEvent>*) override
		{
			// Only hits involving the player, to keep the stream manageable.
			if (e && (IsPlayer(e->target.get()) || IsPlayer(e->cause.get()))) {
				Send("hit", { { "target", Id(e->target.get()) }, { "targetName", Name(e->target.get()) },
								{ "attacker", Id(e->cause.get()) }, { "attackerName", Name(e->cause.get()) },
								{ "source", forms::FormIDString(e->source) } });
			}
			return Ctrl::kContinue;
		}

		Ctrl ProcessEvent(const RE::TESEquipEvent* e, RE::BSTEventSource<RE::TESEquipEvent>*) override
		{
			if (e && IsPlayer(e->actor.get())) {
				Send(e->equipped ? "equip" : "unequip", { { "actor", Id(e->actor.get()) }, { "item", forms::Describe(RE::TESForm::LookupByID(e->baseObject)) } });
			}
			return Ctrl::kContinue;
		}

		Ctrl ProcessEvent(const RE::TESContainerChangedEvent* e, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
		{
			constexpr RE::FormID player = 0x14;
			if (e && (e->oldContainer == player || e->newContainer == player)) {
				Send("inventory", { { "item", forms::Describe(RE::TESForm::LookupByID(e->baseObj)) },
									  { "count", e->newContainer == player ? e->itemCount : -e->itemCount },
									  { "from", forms::FormIDString(e->oldContainer) }, { "to", forms::FormIDString(e->newContainer) } });
			}
			return Ctrl::kContinue;
		}

		Ctrl ProcessEvent(const RE::MenuOpenCloseEvent* e, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (e) {
				Send("menu", { { "menu", e->menuName.c_str() }, { "open", e->opening } });
			}
			return Ctrl::kContinue;
		}
	};
}

namespace api
{
	void RegisterEventSinks()
	{
		auto sinks = Sinks::Get();
		if (auto holder = RE::ScriptEventSourceHolder::GetSingleton()) {
			holder->AddEventSink<RE::TESDeathEvent>(sinks);
			holder->AddEventSink<RE::TESHitEvent>(sinks);
			holder->AddEventSink<RE::TESEquipEvent>(sinks);
			holder->AddEventSink<RE::TESContainerChangedEvent>(sinks);
		}
		if (auto ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(sinks);
		}
		spdlog::info("Events: sinks registered");
	}
}
