#include "Api.h"

#include <spdlog/spdlog.h>

#include <filesystem>
#include <fstream>
#include <random>

namespace server
{
	namespace
	{
		// The game's working directory is the install folder.
		const std::filesystem::path kConfigPath{ "Data/SKSE/Plugins/SkyrimAPI.json" };

		Config g_config;

		std::string GenerateToken()
		{
			static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
			std::random_device rd;
			std::uniform_int_distribution<std::size_t> dist(0, sizeof(kAlphabet) - 2);
			std::string token(32, '\0');
			for (auto& c : token) {
				c = kAlphabet[dist(rd)];
			}
			return token;
		}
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
		c.token = j.value("token", c.token);
		c.allowConsole = j.value("allowConsole", c.allowConsole);
		c.taskTimeoutMs = j.value("taskTimeoutMs", c.taskTimeoutMs);

		if (c.token.empty()) {
			// Never run unauthenticated: generate a token and persist it so the
			// user can copy it into their client.
			c.token = GenerateToken();
			j["bindAddress"] = c.bindAddress;
			j["port"] = c.port;
			j["token"] = c.token;
			j["allowConsole"] = c.allowConsole;
			j["taskTimeoutMs"] = c.taskTimeoutMs;
			std::error_code ec;
			std::filesystem::create_directories(kConfigPath.parent_path(), ec);
			if (std::ofstream out{ kConfigPath }) {
				out << j.dump(2) << '\n';
				spdlog::info("Config: generated a new API token and saved it to {}", kConfigPath.string());
			} else {
				spdlog::error("Config: could not write {}; token is only valid this session: {}", kConfigPath.string(), c.token);
			}
		}

		g_config = c;
		return c;
	}

	const Config& GetConfig() { return g_config; }
}
