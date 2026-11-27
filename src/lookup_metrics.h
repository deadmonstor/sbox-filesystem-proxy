#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

class LookupMetrics
{
public:
	enum Kind { KindStat, KindOpen, KindFopen, KindFind, KindCount };
	enum Outcome { OutCache, OutFound, OutFileNotFound, OutPathNotFound, OutOther, OutUnkeyed, OutWrite, OutcomeCount };
	enum class ReportType { Snapshot, Exit };
	using KindNames = std::array<const char*, KindCount>;

	struct LineSink
	{
		void* context;
		void ( *append )( void*, std::string_view );
		void operator()( std::string_view line ) const { append( context, line ); }
	};

	struct CacheTotals
	{
		uint64_t learned;
		std::size_t missingCount;
		uint64_t listingsBuilt;
		std::size_t listingCount;
		uint64_t invalidations;
		uint64_t volumeResets;
	};

	void Record( Kind kind, Outcome outcome, uint64_t ticks, int64_t second )
	{
		lookups_.fetch_add( 1, std::memory_order_relaxed );
		lookupTicks_.fetch_add( ticks, std::memory_order_relaxed );
		auto& counters = outcomes_[kind][outcome];
		counters.count.fetch_add( 1, std::memory_order_relaxed );
		counters.ticks.fetch_add( ticks, std::memory_order_relaxed );
		if ( second >= 0 && second < TimelineSeconds ) timeline_[second].fetch_add( 1, std::memory_order_relaxed );
	}

	uint64_t Lookups() const { return lookups_.load( std::memory_order_relaxed ); }
	uint64_t FastMisses() const;
	void WriteBreakdown( const KindNames& names, double msPerTick, LineSink write ) const;
	void WriteSummary( ReportType type, uint64_t lookups, double msPerTick, const CacheTotals& cache, LineSink write ) const;

private:
	struct OutcomeCounters { std::atomic<uint64_t> count{}, ticks{}; };
	static constexpr int TimelineSeconds = 120;

	std::atomic<uint64_t> lookups_{}, lookupTicks_{};
	std::atomic<uint32_t> timeline_[TimelineSeconds]{};
	OutcomeCounters outcomes_[KindCount][OutcomeCount]{};
};
