#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

// The backend normalizes paths and serializes updates with its watcher. This class performs no I/O.
// Only Stats(), MayHaveAnswers(), Generation() and FenceUnknownMutation() can be used without that lock.
class NegativeCache
{
	struct NameHash
	{
		using is_transparent = void;
		std::size_t operator()( std::string_view name ) const noexcept { return std::hash<std::string_view>{}( name ); }
	};

public:
	enum class Answer { None, PathNotFound, FileNotFound };
	using Names = std::unordered_set<std::string, NameHash, std::equal_to<>>;

	struct Counters
	{
		std::atomic<uint64_t> learned{}, invalidations{}, volumeResets{}, listingsBuilt{};
		std::atomic<std::size_t> missingCount{}, listingCount{};
	};

	explicit NegativeCache( char separator ) : separator_( separator ) {}
	const Counters& Stats() const { return stats_; }
	bool MayHaveAnswers() const
	{
		return stats_.missingCount.load( std::memory_order_relaxed ) != 0 ||
			stats_.listingCount.load( std::memory_order_relaxed ) != 0;
	}
	uint64_t Generation() const { return generation_.load(); }
	void FenceUnknownMutation() { generation_.fetch_add( 1 ); }

	// Prefix ends identify directories below the volume root, outermost first. An empty leaf is not cacheable.
	Answer Lookup( std::string_view path, std::span<const int> prefixEnds, std::string_view leaf ) const;
	void RecordMissingDirectory( std::string_view dir );
	bool NeedsListing( std::string_view dir );
	void RecordListing( std::string_view dir, Names&& names );
	void SkipListing( std::string_view dir );
	std::optional<bool> DirectoryVerdict( std::string_view dir ) const;
	void RecordDirectoryVerdict( std::string_view dir, bool cacheable );
	void OnNameAppeared( std::string_view key, std::optional<uint64_t> createdAt = std::nullopt );
	void Invalidate( std::string_view prefix ); // empty means all volumes

private:
	struct RecentAppearance
	{
		uint64_t generation;
		std::size_t parentHash;
	};
	static constexpr std::size_t RecentLimit = 256;

	void ClearListings();
	std::size_t EraseSubtree( std::string_view prefix );
	Names* FindListing( std::string_view dir ) const;
	void SetListing( std::string_view dir, Names&& names );
	void UpdateCounts();
	bool NothingAppearedIn( std::string_view dir, uint64_t from, uint64_t to ) const;

	const char separator_;
	std::set<std::string, std::less<>> missing_;
	std::unordered_set<std::string_view, NameHash> missingIndex_; // views into missing_
	std::map<std::string, Names, std::less<>> listings_;
	std::unordered_map<std::string_view, Names*, NameHash> listingIndex_; // views and values into listings_
	std::size_t listedNames_ = 0;
	std::map<std::string, uint32_t, std::less<>> dirMisses_;
	std::map<std::string, bool, std::less<>> dirOk_;
	RecentAppearance recentAppearances_[RecentLimit]{};
	std::atomic<uint64_t> generation_{ 1 }; // zero marks an unwritten appearance
	Counters stats_;
};
