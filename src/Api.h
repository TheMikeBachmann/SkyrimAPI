#pragma once

// Boundary between the network layer (Crow, <windows.h>) and the game layer
// (CommonLib). Only standard library + nlohmann::json types cross it.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>

namespace api
{
	struct Response
	{
		int            status{ 200 };
		nlohmann::json body;
	};

	// Implemented in Routes.cpp. Called from network threads; marshals the
	// work onto the game's main thread and blocks until it finishes.
	Response Dispatch(const std::string& a_method, const std::string& a_path,
		const nlohmann::json& a_query, const nlohmann::json& a_body);

	// Implemented in Events.cpp. Called once, after data has loaded.
	void RegisterEventSinks();
}

namespace server
{
	struct Config
	{
		std::string   bindAddress{ "0.0.0.0" };
		std::uint16_t port{ 8790 };
		std::string   token;
		bool          allowConsole{ true };
		int           taskTimeoutMs{ 10000 };
	};

	// Implemented in Config.cpp.
	Config LoadConfig();
	const Config& GetConfig();

	// Implemented in Server.cpp.
	void Start();
	void Stop();
	// Thread safe. Sends {"type":"event", ...} to every authenticated WebSocket client.
	void Broadcast(const nlohmann::json& a_event);
}
