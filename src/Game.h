#pragma once

namespace game
{
	// True once a save has been loaded or a new game started (the player exists in the world).
	extern std::atomic_bool g_inWorld;
	extern std::atomic_bool g_dataLoaded;

	// Compiles and runs a console command, optionally with a selected reference
	// (like clicking an object in the console). Returns any text it printed.
	std::string ExecuteConsole(std::string_view a_command, RE::TESObjectREFR* a_target = nullptr);

	// Point a_distance units in front of a_ref, at its height.
	RE::NiPoint3 PointInFront(RE::TESObjectREFR* a_ref, float a_distance);
}
