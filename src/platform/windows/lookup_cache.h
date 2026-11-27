#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

struct Key;
class ProxyTelemetry;

class LookupCache
{
public:
	explicit LookupCache( ProxyTelemetry& telemetry ) : telemetry_( telemetry ) {}

	enum class Answer { None, PathNotFound, FileNotFound };
	enum class Origin { Mutation, CreatedDirectory, Watcher };

	struct Counters
	{
		std::atomic<uint64_t> learned, invalidations, volumeResets, listingsBuilt;
		std::atomic<size_t> missingCount, listingCount;
	};
	const Counters& Stats() const { return stats_; }
	uint64_t Generation() const { return generation_.load(); }
	void FenceUnknownMutation() { generation_.fetch_add( 1 ); }

	Answer CachedAnswer( const Key& key );
	void Learn( const Key& key, DWORD error );
	void OnNameAppeared( std::string_view key, Origin origin, uint64_t genBefore = 0 );
	void InvalidateVolume( int drive ); // negative: all volumes
	void BeginShutdown();

private:
	struct NameHash
	{
		using is_transparent = void;
		size_t operator()( std::string_view name ) const noexcept { return std::hash<std::string_view>{}( name ); }
	};
	using NameSet = std::unordered_set<std::string, NameHash, std::equal_to<>>;

	enum VolumeState { VolNone, VolStarting, VolArmed, VolFailed };
	struct Volume
	{
		std::atomic<VolumeState> state{ VolNone };
		HANDLE armed = nullptr;
		LookupCache* owner = nullptr;
		int drive = 0;
	};

	struct RecentAppearance
	{
		uint64_t generation;
		size_t parentHash;
	};
	static constexpr uint64_t kRecentAppearances = 256;

	size_t EraseMissingUnder( std::string_view prefix );
	size_t EraseListingsUnder( std::string_view prefix );
	void ClearListings();
	NameSet* FindListing( std::string_view dir );
	void SetListing( std::string_view dir, NameSet&& names );
	void UpdateCounts();
	bool NothingAppearedIn( std::string_view dir, uint64_t from, uint64_t to ) const;
	void OnVolumeEvent( int drive, const FILE_NOTIFY_INFORMATION* info );
	static DWORD WINAPI WatchThreadEntry( void* context );
	void WatchVolume( Volume& volume );
	bool EnsureVolumeWatched( int drive );
	bool DirIsCacheable( std::string_view dir, uint64_t generation );
	void LearnMissingDir( const Key& key );
	static bool ListDirectory( std::string_view dir, NameSet& names );
	void LearnListing( const Key& key );

	ProxyTelemetry& telemetry_;
	SRWLOCK lock_ = SRWLOCK_INIT;
	std::set<std::string, std::less<>> missing_;
	std::unordered_set<std::string_view, NameHash> missingIndex_; // views into missing_
	std::map<std::string, NameSet, std::less<>> listings_;
	std::unordered_map<std::string_view, NameSet*, NameHash> listingIndex_; // views and values into listings_
	size_t listedNames_ = 0;
	std::map<std::string, uint32_t, std::less<>> dirMisses_;
	std::map<std::string, bool, std::less<>> dirOk_;
	RecentAppearance recentAppearances_[kRecentAppearances]{};
	std::atomic<uint64_t> generation_{ 1 }; // zero marks an unwritten appearance
	Counters stats_{};
	std::atomic<bool> exiting_{ false };

	SRWLOCK volumeLock_ = SRWLOCK_INIT;
	Volume volumes_[26];
};
