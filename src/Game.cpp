#include "Game.h"

#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace game
{
	std::atomic_bool g_inWorld{ false };
	std::atomic_bool g_dataLoaded{ false };

	std::string ExecuteConsole(std::string_view a_command, RE::TESObjectREFR* a_target)
	{
		auto factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
		auto script = factory ? factory->Create() : nullptr;
		if (!script) {
			throw std::runtime_error("could not create console script object");
		}

		auto        log = RE::ConsoleLog::GetSingleton();
		std::size_t before = 0;
		if (log && log->buffer.c_str()) {
			before = std::strlen(log->buffer.c_str());
		}

		script->SetCommand(a_command);
		script->CompileAndRun(a_target);
		delete script;

		std::string output;
		if (log && log->buffer.c_str()) {
			std::string_view all = log->buffer.c_str();
			if (all.size() > before) {
				output = all.substr(before);
			}
		}
		return output;
	}

	namespace
	{
		using Clock = std::chrono::steady_clock;
		std::mutex                                     g_deathLock;
		std::unordered_map<RE::FormID, Clock::time_point> g_deaths;
		constexpr auto                                 kForgetDeathsAfter = 5min;
	}

	void NoteDeath(RE::FormID a_id)
	{
		std::scoped_lock l{ g_deathLock };
		const auto       now = Clock::now();
		std::erase_if(g_deaths, [&](const auto& kv) { return now - kv.second > kForgetDeathsAfter; });
		g_deaths[a_id] = now;
	}

	std::optional<float> SecondsSinceDeath(RE::FormID a_id)
	{
		std::scoped_lock l{ g_deathLock };
		auto             it = g_deaths.find(a_id);
		if (it == g_deaths.end()) {
			return std::nullopt;
		}
		return std::chrono::duration<float>(Clock::now() - it->second).count();
	}

	RE::NiPoint3 PointInFront(RE::TESObjectREFR* a_ref, float a_distance)
	{
		auto       pos = a_ref->GetPosition();
		const auto angle = a_ref->GetAngleZ();
		pos.x += a_distance * std::sin(angle);
		pos.y += a_distance * std::cos(angle);
		return pos;
	}
}
