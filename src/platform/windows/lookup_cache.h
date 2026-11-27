#pragma once

#include "negative_cache.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string_view>

struct Key;
class ProxyTelemetry;

class LookupCache
{
public:
#if SBOX_PROXY_LOGS
	explicit LookupCache( ProxyTelemetry& telemetry ) : telemetry_( telemetry ) {}
#else
	uint64_t FastMisses() const { return fastMisses_.load( std::memory_order_relaxed ); }
#endif

	using Answer = NegativeCache::Answer;
	enum class Origin { Mutation, CreatedDirectory, Watcher };

	const NegativeCache::Counters& Stats() const { return cache_.Stats(); }
	uint64_t Generation() const { return cache_.Generation(); }
	void FenceUnknownMutation() { cache_.FenceUnknownMutation(); }

	Answer CachedAnswer( const Key& key );
	void Learn( const Key& key, DWORD error );
	void OnNameAppeared( std::string_view key, Origin origin, uint64_t genBefore = 0 );
	void InvalidateVolume( int drive ); // negative: all volumes
	void BeginShutdown();

private:
	using NameSet = NegativeCache::Names;

	enum VolumeState { VolNone, VolStarting, VolArmed, VolFailed };
	struct Volume
	{
		std::atomic<VolumeState> state{ VolNone };
		HANDLE armed = nullptr;
		LookupCache* owner = nullptr;
		int drive = 0;
	};

	void OnVolumeEvent( int drive, const FILE_NOTIFY_INFORMATION* info );
	static DWORD WINAPI WatchThreadEntry( void* context );
	void WatchVolume( Volume& volume );
	bool EnsureVolumeWatched( int drive );
	bool DirIsCacheable( std::string_view dir, uint64_t generation );
	void LearnMissingDir( const Key& key );
	static bool ListDirectory( std::string_view dir, NameSet& names );
	void LearnListing( const Key& key );

#if SBOX_PROXY_LOGS
	ProxyTelemetry& telemetry_;
#else
	std::atomic<uint64_t> fastMisses_{};
#endif
	SRWLOCK lock_ = SRWLOCK_INIT;
	NegativeCache cache_{ '\\' };
	std::atomic<bool> exiting_{ false };

	SRWLOCK volumeLock_ = SRWLOCK_INIT;
	Volume volumes_[26];
};
