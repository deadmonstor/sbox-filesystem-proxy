#pragma once

#include <cstdint>

// Layout of the SboxFsProxy_GetStats export; shared by the DLL and the benchmark.
struct SboxFsProxyStats
{
	uint64_t fastMisses;
	uint64_t learned;
	uint64_t invalidations;
	uint64_t volumeResets;
	uint64_t entries;
	uint32_t enabled;
	uint32_t hooksInstalled;
	uint64_t listings;
};

namespace HookMask
{
	inline constexpr uint32_t Stat = 1u << 0;
	inline constexpr uint32_t Open = 1u << 1;
	inline constexpr uint32_t Fopen = 1u << 2;
	inline constexpr uint32_t Find = 1u << 3;
	inline constexpr uint32_t Mutation = 1u << 4;
	inline constexpr uint32_t Lookups = Stat | Open | Fopen | Find;
}
