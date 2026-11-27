# filesystem_stdio.dll proxy: a local fix for the native filesystem's missing lookup cache (sbox-public #12042).
# It stands in for game/bin/win64/filesystem_stdio.dll, forwards every export to the renamed original
# (filesystem_stdio_original.dll) and patches the original's imports so lookups under directories known not to exist
# fail without touching the disk. Build and install with build.bat; uninstall.bat puts the original back.
cmake_minimum_required(VERSION 3.24)
project(SboxFilesystemProxy LANGUAGES CXX ASM_MASM RC)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Windows" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
	message(FATAL_ERROR "The filesystem proxy is Windows x64 only")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

include(FetchContent)
FetchContent_Declare(minhook
	GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
	GIT_TAG v1.3.4
	GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(minhook)

add_library(filesystem_proxy SHARED src/proxy.cpp src/lookup_cache.cpp src/thunks.asm src/exports.def src/version.rc)
set_target_properties(filesystem_proxy PROPERTIES OUTPUT_NAME filesystem_stdio)
target_link_libraries(filesystem_proxy PRIVATE minhook)
target_compile_definitions(filesystem_proxy PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(filesystem_proxy PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive->)

# Drives the real filesystem through its interfaces: correctness checks plus FileExists timings.
add_executable(fsproxy_bench test/fsproxy_bench.cpp)
target_compile_definitions(fsproxy_bench PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(fsproxy_bench PRIVATE /W4 /permissive-)
