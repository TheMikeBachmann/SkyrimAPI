#include "Api.h"

#include <spdlog/spdlog.h>

#include <filesystem>
#include <fstream>

namespace server
{
	namespace
	{
		// The game's working directory is the install folder.
		const std::filesystem::path kConfigPath{ "Data/SKSE/Plugins/SkyrimAPI.json" };

		Config g_config;
	}

	Config LoadConfig()
	{
		nlohmann::json j = nlohmann::json::object();
		if (std::ifstream in{ kConfigPath }) {
			try {
				j = nlohmann::json::parse(in, nullptr, true, true);
			} catch (const std::exception& e) {
				spdlog::error("Config: failed to parse {}: {}", kConfigPath.string(), e.what());
				j = nlohmann::json::object();
			}
		} else {
			spdlog::warn("Config: {} not found, using defaults", kConfigPath.string());
		}

		Config c;
		c.bindAddress = j.value("bindAddress", c.bindAddress);
		c.port = j.value("port", c.port);
		c.allowConsole = j.value("allowConsole", c.allowConsole);
		c.taskTimeoutMs = j.value("taskTimeoutMs", c.taskTimeoutMs);

		g_config = c;
		return c;
	}

	const Config& GetConfig() { return g_config; }
}
