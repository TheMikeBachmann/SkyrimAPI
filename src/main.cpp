#include "Api.h"
#include "Game.h"

namespace
{
	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kDataLoaded:
			game::g_dataLoaded = true;
			game::StartHeartbeat();
			api::RegisterEventSinks();
			server::Broadcast({ { "type", "event" }, { "event", "dataLoaded" }, { "data", json::object() } });
			break;
		case SKSE::MessagingInterface::kPreLoadGame:
			game::g_inWorld = false;
			break;
		case SKSE::MessagingInterface::kPostLoadGame:
		case SKSE::MessagingInterface::kNewGame:
			game::g_inWorld = true;
			server::Broadcast({ { "type", "event" }, { "event", "gameLoaded" }, { "data", json::object() } });
			break;
		default:
			break;
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse, { .log = true, .logName = "SkyrimAPI" });
	// Flush every line so the log shows the last request before a crash.
	spdlog::default_logger()->flush_on(spdlog::level::info);

	spdlog::info("SkyrimAPI 0.1.0 loading on Skyrim {}", REL::Module::get().version().string());

	if (!SKSE::GetMessagingInterface()->RegisterListener(OnMessage)) {
		spdlog::critical("could not register SKSE message listener");
		return false;
	}

	const auto& cfg = server::LoadConfig();
	try {
		server::Start();
	} catch (const std::exception& e) {
		spdlog::critical("failed to start server on {}:{}: {}", cfg.bindAddress, cfg.port, e.what());
		return false;
	}
	return true;
}
