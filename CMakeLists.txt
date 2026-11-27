# filesystem_stdio.dll proxy: a local fix for the native filesystem's missing lookup cache (sbox-public #12042).
# It stands in for game/bin/win64/filesystem_stdio.dll, forwards every export to the renamed original
# (filesystem_stdio_original.dll) and patches the original's imports so lookups under directories known not to exist
# fail without touching the disk. Build and install with build.bat; uninstall.bat puts the original back.
cmake_minimum_required(VERSION 3.24)
project(SboxFilesystemProxy LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Select the backend at build time; no Win32 headers or toolchain requirements belong here.
if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
	include(src/platform/windows/sources.cmake)
else()
	message(FATAL_ERROR "No filesystem proxy backend for ${CMAKE_SYSTEM_NAME}. See README.md for porting boundaries.")
endif()
