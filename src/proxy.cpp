// filesystem_stdio.dll proxy.
//
// The native filesystem resolves a relative path by trying every search path in order and asking the disk each time
// (tier0's FioGetBaseFileInfo / FioCreateFile / V_fopenUTF8). Nothing is remembered, so with many Libraries and
// mounts most of those calls are misses (sbox-public #12042).
//
// This DLL takes filesystem_stdio.dll's place, forwards every export to filesystem_stdio_original.dll, and patches
// the original's import table so those calls go through two caches:
// - directories known not to exist: anything under one fails with ERROR_PATH_NOT_FOUND, as the OS would;
// - the names in directories that kept missing: a name that isn't there fails with ERROR_FILE_NOT_FOUND.
// Neither answers "found"; a file that exists is always opened or stat'd for real.
//
// Keeping the caches true:
// - Entries only come from the disk: a real ERROR_PATH_NOT_FOUND confirmed by probing up to the nearest existing
//   parent, or a directory listing. Only plain paths are cached: drive-letter, ASCII, no 8.3 names, no device names,
//   no links or SUBST in the parent chain (checked with GetFinalPathNameByHandle), no case-sensitive directories.
// - A name only starts existing when it, or a directory above it, is created or renamed into place:
//   - in this process, every create and rename reaches NtCreateFile or NtSetInformationFile, which are hooked, so
//     the engine, the resource compiler and managed code never see a stale miss for something they just made;
//   - in other processes, each fixed volume with entries has a recursive ReadDirectoryChangesW watch for file and
//     directory names, and any such event drops what it could affect. An overflow drops the whole volume.
// - A generation counter discards entries learned while an invalidation ran in between.
//
// SBOX_FSPROXY=0 in the environment, or -nofsproxy on the command line, turns the proxy into a plain forwarder.
// SBOX_FSPROXY=count keeps the hooks but not the caches, to time Valve's lookups. SBOX_FSPROXY_DIAG=1 also logs
// where the lookups that reach the disk go.

#include <windows.h>
#include <winternl.h>
#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ---------------------------------------------------------------------------------------------------------------------
// Export forwarding

extern "C" void* g_proxyTargets[5] = {};
static const char* const kExportNames[5] = {
	"CreateInterface", "BinaryProperties_GetValue", "GetResourceManifestCount", "GetResourceManifests",
	"InstallSchemaBindings" };

static HMODULE g_original;
static wchar_t g_binDir[MAX_PATH];
static bool g_enabled = true;          // hooks installed
static bool g_caching = true;          // false with SBOX_FSPROXY=count: hooks only time the lookups
static bool g_diag = false;            // SBOX_FSPROXY_DIAG=1: also log where the disk lookups go
static bool g_snapshot = false;        // SBOX_FSPROXY_SNAPSHOT=1 (or DIAG): rewrite a stats file every 2 s
static std::atomic<bool> g_exiting;    // process detach: other threads may have died holding our locks
static std::once_flag g_initOnce;

// ---------------------------------------------------------------------------------------------------------------------
// Log

static void Log( const char* fmt, ... )
{
	wchar_t path[MAX_PATH];
	if ( swprintf_s( path, L"%s..\\..\\logs\\filesystem_proxy.log", g_binDir ) < 0 ) return;

	char line[1024];
	SYSTEMTIME t;
	GetLocalTime( &t );
	int n = snprintf( line, sizeof( line ), "%04d-%02d-%02d %02d:%02d:%02d [%lu] ", t.wYear, t.wMonth, t.wDay, t.wHour,
		t.wMinute, t.wSecond, GetCurrentProcessId() );
	va_list args;
	va_start( args, fmt );
	n += vsnprintf( line + n, sizeof( line ) - n - 2, fmt, args );
	va_end( args );
	if ( n < 0 || n > static_cast<int>( sizeof( line ) ) - 2 ) n = static_cast<int>( sizeof( line ) ) - 2;
	line[n++] = '\r';
	line[n++] = '\n';

	HANDLE h = CreateFileW( path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
		FILE_ATTRIBUTE_NORMAL, nullptr );
	if ( h == INVALID_HANDLE_VALUE ) return;
	DWORD written;
	WriteFile( h, line, static_cast<DWORD>( n ), &written, nullptr );
	CloseHandle( h );
}

// ---------------------------------------------------------------------------------------------------------------------
// Stats

struct SboxFsProxyStats
{
	uint64_t fastMisses;    // lookups answered from the caches
	uint64_t learned;       // missing directories added
	uint64_t invalidations; // create/rename events that touched the caches
	uint64_t volumeResets;  // watch overflows or failures that dropped a whole volume
	uint64_t entries;       // missing directories cached right now
	uint32_t enabled;
	uint32_t hooksInstalled;
	uint64_t listings;      // directory listings cached right now
};

static std::atomic<uint64_t> g_fastMisses, g_learned, g_invalidations, g_volumeResets, g_listingsBuilt;
static std::atomic<uint64_t> g_lookups, g_lookupTicks;
static std::atomic<size_t> g_missingCount, g_listingCount; // sizes of the caches below, readable without the lock
static uint32_t g_hooksInstalled;

// Lookups per second since the process started, for the first two minutes: when startup's lookups end.
constexpr int kTimelineSeconds = 120;
static std::atomic<uint32_t> g_timeline[kTimelineSeconds];
static int64_t g_processStartQpc;
static int64_t g_qpcFrequency = 1;

enum Kind { KindStat, KindOpen, KindFopen, KindFind, KindCount };
enum Outcome { OutCache, OutFound, OutFileNotFound, OutPathNotFound, OutOther, OutUnkeyed, OutWrite, OutcomeCount };
static const char* const kKindNames[KindCount] = { "FioGetBaseFileInfo", "FioCreateFile", "V_fopenUTF8",
	"FindFirstFileExW" };
static const char* const kOutcomeNames[OutcomeCount] = { "cache", "found", "file-not-found", "path-not-found",
	"other", "not-keyable", "write" };
static std::atomic<uint64_t> g_outcomeCount[KindCount][OutcomeCount], g_outcomeTicks[KindCount][OutcomeCount];

using CountMap = std::map<std::string, uint32_t, std::less<>>;
static SRWLOCK g_diagLock = SRWLOCK_INIT;
static CountMap g_diagNotFoundDirs, g_diagUnkeyedDirs, g_diagUnkeyedPaths, g_diagPathNotFoundDirs, g_diagFoundFiles,
	g_diagFoundDirs, g_diagFoundExtensions;

static void DiagCount( CountMap& m, std::string_view key )
{
	AcquireSRWLockExclusive( &g_diagLock );
	auto it = m.find( key );
	if ( it == m.end() ) m.emplace( std::string( key ), 1 );
	else it->second++;
	ReleaseSRWLockExclusive( &g_diagLock );
}

// Counts a hooked lookup by kind and outcome, and the time spent in it, original call included.
struct LookupTimer
{
	LARGE_INTEGER start;
	Kind kind;
	Outcome outcome = OutOther;
	explicit LookupTimer( Kind k ) : kind( k ) { QueryPerformanceCounter( &start ); }
	~LookupTimer()
	{
		LARGE_INTEGER end;
		QueryPerformanceCounter( &end );
		uint64_t ticks = static_cast<uint64_t>( end.QuadPart - start.QuadPart );
		g_lookups.fetch_add( 1, std::memory_order_relaxed );
		g_lookupTicks.fetch_add( ticks, std::memory_order_relaxed );
		g_outcomeCount[kind][outcome].fetch_add( 1, std::memory_order_relaxed );
		g_outcomeTicks[kind][outcome].fetch_add( ticks, std::memory_order_relaxed );
		int64_t second = ( end.QuadPart - g_processStartQpc ) / g_qpcFrequency;
		if ( second >= 0 && second < kTimelineSeconds ) g_timeline[second].fetch_add( 1, std::memory_order_relaxed );
	}
};

static void InitClock()
{
	LARGE_INTEGER frequency, now;
	QueryPerformanceFrequency( &frequency );
	QueryPerformanceCounter( &now );
	FILETIME created, exited, kernel, user, current;
	GetProcessTimes( GetCurrentProcess(), &created, &exited, &kernel, &user );
	GetSystemTimePreciseAsFileTime( &current );
	auto ticks = []( FILETIME f ) { return ( static_cast<int64_t>( f.dwHighDateTime ) << 32 ) | f.dwLowDateTime; };
	int64_t sinceStart100ns = ticks( current ) - ticks( created );
	g_qpcFrequency = frequency.QuadPart;
	g_processStartQpc = now.QuadPart - sinceStart100ns * frequency.QuadPart / 10000000;
}

