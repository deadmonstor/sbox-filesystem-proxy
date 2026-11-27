#include "proxy_telemetry.h"
#include "lookup_cache.h"
#include "path_key.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <map>
#include <vector>

namespace
{
	constexpr size_t LogLineCapacity = 2048;
	constexpr DWORD SnapshotIntervalMs = 2000;
	constexpr const char* KindNames[]{ "FioGetBaseFileInfo", "FioCreateFile", "V_fopenUTF8", "FindFirstFileExW" };
	constexpr const char* OutcomeNames[]{ "cache", "found", "file-not-found", "path-not-found", "other", "not-keyable", "write" };
	static_assert( std::size( KindNames ) == ProxyTelemetry::KindCount );
	static_assert( std::size( OutcomeNames ) == ProxyTelemetry::OutcomeCount );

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

void ProxyTelemetry::Emit( std::string* out, const char* format, ... ) const
{
	char line[LogLineCapacity];
	va_list args;
	va_start( args, format );
	const size_t length = Format( line, sizeof( line ), format, args );
	va_end( args );
	if ( !length ) return;

	if ( !out ) Log( "%s", line );
	else out->append( line, length ).append( "\r\n" );
}

template <typename Char>
void ProxyTelemetry::RecordPathImpl( Outcome outcome, const Char* raw )
{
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

void ProxyTelemetry::WriteReport( std::string* out ) const
{
	char line[TimelineSeconds * 11 + 1]; // one space and up to ten digits per second
	int last = -1;
	for ( int i = 0; i < TimelineSeconds; ++i )
		if ( timeline_[i].load() ) last = i;
	int length = 0;
	for ( int i = 0; i <= last; ++i )
		length += snprintf( line + length, sizeof( line ) - length, "%s%u", i ? " " : "", timeline_[i].load() );
	Emit( out, "lookups per second since process start: %s", length ? line : "(none)" );

	const double msPerTick = 1000.0 / static_cast<double>( frequency_ );
	for ( int kind = 0; kind < KindCount; ++kind )
	{
		length = 0;
		for ( int outcome = 0; outcome < OutcomeCount; ++outcome )
		{
			const auto& counters = outcomes_[kind][outcome];
			const auto count = counters.count.load();
			if ( count ) length += snprintf( line + length, sizeof( line ) - length, "  %s %llu (%.1f ms)",
				OutcomeNames[outcome], count, static_cast<double>( counters.ticks.load() ) * msPerTick );
		}
		if ( length ) Emit( out, "%s:%s", KindNames[kind], line );
	}

	if ( !out || !paths_ ) return; // at process detach a stopped worker could hold the path-count lock
	auto top = [this, out]( const char* label, const CountMap& map ) {
		std::vector<std::pair<uint32_t, const std::string*>> sorted;
		sorted.reserve( map.size() );
		for ( const auto& [key, count] : map ) sorted.emplace_back( count, &key );
		std::sort( sorted.begin(), sorted.end(), []( const auto& a, const auto& b ) { return a.first > b.first; } );
		Emit( out, "%s: %zu", label, sorted.size() );
		for ( size_t i = 0; i < std::min<size_t>( 40, sorted.size() ); ++i )
			Emit( out, "  %6u  %s", sorted[i].first, sorted[i].second->c_str() );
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
		const auto lookups = lookups_.load();
		if ( lookups == written ) continue;
		written = lookups;
		text.clear();
		WriteReport( &text );
		Emit( &text, "total: %llu lookups taking %.1f ms, %llu answered from the cache", lookups,
			1000.0 * static_cast<double>( lookupTicks_.load() ) / static_cast<double>( frequency_ ), FastMisses() );
		const auto& stats = cache_->Stats();
		Emit( &text, "cache: %llu missing directories learned (%zu cached), %llu directories listed (%zu cached), "
			"%llu invalidations, %llu volume resets", stats.learned.load(), stats.missingCount.load(),
			stats.listingsBuilt.load(), stats.listingCount.load(), stats.invalidations.load(), stats.volumeResets.load() );
		WriteLogFile( snapshotPath_, text, GENERIC_WRITE, FILE_SHARE_READ, CREATE_ALWAYS );
	}
}

void ProxyTelemetry::LogExit( const LookupCache& cache ) const
{
	WriteReport( nullptr );
	const auto& stats = cache.Stats();
	Log( "exit: %llu lookups taking %.1f ms; %llu answered from the cache, %llu missing directories learned "
		"(%zu cached), %llu directories listed (%zu cached), %llu invalidations, %llu volume resets",
		lookups_.load(), 1000.0 * static_cast<double>( lookupTicks_.load() ) / static_cast<double>( frequency_ ),
		FastMisses(), stats.learned.load(), stats.missingCount.load(), stats.listingsBuilt.load(), stats.listingCount.load(),
		stats.invalidations.load(), stats.volumeResets.load() );
}
