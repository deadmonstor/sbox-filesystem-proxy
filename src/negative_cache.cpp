#include "negative_cache.h"
#include "path_tree.h"

#include <limits>
#include <tuple>
#include <utility>

namespace
{
	constexpr std::size_t MaxMissing = 200000;
	constexpr std::size_t MaxVerdicts = 50000;
	constexpr std::size_t MaxListedNames = 2000000;
	constexpr uint32_t ListAfterMisses = 2;
	constexpr uint32_t Unlistable = std::numeric_limits<uint32_t>::max();
}

NegativeCache::Answer NegativeCache::Lookup( std::string_view path, std::span<const int> prefixEnds,
	std::string_view leaf ) const
{
	if ( prefixEnds.empty() ) return Answer::None;
	const bool hasMissing = !missingIndex_.empty();
	const bool hasListings = !listingIndex_.empty();
	for ( std::size_t i = prefixEnds.size(); i > 0; --i )
	{
		const auto dir = path.substr( 0, prefixEnds[i - 1] );
		if ( hasMissing && missingIndex_.contains( dir ) ) return Answer::PathNotFound;
		if ( hasListings && i > 1 )
		{
			const auto parent = path.substr( 0, prefixEnds[i - 2] );
			const auto* names = FindListing( parent );
			if ( names && !names->contains( dir.substr( parent.size() + 1 ) ) ) return Answer::PathNotFound;
		}
	}
	if ( hasListings && !leaf.empty() )
	{
		const auto* names = FindListing( path );
		if ( names && !names->contains( leaf ) ) return Answer::FileNotFound;
	}
	return Answer::None;
}

void NegativeCache::RecordMissingDirectory( std::string_view dir )
{
	if ( missing_.size() >= MaxMissing )
	{
		missingIndex_.clear();
		missing_.clear();
	}
	const auto [entry, added] = missing_.emplace( dir );
	if ( added )
	{
		missingIndex_.insert( *entry );
		stats_.learned.fetch_add( 1, std::memory_order_relaxed );
	}
	UpdateCounts();
}

bool NegativeCache::NeedsListing( std::string_view dir )
{
	if ( FindListing( dir ) ) return false;
	auto entry = dirMisses_.find( dir );
	if ( entry == dirMisses_.end() )
	{
		if ( dirMisses_.size() >= MaxVerdicts ) dirMisses_.clear();
		entry = dirMisses_.try_emplace( std::string( dir ), 0 ).first;
	}
	return entry->second != Unlistable && ++entry->second >= ListAfterMisses;
}

void NegativeCache::RecordListing( std::string_view dir, Names&& names )
{
	SetListing( dir, std::move( names ) );
	stats_.listingsBuilt.fetch_add( 1, std::memory_order_relaxed );
	UpdateCounts();
}

void NegativeCache::SkipListing( std::string_view dir )
{
	if ( auto entry = dirMisses_.find( dir ); entry != dirMisses_.end() ) entry->second = Unlistable;
}

std::optional<bool> NegativeCache::DirectoryVerdict( std::string_view dir ) const
{
	const auto entry = dirOk_.find( dir );
	return entry == dirOk_.end() ? std::nullopt : std::optional( entry->second );
}

void NegativeCache::RecordDirectoryVerdict( std::string_view dir, bool cacheable )
{
	if ( dirOk_.size() >= MaxVerdicts ) dirOk_.clear();
	dirOk_.try_emplace( std::string( dir ), cacheable );
}

void NegativeCache::OnNameAppeared( std::string_view key, std::optional<uint64_t> createdAt )
{
	const auto previous = generation_.fetch_add( 1 );
	const auto separator = key.rfind( separator_ );
	const auto parent = separator == std::string_view::npos ? std::string_view{} : key.substr( 0, separator ? separator : 1 );
	const auto leaf = key.substr( separator == std::string_view::npos ? 0 : separator + 1 );
	recentAppearances_[previous % RecentLimit] = { previous, NameHash{}( parent ) };

	const auto erased = EraseSubtree( key );
	if ( auto* names = FindListing( parent ); names && names->emplace( leaf ).second ) ++listedNames_;
	if ( createdAt && NothingAppearedIn( key, *createdAt, previous ) )
	{
		if ( dirOk_.size() >= MaxVerdicts ) dirOk_.clear();
		if ( DirectoryVerdict( parent ).value_or( false ) )
		{
			dirOk_.try_emplace( std::string( key ), true );
			SetListing( key, Names{} );
		}
	}
	UpdateCounts();
	if ( erased ) stats_.invalidations.fetch_add( 1, std::memory_order_relaxed );
}

void NegativeCache::Invalidate( std::string_view prefix )
{
	generation_.fetch_add( 1 );
	if ( prefix.empty() )
	{
		missingIndex_.clear();
		missing_.clear();
		ClearListings();
		dirOk_.clear();
		dirMisses_.clear();
	}
	else
	{
		EraseSubtree( prefix );
	}
	UpdateCounts();
	stats_.volumeResets.fetch_add( 1, std::memory_order_relaxed );
}

void NegativeCache::ClearListings()
{
	listingIndex_.clear();
	listings_.clear();
	listedNames_ = 0;
}

std::size_t NegativeCache::EraseSubtree( std::string_view prefix )
{
	const auto missing = PathTree::Erase( missing_, prefix, separator_, [this]( const auto& key ) { missingIndex_.erase( key ); } );
	const auto listings = PathTree::Erase( listings_, prefix, separator_, [this]( const auto& entry ) {
		listedNames_ -= entry.second.size();
		listingIndex_.erase( entry.first );
	} );
	PathTree::Erase( dirOk_, prefix, separator_ );
	PathTree::Erase( dirMisses_, prefix, separator_ );
	return missing + listings;
}

NegativeCache::Names* NegativeCache::FindListing( std::string_view dir ) const
{
	const auto entry = listingIndex_.find( dir );
	return entry == listingIndex_.end() ? nullptr : entry->second;
}

void NegativeCache::SetListing( std::string_view dir, Names&& names )
{
	if ( listedNames_ + names.size() > MaxListedNames || listings_.size() >= MaxVerdicts ) ClearListings();
	auto entry = listings_.lower_bound( dir );
	if ( entry == listings_.end() || entry->first != dir )
	{
		entry = listings_.emplace_hint( entry, std::piecewise_construct, std::forward_as_tuple( dir ),
			std::forward_as_tuple( std::move( names ) ) );
	}
	else
	{
		listedNames_ -= entry->second.size();
		entry->second = std::move( names );
	}
	listedNames_ += entry->second.size();
	listingIndex_.try_emplace( entry->first, &entry->second );
}

void NegativeCache::UpdateCounts()
{
	stats_.missingCount.store( missing_.size(), std::memory_order_relaxed );
	stats_.listingCount.store( listings_.size(), std::memory_order_relaxed );
}

bool NegativeCache::NothingAppearedIn( std::string_view dir, uint64_t from, uint64_t to ) const
{
	if ( to - from > RecentLimit ) return false;
	const auto hash = NameHash{}( dir );
	for ( uint64_t generation = from; generation < to; ++generation )
	{
		const auto& entry = recentAppearances_[generation % RecentLimit];
		if ( entry.generation != generation || entry.parentHash == hash ) return false;
	}
	return true;
}
