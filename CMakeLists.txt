cmake_minimum_required(VERSION 3.24)
project(SboxFilesystemProxy LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
	include(src/platform/windows/sources.cmake)
else()
	message(FATAL_ERROR "No filesystem proxy backend for ${CMAKE_SYSTEM_NAME}. See README.md for porting boundaries.")
endif()
