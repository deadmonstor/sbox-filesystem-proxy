#include "lookup_metrics.h"

#include <cstdio>
#include <string>

namespace
{
	void Collect( void* context, std::string_view line )
	{
		static_cast<std::string*>( context )->append( line ).append( "\n" );
	}
}

int main()
{
	LookupMetrics metrics;
	const LookupMetrics::KindNames names{ "Stat", "Open", "Fopen", "Find" };
	const LookupMetrics::CacheTotals cache{ 8, 6, 4, 3, 2, 1 };
	std::string text;
	const LookupMetrics::LineSink sink{ &text, Collect };

	metrics.Record( LookupMetrics::KindStat, LookupMetrics::OutCache, 2, 0 );
	metrics.Record( LookupMetrics::KindStat, LookupMetrics::OutFound, 4, 2 );
	metrics.Record( LookupMetrics::KindOpen, LookupMetrics::OutCache, 6, -1 );
	metrics.Record( LookupMetrics::KindOpen, LookupMetrics::OutCache, 8, 120 );

	metrics.WriteBreakdown( names, 0.5, sink );
	metrics.WriteSummary( LookupMetrics::ReportType::Snapshot, metrics.Lookups(), 0.5, cache, sink );
	const char* snapshot = "lookups per second since process start: 1 0 1\n"
		"Stat:  cache 1 (1.0 ms)  found 1 (2.0 ms)\n"
		"Open:  cache 2 (7.0 ms)\n"
		"total: 4 lookups taking 10.0 ms, 3 answered from the cache\n"
		"cache: 8 missing directories learned (6 cached), 4 directories listed (3 cached), 2 invalidations, 1 volume resets\n";
	if ( text != snapshot )
	{
		std::fprintf( stderr, "Unexpected snapshot:\n%s", text.c_str() );
		return 1;
	}

	text.clear();
	metrics.WriteSummary( LookupMetrics::ReportType::Exit, metrics.Lookups(), 0.5, cache, sink );
	const char* exit = "exit: 4 lookups taking 10.0 ms; 3 answered from the cache, "
		"8 missing directories learned (6 cached), 4 directories listed (3 cached), 2 invalidations, 1 volume resets\n";
	if ( text != exit )
	{
		std::fprintf( stderr, "Unexpected exit report:\n%s", text.c_str() );
		return 1;
	}
}
