# Linux-host cross build: dependencies compiled with clang-cl against an xwin sysroot.
set(VCPKG_TARGET_ARCHITECTURE x64)
# Static CRT: Proton prefixes often ship a 2016 msvcp140.dll, and code built
# with current STL headers crashes on it (e.g. std::mutex). Linking the CRT
# into the DLL removes the dependency entirely.
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
# Plugins only ship release builds.
set(VCPKG_BUILD_TYPE release)
set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/../../extern/CommonLibSSE-NG/cmake/toolchain-linux-clangcl.cmake")

# The chainloaded clang-cl toolchain bypasses vcpkg's own CRT flag handling, so
# pass the runtime choice to every port's CMake configure explicitly.
set(VCPKG_CMAKE_CONFIGURE_OPTIONS
	"-DCMAKE_POLICY_DEFAULT_CMP0091=NEW"
	"-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded"
)
