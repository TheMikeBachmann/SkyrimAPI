#include "Game.h"

#include <cmath>
#include <cstring>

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

	RE::NiPoint3 PointInFront(RE::TESObjectREFR* a_ref, float a_distance)
	{
		auto       pos = a_ref->GetPosition();
		const auto angle = a_ref->GetAngleZ();
		pos.x += a_distance * std::sin(angle);
		pos.y += a_distance * std::cos(angle);
		return pos;
	}
}
