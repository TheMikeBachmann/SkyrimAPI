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

	// Death times, recorded by the death event sink. Deleting an actor while its
	// death animation / ragdoll is still running crashes the game, so DELETE
	// checks these. Thread safe.
	void NoteDeath(RE::FormID a_id);
	// Seconds since a_id died, if it died recently (within the last few minutes).
	std::optional<float> SecondsSinceDeath(RE::FormID a_id);

	// Heartbeat: a background thread queues a tiny task every second; the game
	// runs it on its main thread, recording when it last did. Skyrim stops its
	// main loop while it is in the background (alt-tabbed) unless bAlwaysActive=1
	// is set, and then no request can run. These let /status say so without
	// waiting on the game.
	void StartHeartbeat();
	// Milliseconds since the game's main loop last ran a task; -1 before the first.
	std::int64_t MsSinceLastUpdate();
	bool         LastSeenPaused();
}