// Appends a formatted line to `out`, or logs it when out is null.
static void Emit( std::string* out, const char* fmt, ... )
{
	char line[1024];
	va_list args;
	va_start( args, fmt );
	int n = vsnprintf( line, sizeof( line ), fmt, args );
	va_end( args );
	if ( n < 0 ) return;
	if ( !out )
	{
		Log( "%s", line );
		return;
	}
	out->append( line, std::min<size_t>( static_cast<size_t>( n ), sizeof( line ) - 1 ) );
	out->append( "\r\n" );
}

static void LogStats( std::string* out = nullptr )
{
	double ticksPerMs = static_cast<double>( g_qpcFrequency ) / 1000.0;

	char line[kTimelineSeconds * 8];
	int n = 0, last = -1;
	for ( int i = 0; i < kTimelineSeconds; i++ )
		if ( g_timeline[i].load() ) last = i;
	for ( int i = 0; i <= last && n < static_cast<int>( sizeof( line ) ) - 8; i++ )
		n += snprintf( line + n, sizeof( line ) - n, "%s%u", i ? " " : "", g_timeline[i].load() );
	line[n] = 0;
	Emit( out, "lookups per second since process start: %s", n ? line : "(none)" );

	for ( int kind = 0; kind < KindCount; kind++ )
	{
		n = 0;
		for ( int o = 0; o < OutcomeCount; o++ )
		{
			uint64_t count = g_outcomeCount[kind][o].load();
			if ( count )
				n += snprintf( line + n, sizeof( line ) - n, "  %s %llu (%.1f ms)", kOutcomeNames[o], count,
					static_cast<double>( g_outcomeTicks[kind][o].load() ) / ticksPerMs );
		}
		if ( n ) Emit( out, "%s:%s", kKindNames[kind], line );
	}

	if ( g_diag )
	{
		auto top = [out]( const char* what, const CountMap& m ) {
			std::vector<std::pair<uint32_t, const std::string*>> sorted;
			for ( auto& [key, count] : m ) sorted.emplace_back( count, &key );
			std::sort( sorted.begin(), sorted.end(), []( auto& a, auto& b ) { return a.first > b.first; } );
			Emit( out, "%s: %zu", what, sorted.size() );
			for ( size_t i = 0; i < sorted.size() && i < 40; i++ )
				Emit( out, "  %6u  %s", sorted[i].first, sorted[i].second->c_str() );
		};
		bool locked = !g_exiting.load(); // at exit the other threads are gone, maybe holding the lock
		if ( locked ) AcquireSRWLockShared( &g_diagLock );
		top( "file-not-found by directory", g_diagNotFoundDirs );
		top( "not-keyable by directory", g_diagUnkeyedDirs );
		top( "not-keyable paths", g_diagUnkeyedPaths );
		top( "path-not-found by directory", g_diagPathNotFoundDirs );
		top( "found, most looked-up files", g_diagFoundFiles );
		top( "found by directory", g_diagFoundDirs );
		top( "found by extension", g_diagFoundExtensions );
		if ( locked ) ReleaseSRWLockShared( &g_diagLock );
	}
}

// With SBOX_FSPROXY_SNAPSHOT=1 or SBOX_FSPROXY_DIAG=1, rewrites logs/filesystem_proxy_<pid>.txt every 2 s: processes
// that end with TerminateProcess (the shader compiler, a killed editor) never reach DLL_PROCESS_DETACH to log stats.
static DWORD WINAPI SnapshotThread( void* )
{
	wchar_t path[MAX_PATH];
	if ( swprintf_s( path, L"%s..\\..\\logs\\filesystem_proxy_%lu.txt", g_binDir, GetCurrentProcessId() ) < 0 )
		return 0;
	uint64_t written = ~0ull;
	for ( ;; )
	{
		Sleep( 2000 );
		uint64_t lookups = g_lookups.load();
		if ( lookups == written ) continue;
		written = lookups;

		std::string text;
		LogStats( &text );
		Emit( &text, "total: %llu lookups taking %.1f ms, %llu answered from the cache", lookups,
			1000.0 * static_cast<double>( g_lookupTicks.load() ) / static_cast<double>( g_qpcFrequency ),
			g_fastMisses.load() );
		Emit( &text, "cache: %llu missing directories learned (%zu cached), %llu directories listed (%zu cached), "
			"%llu invalidations, %llu volume resets", g_learned.load(), g_missingCount.load(), g_listingsBuilt.load(),
			g_listingCount.load(), g_invalidations.load(), g_volumeResets.load() );
		HANDLE h = CreateFileW( path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
			nullptr );
		if ( h == INVALID_HANDLE_VALUE ) continue;
		DWORD n;
		WriteFile( h, text.data(), static_cast<DWORD>( text.size() ), &n, nullptr );
		CloseHandle( h );
	}
}

// ---------------------------------------------------------------------------------------------------------------------
// Path keys
//
// A key is a lowercase ASCII absolute path with backslashes and no trailing slash: "c:\example\libraries\x\assets".

constexpr size_t kMaxPath = 1024;
constexpr int kMaxDepth = 64;
constexpr int kMaxName = 256;

struct Key
{
	char buf[kMaxPath];
	int ends[kMaxDepth]; // ends[i]: length of the prefix that ends with directory component i
	int n = 0;           // components in buf
	int drive = -1;      // 0 = a:
	size_t len = 0;
	char name[kMaxName]; // the last component when it isn't keyed, lowercased, if it's a plain name
	int nameLen = -1;    // -1: no name, or not one a listing can answer for (wildcards, ~, device names...)
};

enum class Norm
{
	Ok,
	NotLocal,    // no drive letter: relative, UNC, device path. Never cached.
	Unsupported, // a drive path we won't key (non-ASCII, 8.3 name, dot components, too long)
};

template <typename C>
static inline bool IsSep( C c, bool verbatim )
{
	return c == '\\' || ( !verbatim && c == '/' );
}

static inline char LowerAscii( unsigned c )
{
	return static_cast<char>( c >= 'A' && c <= 'Z' ? c + 32 : c );
}

static inline bool IsPlainChar( unsigned c )
{
	return c >= 0x20 && c < 0x80 && c != ':' && c != '*' && c != '?' && c != '"' && c != '<' && c != '>' &&
		c != '|' && c != '~' && c != '\\' && c != '/';
}

// CON, PRN, AUX, NUL, COM0-9, LPT0-9 (with any extension) and CONIN$/CONOUT$ open devices, not files.
static bool IsDeviceName( const char* name, int len )
{
	int base = 0;
	while ( base < len && name[base] != '.' && name[base] != ' ' ) base++;
	std::string_view b( name, base );
	if ( b == "con" || b == "prn" || b == "aux" || b == "nul" || b == "conin$" || b == "conout$" ) return true;
	return base == 4 && ( b.substr( 0, 3 ) == "com" || b.substr( 0, 3 ) == "lpt" ) && b[3] >= '0' && b[3] <= '9';
}

// Lowercases a file name a directory listing can answer for into out; -1 if it isn't one.
template <typename C>
static int PlainName( const C* p, size_t len, char* out )
{
	if ( len == 0 || len >= kMaxName ) return -1;
	for ( size_t i = 0; i < len; i++ )
	{
		unsigned c = static_cast<unsigned>( p[i] );
		if constexpr ( sizeof( C ) == 1 ) c &= 0xff;
		if ( !IsPlainChar( c ) ) return -1;
		out[i] = LowerAscii( c );
	}
	if ( out[len - 1] == '.' || out[len - 1] == ' ' ) return -1; // Windows strips these: "a." is "a"
	if ( IsDeviceName( out, static_cast<int>( len ) ) ) return -1;
	return static_cast<int>( len );
}

