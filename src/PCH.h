#pragma once

// Precompiled header for the game-side translation units (CommonLib + JSON).
// Network/config sources skip this PCH; see CMakeLists.txt.
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <future>
#include <optional>
#include <string>
#include <string_view>

// <windows.h> leaks in through dependencies; its A/W macros clash with CommonLib names.
#undef GetObject

using namespace std::literals;
using json = nlohmann::json;

namespace logger = SKSE::log;
