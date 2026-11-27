if(NOT MSVC OR NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
	message(FATAL_ERROR "The Windows backend needs the MSVC x64 toolchain")
endif()
enable_language(ASM_MASM RC)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

include(FetchContent)
FetchContent_Declare(minhook
	GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
	GIT_TAG v1.3.4
	GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(minhook)

option(SBOX_PROXY_LOGS "Compile in logs, snapshots, and per-lookup timing" OFF)

add_library(filesystem_proxy SHARED
	src/negative_cache.cpp
	${CMAKE_CURRENT_LIST_DIR}/proxy.cpp
	${CMAKE_CURRENT_LIST_DIR}/filesystem_hooks.cpp
	${CMAKE_CURRENT_LIST_DIR}/lookup_cache.cpp
	${CMAKE_CURRENT_LIST_DIR}/thunks.asm
	${CMAKE_CURRENT_LIST_DIR}/exports.def
	${CMAKE_CURRENT_LIST_DIR}/version.rc)
if(SBOX_PROXY_LOGS)
	target_sources(filesystem_proxy PRIVATE src/lookup_metrics.cpp ${CMAKE_CURRENT_LIST_DIR}/proxy_telemetry.cpp)
endif()
set_target_properties(filesystem_proxy PROPERTIES OUTPUT_NAME filesystem_stdio)
target_include_directories(filesystem_proxy PRIVATE src)
target_link_libraries(filesystem_proxy PRIVATE minhook)
target_compile_definitions(filesystem_proxy PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX SBOX_PROXY_LOGS=$<BOOL:${SBOX_PROXY_LOGS}>)
target_compile_options(filesystem_proxy PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive->)

# The current integration benchmark calls the Windows engine's native interfaces.
add_executable(fsproxy_bench test/fsproxy_bench.cpp)
target_include_directories(fsproxy_bench PRIVATE src)
target_compile_definitions(fsproxy_bench PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(fsproxy_bench PRIVATE /W4 /permissive-)

enable_testing()
add_executable(fsproxy_path_key_tests test/path_key_tests.cpp)
target_include_directories(fsproxy_path_key_tests PRIVATE src)
target_compile_options(fsproxy_path_key_tests PRIVATE /W4 /permissive-)
add_test(NAME fsproxy_path_key COMMAND fsproxy_path_key_tests)
