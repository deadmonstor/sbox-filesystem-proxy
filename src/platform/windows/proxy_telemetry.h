#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>

class LookupCache;

class ProxyTelemetry
{
public:
	enum Kind { KindStat, KindOpen, KindFopen, KindFind, KindCount };
	enum Outcome { OutCache, OutFound, OutFileNotFound, OutPathNotFound, OutOther, OutUnkeyed, OutWrite, OutcomeCount };

	class LookupTimer
	{
	public:
		LookupTimer( ProxyTelemetry& owner, Kind kind ) : owner_( owner ), kind_( kind )
		{
			QueryPerformanceCounter( &start_ );
		}
		LookupTimer( const LookupTimer& ) = delete;
		~LookupTimer() { owner_.RecordLookup( kind_, outcome, start_.QuadPart ); }
		Outcome outcome = OutOther;

	private:
		ProxyTelemetry& owner_;
		Kind kind_;
		LARGE_INTEGER start_;
	};

	void Initialize( const wchar_t* binDir );
	void StartSnapshots( const LookupCache& cache, bool includePaths );
	void Log( const char* format, ... ) const;
	void LogExit( const LookupCache& cache ) const;
	bool HasPathDiagnostics() const { return paths_ != nullptr; }
	void RecordPath( Outcome outcome, const char* path );
	void RecordPath( Outcome outcome, const wchar_t* path );
	uint64_t FastMisses() const
	{
		uint64_t total = 0;
		for ( const auto& kind : outcomes_ ) total += kind[OutCache].count.load( std::memory_order_relaxed );
		return total;
	}

private:
	struct PathCounts;
	struct OutcomeCounters { std::atomic<uint64_t> count{}, ticks{}; };
	static constexpr int TimelineSeconds = 120;

	void RecordLookup( Kind kind, Outcome outcome, int64_t start )
	{
		LARGE_INTEGER end;
		QueryPerformanceCounter( &end );
		const auto ticks = static_cast<uint64_t>( end.QuadPart - start );
		lookups_.fetch_add( 1, std::memory_order_relaxed );
		lookupTicks_.fetch_add( ticks, std::memory_order_relaxed );
		auto& counters = outcomes_[kind][outcome];
		counters.count.fetch_add( 1, std::memory_order_relaxed );
		counters.ticks.fetch_add( ticks, std::memory_order_relaxed );
		const int64_t second = ( end.QuadPart - processStart_ ) / frequency_;
		if ( second >= 0 && second < TimelineSeconds ) timeline_[second].fetch_add( 1, std::memory_order_relaxed );
	}
	template <typename Char> void RecordPathImpl( Outcome outcome, const Char* raw );
	void WriteReport( std::string* out ) const;
	void Emit( std::string* out, const char* format, ... ) const;
	[[noreturn]] void SnapshotLoop() const;
	static DWORD WINAPI SnapshotEntry( void* context );

	wchar_t logPath_[MAX_PATH]{};
	wchar_t snapshotPath_[MAX_PATH]{};
	std::atomic<uint64_t> lookups_{}, lookupTicks_{};
	std::atomic<uint32_t> timeline_[TimelineSeconds]{};
	OutcomeCounters outcomes_[KindCount][OutcomeCount]{};
	int64_t processStart_ = 0;
	int64_t frequency_ = 1;
	const LookupCache* cache_ = nullptr;
	PathCounts* paths_ = nullptr;
};
