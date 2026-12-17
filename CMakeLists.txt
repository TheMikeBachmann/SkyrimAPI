cmake_minimum_required(VERSION 3.25)

project(
	SkyrimAPI
	VERSION 0.1.0
	LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION OFF)

if("${PROJECT_SOURCE_DIR}" STREQUAL "${PROJECT_BINARY_DIR}")
	message(FATAL_ERROR "in-source builds are not allowed")
endif()

# CommonLibSSE-NG (pinned submodule). Build for every runtime: required for the
# prebuilt bundle CI auto-fetches, and harmless otherwise.
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(COMMONLIB_ENABLE_IPO OFF CACHE BOOL "" FORCE)
add_subdirectory(extern/CommonLibSSE-NG commonlib EXCLUDE_FROM_ALL)
# Only the prebuilt path includes the plugin helper; include it for source builds too.
if(NOT COMMAND add_commonlibsse_plugin)
	include(extern/CommonLibSSE-NG/cmake/CommonLibSSE.cmake)
endif()

find_package(nlohmann_json CONFIG REQUIRED)
find_package(Crow CONFIG REQUIRED)

# Test web page, compiled into the DLL and served at "/".
set(WEBUI_HEADER "${CMAKE_BINARY_DIR}/generated/WebUi.h")
add_custom_command(
	OUTPUT "${WEBUI_HEADER}"
	COMMAND ${CMAKE_COMMAND} -DIN=${PROJECT_SOURCE_DIR}/web/index.html -DOUT=${WEBUI_HEADER} -DNAME=kIndexHtml -P ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
	DEPENDS "${PROJECT_SOURCE_DIR}/web/index.html" "${PROJECT_SOURCE_DIR}/cmake/embed.cmake"
	COMMENT "Embedding web/index.html"
	VERBATIM
)

set(GAME_SOURCES
	src/main.cpp
	src/Game.cpp
	src/Forms.cpp
	src/Routes.cpp
	src/Suggest.cpp
	src/Items.cpp
	src/Catalog.cpp
	src/Events.cpp
)

# These files use Crow/asio, which pull in <windows.h>; they must stay free of
# CommonLib headers (and its PCH), whose WinAPI declarations clash with it.
set(NET_SOURCES
	src/Server.cpp
	src/Config.cpp
	${WEBUI_HEADER}
)

add_commonlibsse_plugin(
	${PROJECT_NAME}
	NAME "SkyrimAPI"
	AUTHOR "TheMikeBachmann"
	VERSION ${PROJECT_VERSION}
	SOURCES ${GAME_SOURCES} ${NET_SOURCES}
)

target_include_directories(${PROJECT_NAME} PRIVATE src "${CMAKE_BINARY_DIR}/generated")
target_precompile_headers(${PROJECT_NAME} PRIVATE src/PCH.h)
set_source_files_properties(${NET_SOURCES} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

target_compile_definitions(${PROJECT_NAME} PRIVATE
	_WIN32_WINNT=0x0A00
	NOMINMAX
	WIN32_LEAN_AND_MEAN
	CROW_DISABLE_STATIC_DIR
)

target_link_libraries(${PROJECT_NAME} PRIVATE
	nlohmann_json::nlohmann_json
	Crow::Crow
	ws2_32
	mswsock
)

# Package the plugin + default config in the Data/ layout mod managers expect.
set(PACKAGE_DIR "${CMAKE_BINARY_DIR}/package/Data/SKSE/Plugins")
add_custom_command(
	TARGET ${PROJECT_NAME} POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "${PACKAGE_DIR}"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:${PROJECT_NAME}>" "${PACKAGE_DIR}/"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PROJECT_SOURCE_DIR}/dist/SkyrimAPI.json" "${PACKAGE_DIR}/"
	VERBATIM
)
