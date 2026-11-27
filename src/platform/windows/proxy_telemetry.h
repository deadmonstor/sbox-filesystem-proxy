#pragma once

#include "lookup_metrics.h"

#include <windows.h>
#include <cstdint>
#include <string>

class LookupCache;

class ProxyTelemetry
{
public:
	using Kind = LookupMetrics::Kind;
	using Outcome = LookupMetrics::Outcome;

	class LookupTimer
	{
	public:
		LookupTimer( ProxyTelemetry& owner, Kind kind ) : owner_( owner ), kind_( kind )
		{
			QueryPerformanceCounter( &start_ );
		}
		LookupTimer( const LookupTimer& ) = delete;
		~LookupTimer() { owner_.RecordLookup( kind_, outcome, start_.QuadPart ); }
		Outcome outcome = LookupMetrics::OutOther;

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
	uint64_t FastMisses() const { return metrics_.FastMisses(); }

private:
	struct PathCounts;

	void RecordLookup( Kind kind, Outcome outcome, int64_t start )
	{
		LARGE_INTEGER end;
		QueryPerformanceCounter( &end );
		metrics_.Record( kind, outcome, static_cast<uint64_t>( end.QuadPart - start ),
			( end.QuadPart - processStart_ ) / frequency_ );
	}
	template <typename Char> void RecordPathImpl( Outcome outcome, const Char* raw );
	void WriteReport( std::string* out, const LookupCache& cache, uint64_t lookups ) const;
	void WritePathReport( std::string& out ) const;
	[[noreturn]] void SnapshotLoop() const;
	static DWORD WINAPI SnapshotEntry( void* context );

	wchar_t logPath_[MAX_PATH]{};
	wchar_t snapshotPath_[MAX_PATH]{};
	LookupMetrics metrics_;
	int64_t processStart_ = 0;
	int64_t frequency_ = 1;
	const LookupCache* cache_ = nullptr;
	PathCounts* paths_ = nullptr;
};
