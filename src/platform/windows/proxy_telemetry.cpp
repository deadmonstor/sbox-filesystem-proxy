#include "proxy_telemetry.h"
#include "lookup_cache.h"
#include "path_key.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <vector>

namespace
{
	constexpr size_t LogLineCapacity = 2048;
	constexpr DWORD SnapshotIntervalMs = 2000;
	constexpr LookupMetrics::KindNames KindNames{ "FioGetBaseFileInfo", "FioCreateFile", "V_fopenUTF8", "FindFirstFileExW" };

	using CountMap = std::map<std::string, uint32_t, std::less<>>;

	void Count( CountMap& map, std::string_view key )
	{
		auto entry = map.lower_bound( key );
		if ( entry == map.end() || entry->first != key ) map.emplace_hint( entry, key, 1 );
		else ++entry->second;
	}

	int64_t FileTimeTicks( FILETIME time )
	{
		return ( static_cast<int64_t>( time.dwHighDateTime ) << 32 ) | time.dwLowDateTime;
	}

	size_t Format( char* buffer, size_t capacity, const char* format, va_list args )
	{
		const int length = vsnprintf( buffer, capacity, format, args );
		return length > 0 ? std::min( static_cast<size_t>( length ), capacity - 1 ) : 0;
	}

	void AppendDiagnostic( std::string& out, const char* format, ... )
	{
		char line[LogLineCapacity];
		va_list args;
		va_start( args, format );
		const size_t length = Format( line, sizeof( line ), format, args );
		va_end( args );
		if ( length ) out.append( line, length ).append( "\r\n" );
	}

	void WriteLogFile( const wchar_t* path, std::string_view text, DWORD access, DWORD share, DWORD disposition )
	{
		HANDLE file = CreateFileW( path, access, share, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr );
		if ( file == INVALID_HANDLE_VALUE ) return;
		DWORD written;
		WriteFile( file, text.data(), static_cast<DWORD>( text.size() ), &written, nullptr );
		CloseHandle( file );
	}
}

struct ProxyTelemetry::PathCounts
{
	SRWLOCK lock = SRWLOCK_INIT;
	CountMap notFoundDirs, unkeyedDirs, unkeyedPaths, pathNotFoundDirs, foundFiles, foundDirs, foundExtensions;
};

void ProxyTelemetry::Initialize( const wchar_t* binDir )
{
	LARGE_INTEGER frequency, now;
	QueryPerformanceFrequency( &frequency );
	QueryPerformanceCounter( &now );
	frequency_ = frequency.QuadPart;
	processStart_ = now.QuadPart;
	FILETIME created, exited, kernel, user, current;
	if ( GetProcessTimes( GetCurrentProcess(), &created, &exited, &kernel, &user ) )
	{
		GetSystemTimePreciseAsFileTime( &current );
		const int64_t elapsed = FileTimeTicks( current ) - FileTimeTicks( created );
		processStart_ -= elapsed / 10000000 * frequency_ + elapsed % 10000000 * frequency_ / 10000000;
	}

	swprintf_s( logPath_, L"%s..\\..\\logs\\filesystem_proxy.log", binDir );
	swprintf_s( snapshotPath_, L"%s..\\..\\logs\\filesystem_proxy_%lu.txt", binDir, GetCurrentProcessId() );
}

void ProxyTelemetry::Log( const char* format, ... ) const
{
	if ( !logPath_[0] ) return;
	char line[LogLineCapacity];
	SYSTEMTIME time;
	GetLocalTime( &time );
	const int prefix = snprintf( line, sizeof( line ), "%04d-%02d-%02d %02d:%02d:%02d [%lu] ", time.wYear,
		time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, GetCurrentProcessId() );
	if ( prefix < 0 || prefix >= static_cast<int>( sizeof( line ) ) - 2 ) return;

	va_list args;
	va_start( args, format );
	size_t length = prefix + Format( line + prefix, sizeof( line ) - prefix - 1, format, args );
	va_end( args );
	line[length++] = '\r';
	line[length++] = '\n';
	WriteLogFile( logPath_, { line, length }, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_ALWAYS );
}