// keyLast: the last component is a directory and goes into the key (create/rename targets). Otherwise it's the
// file or search pattern being looked up: only its parents are keyed, and the name itself goes in k.name.
template <typename C>
static Norm Normalize( const C* p, Key& k, bool keyLast )
{
	k.n = 0;
	k.len = 0;
	k.drive = -1;
	k.nameLen = -1;
	if ( !p ) return Norm::NotLocal;

	size_t i = 0;
	bool verbatim = false;
	if ( p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\' )
	{
		verbatim = true;
		i = 4;
	}

	unsigned d = static_cast<unsigned>( p[i] ) | 0x20;
	if ( d < 'a' || d > 'z' || p[i + 1] != ':' || !IsSep( p[i + 2], verbatim ) ) return Norm::NotLocal;
	k.drive = static_cast<int>( d - 'a' );
	k.buf[0] = static_cast<char>( d );
	k.buf[1] = ':';
	size_t len = 2;
	i += 3;

	for ( ;; )
	{
		while ( IsSep( p[i], verbatim ) ) i++;
		if ( !p[i] ) break;

		size_t start = i;
		while ( p[i] && !IsSep( p[i], verbatim ) )
		{
			if ( verbatim && p[i] == '/' ) return Norm::Unsupported;
			i++;
		}
		size_t clen = i - start;
		size_t next = i;
		while ( IsSep( p[next], verbatim ) ) next++;
		bool last = p[next] == 0;

		if ( ( clen == 1 && p[start] == '.' ) || ( clen == 2 && p[start] == '.' && p[start + 1] == '.' ) )
			return Norm::Unsupported;

		if ( last && !keyLast )
		{
			k.nameLen = PlainName( p + start, clen, k.name );
			break;
		}

		if ( len + 1 + clen >= kMaxPath || k.n >= kMaxDepth ) return Norm::Unsupported;
		C tail = p[i - 1];
		if ( tail == '.' || tail == ' ' ) return Norm::Unsupported; // Windows strips these: "dir." is "dir"

		k.buf[len++] = '\\';
		for ( size_t c = start; c < i; c++ )
		{
			unsigned ch = static_cast<unsigned>( p[c] );
			if constexpr ( sizeof( C ) == 1 ) ch &= 0xff;
			if ( !IsPlainChar( ch ) ) return Norm::Unsupported;
			k.buf[len++] = LowerAscii( ch );
		}
		k.ends[k.n++] = static_cast<int>( len );
		i = next;
	}

	k.len = len;
	k.buf[len] = 0;
	return Norm::Ok;
}

static int ToWideVerbatim( std::string_view key, bool trailingSlash, wchar_t* out, size_t cap )
{
	if ( key.size() + 7 > cap ) return 0;
	int n = 0;
	for ( wchar_t c : { L'\\', L'\\', L'?', L'\\' } ) out[n++] = c;
	for ( char c : key ) out[n++] = static_cast<wchar_t>( c );
	if ( trailingSlash ) out[n++] = L'\\';
	out[n] = 0;
	return n;
}

static std::string_view ParentOf( std::string_view key )
{
	size_t slash = key.rfind( '\\' );
	return slash == std::string_view::npos ? std::string_view() : key.substr( 0, slash );
}

// ---------------------------------------------------------------------------------------------------------------------
// The caches

constexpr size_t kMaxMissing = 200000;
constexpr size_t kMaxVerdicts = 50000;
constexpr size_t kMaxNamesPerListing = 50000;
constexpr size_t kMaxListedNames = 2000000;
constexpr uint32_t kListAfterMisses = 2;   // list a directory once this many names were missing from it
constexpr uint32_t kUnlistable = 0xffffffff;

struct NameHash
{
	using is_transparent = void;
	size_t operator()( std::string_view s ) const noexcept { return std::hash<std::string_view>{}( s ); }
};
using NameSet = std::unordered_set<std::string, NameHash, std::equal_to<>>;

static SRWLOCK g_lock = SRWLOCK_INIT;
static std::set<std::string, std::less<>> g_missing;                      // directories known not to exist
static std::unordered_set<std::string_view, NameHash> g_missingIndex;     // the same strings, for lookups
static std::map<std::string, NameSet, std::less<>> g_listings;           // directory -> every name in it
static std::unordered_map<std::string_view, NameSet*, NameHash> g_listingIndex; // the same, for lookups
static size_t g_listedNames;
static std::map<std::string, uint32_t, std::less<>> g_dirMisses;          // names found missing per directory
static std::map<std::string, bool, std::less<>> g_dirOk;                  // existing directory -> cacheable
static std::atomic<uint64_t> g_generation;

static bool StartsWithDir( std::string_view s, std::string_view prefix )
{
	return s.size() >= prefix.size() && s.compare( 0, prefix.size(), prefix ) == 0 &&
		( s.size() == prefix.size() || s[prefix.size()] == '\\' );
}

static std::string_view KeyOf( const std::string& s ) { return s; }
template <typename V>
static std::string_view KeyOf( const std::pair<const std::string, V>& p ) { return p.first; }

// Erases every key that is `prefix` or below it, calling onErase first. g_lock held exclusively.
template <typename M, typename F>
static size_t EraseUnder( M& m, std::string_view prefix, F onErase )
{
	size_t erased = 0;
	for ( auto it = m.lower_bound( prefix ); it != m.end(); )
	{
		std::string_view s = KeyOf( *it );
		if ( s.compare( 0, prefix.size(), prefix ) != 0 ) break; // past every key starting with prefix
		if ( !StartsWithDir( s, prefix ) )
		{
			++it;
			continue;
		}
		onErase( *it );
		it = m.erase( it );
		erased++;
	}
	return erased;
}

template <typename M>
static size_t EraseUnder( M& m, std::string_view prefix )
{
	return EraseUnder( m, prefix, []( auto& ) {} );
}

static size_t EraseMissingUnder( std::string_view prefix )
{
	return EraseUnder( g_missing, prefix, []( const std::string& s ) { g_missingIndex.erase( s ); } );
}

static size_t EraseListingsUnder( std::string_view prefix )
{
	return EraseUnder( g_listings, prefix, []( auto& entry ) {
		g_listedNames -= entry.second.size();
		g_listingIndex.erase( entry.first );
	} );
}

static void ClearListings()
{
	g_listings.clear();
	g_listingIndex.clear();
	g_listedNames = 0;
}

static NameSet* FindListing( std::string_view dir )
{
	auto it = g_listingIndex.find( dir );
	return it == g_listingIndex.end() ? nullptr : it->second;
}

// g_lock held exclusively.
static void SetListing( std::string_view dir, NameSet&& names )
{
	if ( g_listedNames + names.size() > kMaxListedNames ) ClearListings();
	auto it = g_listings.find( dir );
	if ( it == g_listings.end() ) it = g_listings.emplace( std::string( dir ), NameSet() ).first;
	g_listedNames -= it->second.size();
	it->second = std::move( names );
	g_listedNames += it->second.size();
	g_listingIndex[it->first] = &it->second;
}

static void UpdateCounts()
{
	g_missingCount.store( g_missing.size() );
	g_listingCount.store( g_listings.size() );
}

enum class Origin
{
	Own,      // this process created, renamed or linked it, or changed what it is (reparse point, case sensitivity)
	OwnDir,   // this process just created this directory, so it's empty
	Watcher,  // the volume watch saw the name appear: another process, or the echo of one of ours
};

// Names this process made in the last couple of seconds, so the watch's echo of them is skipped instead of throwing
// away what the in-process hook already brought up to date (a fresh directory's listing, mostly).
static std::unordered_map<std::string, uint64_t, NameHash, std::equal_to<>> g_recentOwn;
constexpr uint64_t kEchoWindowMs = 2000;

// The parent directory of each recent appearance, by generation: a directory created a moment ago only gets an empty
// listing if nothing appeared in it in between. Written under g_lock.
struct RecentAppearance
{
	uint64_t generation;
	size_t parentHash;
};
constexpr uint64_t kRecentAppearances = 256;
static RecentAppearance g_recentAppearances[kRecentAppearances];

// True if nothing appeared in `dir` between generations `from` and `to` (exclusive), as far as the ring still knows.
static bool NothingAppearedIn( std::string_view dir, uint64_t from, uint64_t to )
{
	if ( to - from > kRecentAppearances ) return false;
	size_t hash = NameHash{}( dir );
	for ( uint64_t g = from; g < to; g++ )
	{
		const RecentAppearance& recent = g_recentAppearances[g % kRecentAppearances];
		if ( recent.generation != g || recent.parentHash == hash ) return false; // unknown (volume reset), or a child
	}
	return true;
}

// A file or directory now exists at `key`: created there, or renamed or linked there. Drops what that could
// contradict (missing-directory entries, listings and verdicts at or under it) and adds the name to its directory's
// listing, which stays exact. A directory this process just created gets an empty listing straight away when its
// parent is cacheable, so lookups under it never touch the disk. genBefore: g_generation before the create call;
// if anything else appeared since, a child may already exist and the fresh listing is skipped.
static void OnNameAppeared( std::string_view key, Origin origin, uint64_t genBefore = 0 )
{
	if ( g_exiting.load( std::memory_order_relaxed ) )
	{
		g_generation.fetch_add( 1 );
		return;
	}

	AcquireSRWLockExclusive( &g_lock );
	uint64_t now = GetTickCount64();
	if ( origin == Origin::Watcher )
	{
		auto own = g_recentOwn.find( key );
		bool echo = own != g_recentOwn.end() && now - own->second < kEchoWindowMs;
		if ( own != g_recentOwn.end() ) g_recentOwn.erase( own );
		if ( echo )
		{
			ReleaseSRWLockExclusive( &g_lock );
			return;
		}
	}
	else
	{
		if ( g_recentOwn.size() >= 100000 ) g_recentOwn.clear();
		g_recentOwn.insert_or_assign( std::string( key ), now );
	}
	// Bumped under the lock, after the echo check: echoes change nothing, and the ring needs each appearance's parent.
	uint64_t previous = g_generation.fetch_add( 1 );
	std::string_view parent = ParentOf( key );
	g_recentAppearances[previous % kRecentAppearances] = { previous, NameHash{}( parent ) };

	size_t erased = EraseMissingUnder( key ) + EraseListingsUnder( key );
	EraseUnder( g_dirOk, key );
	if ( NameSet* names = FindListing( parent ) )
	{
		if ( names->emplace( key.substr( parent.size() + 1 ) ).second ) g_listedNames++;
	}
	if ( origin == Origin::OwnDir && NothingAppearedIn( key, genBefore, previous ) )
	{
		if ( g_dirOk.size() >= kMaxVerdicts ) g_dirOk.clear();
		auto ok = g_dirOk.find( parent );
		if ( ok != g_dirOk.end() && ok->second )
		{
			g_dirOk.emplace( std::string( key ), true ); // a plain directory in a cacheable one is cacheable
			SetListing( key, NameSet() );
		}
	}
	UpdateCounts();
	ReleaseSRWLockExclusive( &g_lock );
	if ( erased ) g_invalidations.fetch_add( 1, std::memory_order_relaxed );
}

// drive < 0: every volume.
static void InvalidateVolume( int drive )
{
	g_generation.fetch_add( 1 );
	if ( g_exiting.load( std::memory_order_relaxed ) ) return;

	AcquireSRWLockExclusive( &g_lock );
	if ( drive < 0 )
	{
		g_missing.clear();
		g_missingIndex.clear();
		ClearListings();
		g_dirOk.clear();
	}
	else
	{
		char root[3] = { static_cast<char>( 'a' + drive ), ':', 0 };
		EraseMissingUnder( root );
		EraseListingsUnder( root );
		EraseUnder( g_dirOk, root );
	}
	UpdateCounts();
	ReleaseSRWLockExclusive( &g_lock );
	g_volumeResets.fetch_add( 1, std::memory_order_relaxed );
}

enum class Answer { None, PathNotFound, FileNotFound };

static Answer CachedAnswer( const Key& k )
{
	if ( k.n == 0 ) return Answer::None;
	bool missing = g_missingCount.load( std::memory_order_relaxed ) != 0;
	bool listings = g_listingCount.load( std::memory_order_relaxed ) != 0;
	if ( !missing && !listings ) return Answer::None;

	Answer answer = Answer::None;
	AcquireSRWLockShared( &g_lock );
	// Each directory in the path: known missing, or absent from its parent's listing.
	for ( int i = k.n - 1; i >= 0 && answer == Answer::None; i-- )
	{
		std::string_view dir( k.buf, static_cast<size_t>( k.ends[i] ) );
		if ( missing && g_missingIndex.contains( dir ) )
		{
			answer = Answer::PathNotFound;
		}
		else if ( listings && i > 0 )
		{
			std::string_view parent( k.buf, static_cast<size_t>( k.ends[i - 1] ) );
			NameSet* names = FindListing( parent );
			if ( names && !names->contains( dir.substr( parent.size() + 1 ) ) ) answer = Answer::PathNotFound;
		}
	}
	// The name itself, absent from its directory's listing.
	if ( answer == Answer::None && listings && k.nameLen > 0 )
	{
		NameSet* names = FindListing( std::string_view( k.buf, static_cast<size_t>( k.ends[k.n - 1] ) ) );
		if ( names && !names->contains( std::string_view( k.name, k.nameLen ) ) ) answer = Answer::FileNotFound;
	}
	ReleaseSRWLockShared( &g_lock );
	return answer;
}

// ---------------------------------------------------------------------------------------------------------------------
// Volume watches

enum : int { VolNone, VolStarting, VolArmed, VolFailed };

struct Volume
{
	std::atomic<int> state { VolNone };
	HANDLE armed = nullptr;
};

static Volume g_volumes[26];
static SRWLOCK g_volumeLock = SRWLOCK_INIT;

static void OnVolumeEvent( int drive, const FILE_NOTIFY_INFORMATION* info )
{
	char key[kMaxPath];
	key[0] = static_cast<char>( 'a' + drive );
	key[1] = ':';
	size_t len = 2;
	size_t chars = info->FileNameLength / sizeof( WCHAR );
	if ( chars == 0 || len + 1 + chars >= kMaxPath )
	{
		InvalidateVolume( drive );
		return;
	}
	key[len++] = '\\';
	for ( size_t i = 0; i < chars; i++ )
	{
		unsigned c = info->FileName[i];
		if ( c >= 0x80 )
		{
			// NTFS may fold a non-ASCII name onto an ASCII one; don't guess.
			InvalidateVolume( drive );
			return;
		}
		key[len++] = LowerAscii( c );
	}
	OnNameAppeared( std::string_view( key, len ), Origin::Watcher );
}

static DWORD WINAPI VolumeWatchThread( void* arg )
{
	int drive = static_cast<int>( reinterpret_cast<intptr_t>( arg ) );
	Volume& vol = g_volumes[drive];
	wchar_t root[] = L"\\\\?\\A:\\";
	root[4] = static_cast<wchar_t>( L'A' + drive );

	HANDLE dir = CreateFileW( root, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr );
	HANDLE event = CreateEventW( nullptr, TRUE, FALSE, nullptr );
	// DWORD-aligned as ReadDirectoryChangesW requires. File names change far more often than directory names.
	constexpr DWORD kBufferBytes = 256 * 1024;
	auto* buffer = static_cast<DWORD*>( HeapAlloc( GetProcessHeap(), 0, kBufferBytes ) );
	DWORD error = 0;

	if ( dir == INVALID_HANDLE_VALUE || !event || !buffer ) error = GetLastError();
	for ( bool first = true; !error; first = false )
	{
		OVERLAPPED ov = {};
		ov.hEvent = event;
		ResetEvent( event );
		if ( !ReadDirectoryChangesW( dir, buffer, kBufferBytes, TRUE,
			FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME, nullptr, &ov, nullptr ) )
		{
			error = GetLastError();
			break;
		}
		if ( first )
		{
			vol.state.store( VolArmed );
			SetEvent( vol.armed );
		}

		DWORD bytes = 0;
		if ( !GetOverlappedResult( dir, &ov, &bytes, TRUE ) )
		{
			DWORD e = GetLastError();
			InvalidateVolume( drive );
			if ( e == ERROR_NOTIFY_ENUM_DIR ) continue; // overflow: too many changes to list
			error = e;
			break;
		}
		if ( bytes == 0 )
		{
			InvalidateVolume( drive );
			continue;
		}

		auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>( buffer );
		for ( ;; )
		{
			// Only names appearing matter; a name that went away is just looked up for real.
			if ( info->Action == FILE_ACTION_ADDED || info->Action == FILE_ACTION_RENAMED_NEW_NAME )
				OnVolumeEvent( drive, info );
			if ( !info->NextEntryOffset ) break;
			info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(
				reinterpret_cast<const BYTE*>( info ) + info->NextEntryOffset );
		}
	}

	vol.state.store( VolFailed );
	InvalidateVolume( drive );
	SetEvent( vol.armed );
	Log( "watch on %c: stopped (error %lu); nothing on it is cached any more", 'A' + drive, error );
	if ( dir != INVALID_HANDLE_VALUE ) CloseHandle( dir );
	if ( event ) CloseHandle( event );
	if ( buffer ) HeapFree( GetProcessHeap(), 0, buffer );
	return 0;
}

// True once changes on the volume are being watched. The first call per volume starts the watch and waits for it.
static bool EnsureVolumeWatched( int drive )
{
	Volume& vol = g_volumes[drive];
	int state = vol.state.load();
	if ( state == VolArmed ) return true;
	if ( state == VolFailed ) return false;

	AcquireSRWLockExclusive( &g_volumeLock );
	if ( vol.state.load() == VolNone )
	{
		wchar_t root[] = L"A:\\";
		root[0] = static_cast<wchar_t>( L'A' + drive );
		vol.armed = CreateEventW( nullptr, TRUE, FALSE, nullptr );
		HANDLE thread = nullptr;
		if ( GetDriveTypeW( root ) == DRIVE_FIXED && vol.armed )
		{
			vol.state.store( VolStarting );
			thread = CreateThread( nullptr, 64 * 1024, VolumeWatchThread, reinterpret_cast<void*>( intptr_t( drive ) ),
				STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr );
		}
		if ( thread ) CloseHandle( thread );
		else vol.state.store( VolFailed );
	}
	ReleaseSRWLockExclusive( &g_volumeLock );

	// Bounded in case we're inside the loader lock and the new thread can't start yet.
	if ( vol.state.load() == VolStarting ) WaitForSingleObject( vol.armed, 2000 );
	return vol.state.load() == VolArmed;
}

// ---------------------------------------------------------------------------------------------------------------------
// Learning

// An existing directory whose children we can key: no link, SUBST or 8.3 name in its path (the final path matches),
// and neither it nor any parent is case-sensitive. `dir` is a key ("d:" for the root).
static bool DirIsCacheable( std::string_view dir )
{
	AcquireSRWLockShared( &g_lock );
	auto it = g_dirOk.find( dir );
	int known = it == g_dirOk.end() ? -1 : it->second;
	ReleaseSRWLockShared( &g_lock );
	if ( known >= 0 ) return known != 0;

	bool isRoot = dir.size() == 2;
	bool ok = false;
	wchar_t wide[kMaxPath + 8];
	if ( ToWideVerbatim( dir, isRoot, wide, std::size( wide ) ) )
	{
		HANDLE h = CreateFileW( wide, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr );
		if ( h == INVALID_HANDLE_VALUE ) return false; // don't remember: may be transient

		wchar_t final[kMaxPath + 8];
		DWORD n = GetFinalPathNameByHandleW( h, final, static_cast<DWORD>( std::size( final ) ),
			FILE_NAME_NORMALIZED | VOLUME_NAME_DOS );
		FILE_CASE_SENSITIVE_INFO cs = {};
		bool caseSensitive = GetFileInformationByHandleEx( h, FileCaseSensitiveInfo, &cs, sizeof( cs ) ) &&
			( cs.Flags & FILE_CS_FLAG_CASE_SENSITIVE_DIR );
		CloseHandle( h );

		const wchar_t* f = final;
		if ( n >= 4 && wcsncmp( f, L"\\\\?\\", 4 ) == 0 )
		{
			f += 4;
			n -= 4;
		}
		size_t expect = dir.size() + ( isRoot ? 1 : 0 );
		ok = !caseSensitive && n == expect;
		for ( size_t i = 0; ok && i < dir.size(); i++ )
			ok = f[i] < 0x80 && LowerAscii( f[i] ) == dir[i];
	}

	if ( ok && !isRoot ) ok = DirIsCacheable( ParentOf( dir ) );

	AcquireSRWLockExclusive( &g_lock );
	if ( g_dirOk.size() >= kMaxVerdicts ) g_dirOk.clear();
	g_dirOk.emplace( std::string( dir ), ok );
	ReleaseSRWLockExclusive( &g_lock );
	return ok;
}

// The OS said ERROR_PATH_NOT_FOUND for k's file: some parent is missing. Find the first missing one and cache it.
static void LearnMissingDir( const Key& k )
{
	if ( k.n == 0 || !EnsureVolumeWatched( k.drive ) ) return;
	uint64_t generation = g_generation.load();

	// Walk up from the parent to the nearest directory that exists.
	int existing = -2;
	for ( int i = k.n - 1; i >= 0; i-- )
	{
		wchar_t wide[kMaxPath + 8];
		if ( !ToWideVerbatim( std::string_view( k.buf, k.ends[i] ), false, wide, std::size( wide ) ) ) break;
		DWORD attr = GetFileAttributesW( wide );
		if ( attr != INVALID_FILE_ATTRIBUTES )
		{
			if ( ( attr & FILE_ATTRIBUTE_DIRECTORY ) && i < k.n - 1 ) existing = i;
			break; // parent exists after all (a race), or a file is in the way: nothing to cache
		}
		DWORD e = GetLastError();
		if ( e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND ) break;
		if ( i == 0 ) existing = -1; // the drive root
	}
	if ( existing < -1 ) return;

	std::string_view parent( k.buf, existing < 0 ? 2 : k.ends[existing] );
	std::string_view missing( k.buf, k.ends[existing + 1] );
	if ( !DirIsCacheable( parent ) ) return;

	AcquireSRWLockExclusive( &g_lock );
	if ( g_generation.load() == generation )
	{
		if ( g_missing.size() >= kMaxMissing )
		{
			g_missing.clear();
			g_missingIndex.clear();
		}
		auto [it, added] = g_missing.emplace( missing );
		if ( added )
		{
			g_missingIndex.insert( *it );
			g_learned.fetch_add( 1, std::memory_order_relaxed );
		}
		UpdateCounts();
	}
	ReleaseSRWLockExclusive( &g_lock );
}

// Every name in `dir`, lowercased. False if it can't be listed, has a non-ASCII name, or is too big.
static bool ListDirectory( std::string_view dir, NameSet& names )
{
	wchar_t pattern[kMaxPath + 8];
	int n = ToWideVerbatim( dir, true, pattern, std::size( pattern ) - 1 );
	if ( !n ) return false;
	pattern[n++] = L'*';
	pattern[n] = 0;

	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileExW( pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
		FIND_FIRST_EX_LARGE_FETCH );
	if ( h == INVALID_HANDLE_VALUE ) return false;

	bool ok = true;
	do
	{
		const wchar_t* s = fd.cFileName;
		if ( s[0] == L'.' && ( !s[1] || ( s[1] == L'.' && !s[2] ) ) ) continue;
		char name[MAX_PATH];
		size_t len = 0;
		for ( ; s[len] && ok; len++ )
		{
			ok = s[len] < 0x80;
			name[len] = LowerAscii( s[len] );
		}
		if ( !ok || names.size() >= kMaxNamesPerListing )
		{
			ok = false;
			break;
		}
		names.emplace( name, len );
	} while ( FindNextFileW( h, &fd ) );
	FindClose( h );
	return ok;
}

// The OS said ERROR_FILE_NOT_FOUND for k's file: its directory exists. List the directory once enough of its names
// were looked up and missing.
static void LearnListing( const Key& k )
{
	if ( k.n == 0 || k.nameLen <= 0 ) return;
	std::string_view dir( k.buf, k.ends[k.n - 1] );

	AcquireSRWLockExclusive( &g_lock );
	uint32_t misses = 0;
	if ( !FindListing( dir ) )
	{
		if ( g_dirMisses.size() >= kMaxVerdicts ) g_dirMisses.clear();
		auto [it, added] = g_dirMisses.try_emplace( std::string( dir ), 0 );
		if ( it->second != kUnlistable ) misses = ++it->second;
	}
	ReleaseSRWLockExclusive( &g_lock );
	if ( misses < kListAfterMisses || !EnsureVolumeWatched( k.drive ) ) return;

	uint64_t generation = g_generation.load();
	NameSet names;
	bool listed = DirIsCacheable( dir ) && ListDirectory( dir, names );

	AcquireSRWLockExclusive( &g_lock );
	if ( !listed )
	{
		auto it = g_dirMisses.find( dir );
		if ( it != g_dirMisses.end() ) it->second = kUnlistable;
	}
	else if ( g_generation.load() == generation )
	{
		SetListing( dir, std::move( names ) );
		g_listingsBuilt.fetch_add( 1, std::memory_order_relaxed );
		UpdateCounts();
	}
	ReleaseSRWLockExclusive( &g_lock );
}

static void Learn( const Key& k, DWORD error )
{
	DWORD savedError = GetLastError();
	if ( error == ERROR_PATH_NOT_FOUND ) LearnMissingDir( k );
	else if ( error == ERROR_FILE_NOT_FOUND ) LearnListing( k );
	SetLastError( savedError );
}

// ---------------------------------------------------------------------------------------------------------------------
// Hooks on the original's imports (lookups)

struct FioBaseFileInfo // tier0's FioBaseFileInfo_t, 0x20 bytes
{
	uint64_t fields[3];
	uint32_t errorFlags; // 0x40 when the path doesn't exist
	uint32_t typeFlags;
};

using FioGetBaseFileInfoFn = int ( * )( const char*, FioBaseFileInfo*, unsigned );
using FioCreateFileFn = int ( * )( const char*, int access, int share, int createMode, unsigned flags, void** handle );
using V_fopenUTF8Fn = void* ( * )( const char*, const char* );
using FindFirstFileExWFn = HANDLE( WINAPI* )( LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD );

static FioGetBaseFileInfoFn Real_FioGetBaseFileInfo;
static FioCreateFileFn Real_FioCreateFile;
static V_fopenUTF8Fn Real_V_fopenUTF8;
static FindFirstFileExWFn Real_FindFirstFileExW;

// The error a cached answer stands for, or 0 to go to disk.
static DWORD Answered( LookupTimer& timer, bool keyed, const Key& k )
{
	if ( !g_caching || !keyed ) return 0;
	Answer answer = CachedAnswer( k );
	if ( answer == Answer::None ) return 0;
	g_fastMisses.fetch_add( 1, std::memory_order_relaxed );
	timer.outcome = OutCache;
	DWORD error = answer == Answer::PathNotFound ? ERROR_PATH_NOT_FOUND : ERROR_FILE_NOT_FOUND;
	SetLastError( error );
	return error;
}

static Outcome OutcomeOf( bool found, DWORD error )
{
	if ( found ) return OutFound;
	if ( error == ERROR_FILE_NOT_FOUND ) return OutFileNotFound;
	if ( error == ERROR_PATH_NOT_FOUND ) return OutPathNotFound;
	return OutOther;
}

// After a lookup that went to disk: classify it, and learn from a miss. lookup: the call needs the file to exist;
// writes and creates (createMode != 0, fopen "w"/"a") never use the caches.
template <typename C>
static void AfterDisk( LookupTimer& timer, bool lookup, bool keyed, bool found, DWORD error, const Key& k, const C* raw )
{
	timer.outcome = !lookup ? OutWrite : keyed ? OutcomeOf( found, error ) : OutUnkeyed;
	if ( !lookup ) return;
	if ( g_caching && keyed && !found ) Learn( k, error );
	if ( !g_diag || !raw ) return;

	char path[kMaxPath];
	size_t len = 0, lastSep = 0;
	for ( ; raw[len] && len < kMaxPath - 1; len++ )
	{
		unsigned c = static_cast<unsigned>( raw[len] );
		if constexpr ( sizeof( C ) == 1 ) c &= 0xff;
		path[len] = c == '/' ? '\\' : c < 0x80 ? LowerAscii( c ) : '?';
		if ( path[len] == '\\' ) lastSep = len;
	}
	std::string_view p( path, len ), dir = p.substr( 0, lastSep );
	if ( !keyed )
	{
		DiagCount( g_diagUnkeyedDirs, dir );
		DiagCount( g_diagUnkeyedPaths, p );
	}
	else if ( timer.outcome == OutFileNotFound ) DiagCount( g_diagNotFoundDirs, dir );
	else if ( timer.outcome == OutPathNotFound ) DiagCount( g_diagPathNotFoundDirs, dir );
	else if ( found )
	{
		DiagCount( g_diagFoundFiles, p );
		DiagCount( g_diagFoundDirs, dir );
		size_t dot = p.rfind( '.' );
		DiagCount( g_diagFoundExtensions, dot != std::string_view::npos && dot > lastSep ? p.substr( dot ) : "(none)" );
	}
}

// CBaseFileSystem's FS_stat, once per search path.
static int Hook_FioGetBaseFileInfo( const char* path, FioBaseFileInfo* info, unsigned flags )
{
	LookupTimer timer( KindStat );
	Key k;
	bool keyed = Normalize( path, k, false ) == Norm::Ok;
	if ( DWORD error = Answered( timer, keyed, k ) )
	{
		// What tier0 does for a missing path.
		memset( info, 0, sizeof( *info ) );
		info->errorFlags = 0x40;
		return static_cast<int>( error );
	}

	int result = Real_FioGetBaseFileInfo( path, info, flags );
	AfterDisk( timer, true, keyed, result == 0, static_cast<DWORD>( result ), k, path );
	return result;
}

// FS_fopen for "rb", and VPK opens. createMode 0 opens an existing file.
static int Hook_FioCreateFile( const char* path, int access, int share, int createMode, unsigned flags, void** handle )
{
	LookupTimer timer( KindOpen );
	Key k;
	bool keyed = createMode == 0 && Normalize( path, k, false ) == Norm::Ok;
	if ( DWORD error = Answered( timer, keyed, k ) )
	{
		*handle = INVALID_HANDLE_VALUE;
		return static_cast<int>( error );
	}

	int result = Real_FioCreateFile( path, access, share, createMode, flags, handle );
	AfterDisk( timer, createMode == 0, keyed, result == 0, static_cast<DWORD>( result ), k, path );
	return result;
}

// FS_fopen for other modes. Only reads ("r", "rb", "r+") need the file to exist.
static void* Hook_V_fopenUTF8( const char* path, const char* mode )
{
	LookupTimer timer( KindFopen );
	Key k;
	bool keyed = mode && mode[0] == 'r' && Normalize( path, k, false ) == Norm::Ok;
	if ( Answered( timer, keyed, k ) ) return nullptr;

	void* file = Real_V_fopenUTF8( path, mode );
	DWORD error = file ? 0 : GetLastError();
	AfterDisk( timer, mode && mode[0] == 'r', keyed, file != nullptr, error, k, path );
	if ( !file ) SetLastError( error );
	return file;
}

// FindFirst/FindNext over search paths, through the CRT's _findfirst. Patterns only use the missing directories.
static HANDLE WINAPI Hook_FindFirstFileExW( LPCWSTR pattern, FINDEX_INFO_LEVELS level, LPVOID data,
	FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags )
{
	LookupTimer timer( KindFind );
	Key k;
	bool keyed = Normalize( pattern, k, false ) == Norm::Ok;
	if ( Answered( timer, keyed, k ) ) return INVALID_HANDLE_VALUE;

	HANDLE h = Real_FindFirstFileExW( pattern, level, data, op, filter, flags );
	DWORD error = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
	AfterDisk( timer, true, keyed, h != INVALID_HANDLE_VALUE, error, k, pattern );
	if ( error ) SetLastError( error );
	return h;
}

// ---------------------------------------------------------------------------------------------------------------------
// Hooks on ntdll: every create, rename and link in the process, and changes that make a directory stop being plain

// A file or directory now exists at `path` (a Win32 path, maybe \\?\-prefixed), made by this process.
static void OnCreated( const wchar_t* path, Origin origin = Origin::Own, uint64_t genBefore = 0 )
{
	Key k;
	Norm norm = Normalize( path, k, true );
	if ( norm == Norm::Ok && k.n > 0 ) OnNameAppeared( std::string_view( k.buf, k.len ), origin, genBefore );
	else if ( norm == Norm::Unsupported ) InvalidateVolume( k.drive );
	else g_generation.fetch_add( 1 ); // UNC, device or relative path: never cached
}

// opened: the path the handle was opened by, not where a link or junction in it leads.
static bool FinalPath( HANDLE h, wchar_t* out, size_t cap, size_t& len, bool opened = false )
{
	DWORD n = GetFinalPathNameByHandleW( h, out, static_cast<DWORD>( cap ),
		( opened ? FILE_NAME_OPENED : FILE_NAME_NORMALIZED ) | VOLUME_NAME_DOS );
	len = n;
	return n > 0 && n < cap;
}

// A name given to NtCreateFile or in FILE_RENAME/LINK_INFORMATION: \??\D:\x, \Device\..., or relative to `root`.
// Bare names (no root, no prefix) are resolved by the caller.
static void OnNtNameCreated( HANDLE root, const wchar_t* name, size_t chars, Origin origin = Origin::Own,
	uint64_t genBefore = 0 )
{
	wchar_t path[kMaxPath];
	size_t len = 0;
	if ( root )
	{
		if ( !FinalPath( root, path, std::size( path ), len ) )
		{
			InvalidateVolume( -1 );
			return;
		}
		path[len++] = L'\\';
	}
	else if ( chars >= 4 && name[0] == L'\\' && name[1] == L'?' && name[2] == L'?' && name[3] == L'\\' )
	{
		name += 4;
		chars -= 4;
	}
	else if ( chars >= 8 && wcsncmp( name, L"\\Device\\", 8 ) == 0 )
	{
		InvalidateVolume( -1 ); // a volume by device name: rare, and we don't map it back to a letter
		return;
	}
	else
	{
		g_generation.fetch_add( 1 ); // other namespaces (pipes, mailslots) never hold cached paths
		return;
	}

	if ( len + chars >= std::size( path ) )
	{
		InvalidateVolume( -1 );
		return;
	}
	memcpy( path + len, name, chars * sizeof( wchar_t ) );
	path[len + chars] = 0;
	OnCreated( path, origin, genBefore );
}

using NtCreateFileFn = NTSTATUS( NTAPI* )( PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER,
	ULONG, ULONG, ULONG, ULONG, PVOID, ULONG );
using NtSetInformationFileFn = NTSTATUS( NTAPI* )( HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG );
using NtFsControlFileFn = NTSTATUS( NTAPI* )( HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, ULONG, PVOID, ULONG, PVOID,
	ULONG );
static NtCreateFileFn Real_NtCreateFile;
static NtSetInformationFileFn Real_NtSetInformationFile;
static NtFsControlFileFn Real_NtFsControlFile;

constexpr ULONG kDispositionOpen = 1;      // FILE_OPEN
constexpr ULONG kDispositionOverwrite = 4; // FILE_OVERWRITE
constexpr ULONG kDirectoryFile = 1;        // FILE_DIRECTORY_FILE
constexpr ULONG_PTR kFileCreated = 2;      // IO_STATUS_BLOCK.Information after a create
constexpr ULONG kFileRenameInformation = 10, kFileLinkInformation = 11, kFileRenameInformationEx = 65,
	kFileLinkInformationEx = 72, kFileCaseSensitiveInformation = 71;
constexpr ULONG kFsctlSetReparsePoint = 0x900A4, kFsctlSetReparsePointEx = 0x9040C, kFsctlDeleteReparsePoint = 0x900AC;

static thread_local bool t_inHook;

static NTSTATUS NTAPI Hook_NtCreateFile( PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes,
	PIO_STATUS_BLOCK io, PLARGE_INTEGER allocation, ULONG fileAttributes, ULONG share, ULONG disposition, ULONG options,
	PVOID ea, ULONG eaLength )
{
	uint64_t genBefore = g_generation.load();
	NTSTATUS status = Real_NtCreateFile( handle, access, attributes, io, allocation, fileAttributes, share, disposition,
		options, ea, eaLength );
	if ( disposition == kDispositionOpen || disposition == kDispositionOverwrite || status < 0 || !io ||
		io->Information != kFileCreated || t_inHook )
		return status;

	t_inHook = true;
	DWORD savedError = GetLastError();
	if ( attributes && attributes->ObjectName && attributes->ObjectName->Buffer )
		OnNtNameCreated( attributes->RootDirectory, attributes->ObjectName->Buffer,
			attributes->ObjectName->Length / sizeof( wchar_t ),
			( options & kDirectoryFile ) ? Origin::OwnDir : Origin::Own, genBefore );
	else
		InvalidateVolume( -1 );
	SetLastError( savedError );
	t_inHook = false;
	return status;
}

static NTSTATUS NTAPI Hook_NtSetInformationFile( HANDLE file, PIO_STATUS_BLOCK io, PVOID info, ULONG length,
	ULONG infoClass )
{
	NTSTATUS status = Real_NtSetInformationFile( file, io, info, length, infoClass );
	bool rename = infoClass == kFileRenameInformation || infoClass == kFileRenameInformationEx;
	bool link = infoClass == kFileLinkInformation || infoClass == kFileLinkInformationEx;
	bool caseSensitivity = infoClass == kFileCaseSensitiveInformation;
	if ( status < 0 || ( !rename && !link && !caseSensitivity ) || t_inHook ) return status;

	t_inHook = true;
	DWORD savedError = GetLastError();
	wchar_t path[kMaxPath];
	size_t len;
	if ( rename || caseSensitivity )
	{
		// A rename: the handle now names the destination, however the new name was given. A directory that changed
		// case sensitivity: nothing cached under it can be trusted.
		if ( FinalPath( file, path, std::size( path ), len ) ) OnCreated( path );
		else InvalidateVolume( -1 );
	}
	else
	{
		// FILE_LINK_INFORMATION: flags at 0, RootDirectory at 8, FileNameLength at 16, FileName at 20.
		auto* bytes = static_cast<const BYTE*>( info );
		HANDLE root = length >= 20 ? *reinterpret_cast<const HANDLE*>( bytes + 8 ) : nullptr;
		ULONG nameBytes = length >= 20 ? *reinterpret_cast<const ULONG*>( bytes + 16 ) : 0;
		auto* name = reinterpret_cast<const wchar_t*>( bytes + 20 );
		size_t chars = nameBytes / sizeof( wchar_t );
		if ( length < 20 || nameBytes > length - 20 ) InvalidateVolume( -1 );
		else if ( root || ( chars && name[0] == L'\\' ) ) OnNtNameCreated( root, name, chars );
		else if ( FinalPath( file, path, std::size( path ), len ) )
		{
			// A bare name: in the same directory as the file.
			wchar_t* slash = wcsrchr( path, L'\\' );
			size_t dirLen = slash ? static_cast<size_t>( slash - path ) + 1 : 0;
			if ( !slash || dirLen + chars >= std::size( path ) ) InvalidateVolume( -1 );
			else
			{
				memcpy( path + dirLen, name, chars * sizeof( wchar_t ) );
				path[dirLen + chars] = 0;
				OnCreated( path );
			}
		}
		else InvalidateVolume( -1 );
	}
	SetLastError( savedError );
	t_inHook = false;
	return status;
}

// A directory turned into a junction, symlink or mount point (or back): what's under it is somewhere else now.
static NTSTATUS NTAPI Hook_NtFsControlFile( HANDLE file, HANDLE event, PVOID apc, PVOID apcContext, PIO_STATUS_BLOCK io,
	ULONG code, PVOID input, ULONG inputLength, PVOID output, ULONG outputLength )
{
	NTSTATUS status = Real_NtFsControlFile( file, event, apc, apcContext, io, code, input, inputLength, output,
		outputLength );
	if ( ( code != kFsctlSetReparsePoint && code != kFsctlSetReparsePointEx && code != kFsctlDeleteReparsePoint ) ||
		status < 0 || t_inHook )
		return status;

	t_inHook = true;
	DWORD savedError = GetLastError();
	wchar_t path[kMaxPath];
	size_t len;
	if ( FinalPath( file, path, std::size( path ), len, true ) ) OnCreated( path );
	else InvalidateVolume( -1 );
	SetLastError( savedError );
	t_inHook = false;
	return status;
}

// ---------------------------------------------------------------------------------------------------------------------
// Installing

// Points the IAT slot of `module` that currently holds `target` at `hook`.
static bool PatchImport( HMODULE module, void* target, void* hook, void** original )
{
	if ( !target ) return false;
	auto* base = reinterpret_cast<BYTE*>( module );
	auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>( base + reinterpret_cast<IMAGE_DOS_HEADER*>( base )->e_lfanew );
	const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if ( !dir.VirtualAddress ) return false;

	for ( auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>( base + dir.VirtualAddress ); desc->Name; desc++ )
	{
		for ( auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA*>( base + desc->FirstThunk ); thunk->u1.Function; thunk++ )
		{
			if ( reinterpret_cast<void*>( thunk->u1.Function ) != target ) continue;
			DWORD protect;
			if ( !VirtualProtect( &thunk->u1.Function, sizeof( void* ), PAGE_READWRITE, &protect ) ) return false;
			*original = target;
			thunk->u1.Function = reinterpret_cast<ULONGLONG>( hook );
			VirtualProtect( &thunk->u1.Function, sizeof( void* ), protect, &protect );
			return true;
		}
	}
	return false;
}

template <typename F>
static bool PatchImport( HMODULE module, HMODULE from, const char* name, F hook, F* original )
{
	void* target = from ? reinterpret_cast<void*>( GetProcAddress( from, name ) ) : nullptr;
	return PatchImport( module, target, reinterpret_cast<void*>( hook ), reinterpret_cast<void**>( original ) );
}

template <typename F>
static bool HookApi( const wchar_t* module, const char* name, F hook, F* original )
{
	return MH_CreateHookApi( module, name, reinterpret_cast<void*>( hook ), reinterpret_cast<void**>( original ) ) ==
		MH_OK;
}

static void InstallHooks()
{
	// Lookups are only cached once in-process creates invalidate synchronously; without that, take nothing.
	bool invalidation = MH_Initialize() == MH_OK &&
		HookApi( L"ntdll", "NtCreateFile", &Hook_NtCreateFile, &Real_NtCreateFile ) &&
		HookApi( L"ntdll", "NtSetInformationFile", &Hook_NtSetInformationFile, &Real_NtSetInformationFile ) &&
		HookApi( L"ntdll", "NtFsControlFile", &Hook_NtFsControlFile, &Real_NtFsControlFile ) &&
		MH_EnableHook( MH_ALL_HOOKS ) == MH_OK;

	bool stat = false, create = false, fopen = false, find = false;
	if ( invalidation )
	{
		HMODULE tier0 = GetModuleHandleW( L"tier0.dll" );
		HMODULE kernel32 = GetModuleHandleW( L"kernel32.dll" );
		stat = PatchImport( g_original, tier0, "?FioGetBaseFileInfo@@YAHPEBDPEAUFioBaseFileInfo_t@@I@Z",
			&Hook_FioGetBaseFileInfo, &Real_FioGetBaseFileInfo );
		create = PatchImport( g_original, tier0,
			"?FioCreateFile@@YAHPEBDW4EFioAccessFlags@@W4EFioShareFlags@@W4EFioCreateMode@@IPEAPEAX@Z",
			&Hook_FioCreateFile, &Real_FioCreateFile );
		fopen = PatchImport( g_original, tier0, "V_fopenUTF8", &Hook_V_fopenUTF8, &Real_V_fopenUTF8 );
		find = PatchImport( g_original, kernel32, "FindFirstFileExW", &Hook_FindFirstFileExW, &Real_FindFirstFileExW );
	}

	g_hooksInstalled = ( stat ? 1u : 0u ) | ( create ? 2u : 0u ) | ( fopen ? 4u : 0u ) | ( find ? 8u : 0u ) |
		( invalidation ? 16u : 0u );
	Log( "cache %s: FioGetBaseFileInfo=%d FioCreateFile=%d V_fopenUTF8=%d FindFirstFileExW=%d invalidation=%d",
		g_hooksInstalled & 15 ? ( g_caching ? "on" : "off, counting only (SBOX_FSPROXY=count)" ) : "OFF (hooks failed)",
		stat, create, fopen, find, invalidation );
}

[[noreturn]] static void Fatal( const wchar_t* what )
{
	wchar_t text[512];
	swprintf_s( text, L"filesystem_stdio proxy: %s\n\nRun uninstall.bat in tools/filesystem-proxy, or Setup.bat, to "
		L"restore the original filesystem_stdio.dll.", what );
	MessageBoxW( nullptr, text, L"s&box", MB_ICONERROR | MB_OK );
	ExitProcess( 1 );
}

static void Init()
{
	wchar_t path[MAX_PATH];
	if ( swprintf_s( path, L"%sfilesystem_stdio_original.dll", g_binDir ) < 0 ) Fatal( L"path too long" );
	g_original = LoadLibraryExW( path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
	if ( !g_original ) Fatal( L"filesystem_stdio_original.dll could not be loaded." );

	if ( g_enabled ) InstallHooks();
	else Log( "cache off (SBOX_FSPROXY=0 or -nofsproxy): forwarding only" );
	if ( g_enabled && g_snapshot )
	{
		HANDLE thread = CreateThread( nullptr, 64 * 1024, SnapshotThread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION,
			nullptr );
		if ( thread ) CloseHandle( thread );
	}

	for ( int i = 0; i < 5; i++ )
	{
		void* target = reinterpret_cast<void*>( GetProcAddress( g_original, kExportNames[i] ) );
		if ( !target ) Fatal( L"filesystem_stdio_original.dll is missing an export." );
		std::atomic_ref<void*>( g_proxyTargets[i] ).store( target );
	}
}

extern "C" void* ProxyResolve( int index )
{
	std::call_once( g_initOnce, Init );
	return g_proxyTargets[index];
}

extern "C" void SboxFsProxy_GetStats( SboxFsProxyStats* out )
{
	out->fastMisses = g_fastMisses.load();
	out->learned = g_learned.load();
	out->invalidations = g_invalidations.load();
	out->volumeResets = g_volumeResets.load();
	out->entries = g_missingCount.load();
	out->enabled = g_enabled;
	out->hooksInstalled = g_hooksInstalled;
	out->listings = g_listingCount.load();
}

static void ReadConfig()
{
	wchar_t value[16];
	DWORD n = GetEnvironmentVariableW( L"SBOX_FSPROXY", value, static_cast<DWORD>( std::size( value ) ) );
	bool set = n > 0 && n < std::size( value );
	const wchar_t* cmd = GetCommandLineW();
	g_enabled = !( set && value[0] == L'0' ) && !( cmd && wcsstr( cmd, L"-nofsproxy" ) );
	g_caching = g_enabled && !( set && _wcsicmp( value, L"count" ) == 0 );
	wchar_t diag[4];
	n = GetEnvironmentVariableW( L"SBOX_FSPROXY_DIAG", diag, static_cast<DWORD>( std::size( diag ) ) );
	g_diag = n > 0 && n < std::size( diag ) && diag[0] == L'1';
	n = GetEnvironmentVariableW( L"SBOX_FSPROXY_SNAPSHOT", diag, static_cast<DWORD>( std::size( diag ) ) );
	g_snapshot = g_diag || ( n > 0 && n < std::size( diag ) && diag[0] == L'1' );
}

BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, LPVOID )
{
	if ( reason == DLL_PROCESS_ATTACH )
	{
		DisableThreadLibraryCalls( instance );
		DWORD n = GetModuleFileNameW( instance, g_binDir, MAX_PATH );
		if ( n == 0 || n >= MAX_PATH ) return FALSE;
		wchar_t* slash = wcsrchr( g_binDir, L'\\' );
		if ( !slash ) return FALSE;
		slash[1] = 0;
		ReadConfig();
		InitClock();
	}
	else if ( reason == DLL_PROCESS_DETACH && g_original )
	{
		g_exiting.store( true );
		LogStats();
		Log( "exit: %llu lookups taking %.1f ms; %llu answered from the cache, %llu missing directories learned "
			"(%zu cached), %llu directories listed (%zu cached), %llu invalidations, %llu volume resets",
			g_lookups.load(), 1000.0 * static_cast<double>( g_lookupTicks.load() ) / static_cast<double>( g_qpcFrequency ),
			g_fastMisses.load(), g_learned.load(), g_missingCount.load(), g_listingsBuilt.load(), g_listingCount.load(),
			g_invalidations.load(), g_volumeResets.load() );
	}
	return TRUE;
}
