#include "lookup_metrics.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <iterator>

namespace
{
	constexpr const char* OutcomeNames[]{ "cache", "found", "file-not-found", "path-not-found", "other", "not-keyable", "write" };
	static_assert( std::size( OutcomeNames ) == LookupMetrics::OutcomeCount );

	template <std::size_t Size, typename... Args>
	std::size_t Append( char ( &line )[Size], std::size_t length, const char* format, Args... args )
	{
		const auto remaining = Size - length;
		const int written = std::snprintf( line + length, remaining, format, args... );
		return written > 0 ? length + std::min( static_cast<std::size_t>( written ), remaining - 1 ) : length;
	}
}

uint64_t LookupMetrics::FastMisses() const
{
	uint64_t total = 0;
	for ( const auto& kind : outcomes_ ) total += kind[OutCache].count.load( std::memory_order_relaxed );
	return total;
}

void LookupMetrics::WriteBreakdown( const KindNames& names, double msPerTick, LineSink write ) const
{
	char line[2048];
	int last = -1;
	for ( int i = 0; i < TimelineSeconds; ++i )
		if ( timeline_[i].load( std::memory_order_relaxed ) ) last = i;
	auto length = Append( line, 0, "lookups per second since process start:");
	if ( last < 0 ) length = Append( line, length, " (none)" );
	for ( int i = 0; i <= last; ++i )
		length = Append( line, length, " %" PRIu32, timeline_[i].load( std::memory_order_relaxed ) );
	write( { line, length } );

	for ( int kind = 0; kind < KindCount; ++kind )
	{
		length = 0;
		for ( int outcome = 0; outcome < OutcomeCount; ++outcome )
		{
			const auto& counters = outcomes_[kind][outcome];
			const auto count = counters.count.load( std::memory_order_relaxed );
			if ( !count ) continue;
			if ( !length ) length = Append( line, 0, "%s:", names[kind] );
			length = Append( line, length, "  %s %" PRIu64 " (%.1f ms)", OutcomeNames[outcome], count,
				static_cast<double>( counters.ticks.load( std::memory_order_relaxed ) ) * msPerTick );
		}
		if ( length ) write( { line, length } );
	}
}

void LookupMetrics::WriteSummary( ReportType type, uint64_t lookups, double msPerTick, const CacheTotals& cache,
	LineSink write ) const
{
	char line[512];
	const auto duration = static_cast<double>( lookupTicks_.load( std::memory_order_relaxed ) ) * msPerTick;
	const auto hits = FastMisses();
	if ( type == ReportType::Snapshot )
	{
		const auto length = Append( line, 0, "total: %" PRIu64 " lookups taking %.1f ms, %" PRIu64 " answered from the cache",
			lookups, duration, hits );
		write( { line, length } );
	}

	const auto prefix = type == ReportType::Exit
		? Append( line, 0, "exit: %" PRIu64 " lookups taking %.1f ms; %" PRIu64 " answered from the cache, ", lookups, duration, hits )
		: Append( line, 0, "cache: " );
	const auto length = Append( line, prefix, "%" PRIu64 " missing directories learned (%zu cached), %" PRIu64
		" directories listed (%zu cached), %" PRIu64 " invalidations, %" PRIu64 " volume resets", cache.learned, cache.missingCount,
		cache.listingsBuilt, cache.listingCount, cache.invalidations, cache.volumeResets );
	write( { line, length } );
}