template <typename Char>
void ProxyTelemetry::RecordPathImpl( Outcome outcome, const Char* raw )
{
	using enum LookupMetrics::Outcome;

	if ( !paths_ || !raw ) return;
	const DWORD savedError = GetLastError();
	char path[kMaxPath];
	size_t length = 0, lastSeparator = 0;
	for ( ; length < sizeof( path ) && raw[length]; ++length )
	{
		unsigned c = static_cast<unsigned>( raw[length] );
		if constexpr ( sizeof( Char ) == 1 ) c &= 0xff;
		path[length] = c == '/' ? '\\' : c < 0x80 ? LowerAscii( c ) : '?';
		if ( path[length] == '\\' ) lastSeparator = length;
	}
	const std::string_view full( path, length );
	const auto dir = full.substr( 0, lastSeparator );
	auto& paths = *paths_;
	AcquireSRWLockExclusive( &paths.lock );
	switch ( outcome )
	{
	case OutUnkeyed:
		Count( paths.unkeyedDirs, dir );
		Count( paths.unkeyedPaths, full );
		break;
	case OutFileNotFound: Count( paths.notFoundDirs, dir ); break;
	case OutPathNotFound: Count( paths.pathNotFoundDirs, dir ); break;
	case OutFound:
	{
		const size_t dot = full.rfind( '.' );
		Count( paths.foundFiles, full );
		Count( paths.foundDirs, dir );
		Count( paths.foundExtensions, dot != std::string_view::npos && dot > lastSeparator ? full.substr( dot ) : "(none)" );
		break;
	}
	default: break;
	}
	ReleaseSRWLockExclusive( &paths.lock );
	SetLastError( savedError );
}

void ProxyTelemetry::RecordPath( Outcome outcome, const char* path ) { RecordPathImpl( outcome, path ); }
void ProxyTelemetry::RecordPath( Outcome outcome, const wchar_t* path ) { RecordPathImpl( outcome, path ); }

void ProxyTelemetry::WriteReport( std::string* out, const LookupCache& cache, uint64_t lookups ) const
{
	struct Output
	{
		const ProxyTelemetry& telemetry;
		std::string* snapshot;
	} output{ *this, out };
	const LookupMetrics::LineSink sink{ &output, []( void* context, std::string_view line ) {
		const auto& target = *static_cast<Output*>( context );
		if ( target.snapshot ) target.snapshot->append( line ).append( "\r\n" );
		else target.telemetry.Log( "%.*s", static_cast<int>( line.size() ), line.data() );
	} };

	const double msPerTick = 1000.0 / static_cast<double>( frequency_ );
	metrics_.WriteBreakdown( KindNames, msPerTick, sink );
	// A worker stopped at process detach could hold the path-count lock.
	if ( out && paths_ ) WritePathReport( *out );

	const auto& stats = cache.Stats();
	metrics_.WriteSummary( out ? LookupMetrics::ReportType::Snapshot : LookupMetrics::ReportType::Exit, lookups,
		msPerTick, { stats.learned.load(), stats.missingCount.load(), stats.listingsBuilt.load(),
			stats.listingCount.load(), stats.invalidations.load(), stats.volumeResets.load() }, sink );
}

void ProxyTelemetry::WritePathReport( std::string& out ) const
{
	auto top = [&out]( const char* label, const CountMap& map ) {
		std::vector<std::pair<uint32_t, const std::string*>> sorted;
		sorted.reserve( map.size() );
		for ( const auto& [key, count] : map ) sorted.emplace_back( count, &key );
		std::sort( sorted.begin(), sorted.end(), []( const auto& a, const auto& b ) { return a.first > b.first; } );
		AppendDiagnostic( out, "%s: %zu", label, sorted.size() );
		for ( size_t i = 0; i < std::min<size_t>( 40, sorted.size() ); ++i )
			AppendDiagnostic( out, "  %6u  %s", sorted[i].first, sorted[i].second->c_str() );
	};
	AcquireSRWLockShared( &paths_->lock );
	top( "file-not-found by directory", paths_->notFoundDirs );
	top( "not-keyable by directory", paths_->unkeyedDirs );
	top( "not-keyable paths", paths_->unkeyedPaths );
	top( "path-not-found by directory", paths_->pathNotFoundDirs );
	top( "found, most looked-up files", paths_->foundFiles );
	top( "found by directory", paths_->foundDirs );
	top( "found by extension", paths_->foundExtensions );
	ReleaseSRWLockShared( &paths_->lock );
}

void ProxyTelemetry::StartSnapshots( const LookupCache& cache, bool includePaths )
{
	cache_ = &cache;
	if ( includePaths ) paths_ = new PathCounts;
	if ( !snapshotPath_[0] ) return;
	HANDLE thread = CreateThread( nullptr, 64 * 1024, SnapshotEntry, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr );
	if ( thread ) CloseHandle( thread );
}

DWORD WINAPI ProxyTelemetry::SnapshotEntry( void* context )
{
	static_cast<ProxyTelemetry*>( context )->SnapshotLoop();
}

void ProxyTelemetry::SnapshotLoop() const
{
	uint64_t written = ~0ull;
	std::string text;
	for ( ;; )
	{
		Sleep( SnapshotIntervalMs );
		const auto lookups = metrics_.Lookups();
		if ( lookups == written ) continue;
		written = lookups;
		text.clear();
		WriteReport( &text, *cache_, lookups );
		WriteLogFile( snapshotPath_, text, GENERIC_WRITE, FILE_SHARE_READ, CREATE_ALWAYS );
	}
}

void ProxyTelemetry::LogExit( const LookupCache& cache ) const
{
	WriteReport( nullptr, cache, metrics_.Lookups() );
}
