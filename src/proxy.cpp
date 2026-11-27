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

#include "lookup_cache.h"
#include "path_key.h"
#include "proxy_log.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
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
static std::once_flag g_initOnce;

// The native callbacks and watch threads live until process exit. The OS, not the CRT, reclaims the cache.
static LookupCache& g_cache = *new LookupCache;

// ---------------------------------------------------------------------------------------------------------------------
// Log

void Log( const char* fmt, ... )
{
	wchar_t path[MAX_PATH];
	if ( swprintf_s( path, L"%s..\\..\\logs\\filesystem_proxy.log", g_binDir ) < 0 ) return;

	char line[2048];
	SYSTEMTIME t;
	GetLocalTime( &t );
	int n = snprintf( line, sizeof( line ), "%04d-%02d-%02d %02d:%02d:%02d [%lu] ", t.wYear, t.wMonth, t.wDay, t.wHour,
		t.wMinute, t.wSecond, GetCurrentProcessId() );
	if ( n < 0 || n >= static_cast<int>( sizeof( line ) ) - 2 ) return;
	va_list args;
	va_start( args, fmt );
	const size_t capacity = sizeof( line ) - n - 1;
	const int formatted = vsnprintf( line + n, capacity, fmt, args );
	va_end( args );
	if ( formatted < 0 ) return;
	n += static_cast<int>( std::min( static_cast<size_t>( formatted ), capacity - 1 ) );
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

static std::atomic<uint64_t> g_fastMisses;
static std::atomic<uint64_t> g_lookups, g_lookupTicks;
static std::atomic<uint32_t> g_hooksInstalled;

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
struct DiagnosticCounts
{
	CountMap notFoundDirs, unkeyedDirs, unkeyedPaths, pathNotFoundDirs, foundFiles, foundDirs, foundExtensions;
};
// At process exit worker threads may have been terminated mid-update. Never destroy their containers.
static DiagnosticCounts* g_diagnostics;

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
	char line[2048];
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

	char line[kTimelineSeconds * 11 + 1]; // a space and up to ten digits per uint32_t
	int n = 0, last = -1;
	for ( int i = 0; i < kTimelineSeconds; i++ )
		if ( g_timeline[i].load() ) last = i;
	for ( int i = 0; i <= last; i++ )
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

	if ( out && g_diagnostics )
	{
		auto top = [out]( const char* what, const CountMap& m ) {
			std::vector<std::pair<uint32_t, const std::string*>> sorted;
			for ( auto& [key, count] : m ) sorted.emplace_back( count, &key );
			std::sort( sorted.begin(), sorted.end(), []( auto& a, auto& b ) { return a.first > b.first; } );
			Emit( out, "%s: %zu", what, sorted.size() );
			for ( size_t i = 0; i < sorted.size() && i < 40; i++ )
				Emit( out, "  %6u  %s", sorted[i].first, sorted[i].second->c_str() );
		};
		AcquireSRWLockShared( &g_diagLock );
		top( "file-not-found by directory", g_diagnostics->notFoundDirs );
		top( "not-keyable by directory", g_diagnostics->unkeyedDirs );
		top( "not-keyable paths", g_diagnostics->unkeyedPaths );
		top( "path-not-found by directory", g_diagnostics->pathNotFoundDirs );
		top( "found, most looked-up files", g_diagnostics->foundFiles );
		top( "found by directory", g_diagnostics->foundDirs );
		top( "found by extension", g_diagnostics->foundExtensions );
		ReleaseSRWLockShared( &g_diagLock );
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
			"%llu invalidations, %llu volume resets", g_cache.Stats().learned.load(), g_cache.Stats().missingCount.load(),
			g_cache.Stats().listingsBuilt.load(), g_cache.Stats().listingCount.load(), g_cache.Stats().invalidations.load(),
			g_cache.Stats().volumeResets.load() );
		HANDLE h = CreateFileW( path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
			nullptr );
		if ( h == INVALID_HANDLE_VALUE ) continue;
		DWORD n;
		WriteFile( h, text.data(), static_cast<DWORD>( text.size() ), &n, nullptr );
		CloseHandle( h );
	}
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
	const auto answer = g_cache.CachedAnswer( k );
	if ( answer == LookupCache::Answer::None ) return 0;
	g_fastMisses.fetch_add( 1, std::memory_order_relaxed );
	timer.outcome = OutCache;
	DWORD error = answer == LookupCache::Answer::PathNotFound ? ERROR_PATH_NOT_FOUND : ERROR_FILE_NOT_FOUND;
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
	if ( g_caching && keyed && !found ) g_cache.Learn( k, error );
	if ( !g_diagnostics || !raw ) return;
	const DWORD savedError = GetLastError();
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
		DiagCount( g_diagnostics->unkeyedDirs, dir );
		DiagCount( g_diagnostics->unkeyedPaths, p );
	}
	else if ( timer.outcome == OutFileNotFound ) DiagCount( g_diagnostics->notFoundDirs, dir );
	else if ( timer.outcome == OutPathNotFound ) DiagCount( g_diagnostics->pathNotFoundDirs, dir );
	else if ( found )
	{
		DiagCount( g_diagnostics->foundFiles, p );
		DiagCount( g_diagnostics->foundDirs, dir );
		size_t dot = p.rfind( '.' );
		DiagCount( g_diagnostics->foundExtensions, dot != std::string_view::npos && dot > lastSep ? p.substr( dot ) : "(none)" );
	}
	SetLastError( savedError );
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

using Origin = LookupCache::Origin;

// A file or directory now exists at `path` (a Win32 path, maybe \\?\-prefixed), made by this process.
static void OnCreated( const wchar_t* path, Origin origin = Origin::Mutation, uint64_t genBefore = 0 )
{
	Key k;
	Norm norm = Normalize( path, k, true );
	if ( norm == Norm::Ok && k.n > 0 ) g_cache.OnNameAppeared( std::string_view( k.buf, k.len ), origin, genBefore );
	else if ( norm == Norm::Unsupported ) g_cache.InvalidateVolume( k.drive );
	else g_cache.FenceUnknownMutation();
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
static void OnNtNameCreated( HANDLE root, const wchar_t* name, size_t chars, Origin origin = Origin::Mutation,
	uint64_t genBefore = 0 )
{
	wchar_t path[kMaxPath];
	size_t len = 0;
	if ( root )
	{
		if ( !FinalPath( root, path, std::size( path ), len ) )
		{
			g_cache.InvalidateVolume( -1 );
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
		g_cache.InvalidateVolume( -1 ); // a volume by device name: rare, and we don't map it back to a letter
		return;
	}
	else
	{
		g_cache.FenceUnknownMutation();
		return;
	}

	if ( len + chars >= std::size( path ) )
	{
		g_cache.InvalidateVolume( -1 );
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
	const uint64_t genBefore = g_cache.Generation();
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
			( options & kDirectoryFile ) ? Origin::CreatedDirectory : Origin::Mutation, genBefore );
	else
		g_cache.InvalidateVolume( -1 );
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
		else g_cache.InvalidateVolume( -1 );
	}
	else
	{
		// FILE_LINK_INFORMATION: flags at 0, RootDirectory at 8, FileNameLength at 16, FileName at 20.
		auto* bytes = static_cast<const BYTE*>( info );
		HANDLE root = length >= 20 ? *reinterpret_cast<const HANDLE*>( bytes + 8 ) : nullptr;
		ULONG nameBytes = length >= 20 ? *reinterpret_cast<const ULONG*>( bytes + 16 ) : 0;
		auto* name = reinterpret_cast<const wchar_t*>( bytes + 20 );
		size_t chars = nameBytes / sizeof( wchar_t );
		if ( length < 20 || nameBytes > length - 20 ) g_cache.InvalidateVolume( -1 );
		else if ( root || ( chars && name[0] == L'\\' ) ) OnNtNameCreated( root, name, chars );
		else if ( FinalPath( file, path, std::size( path ), len ) )
		{
			// A bare name: in the same directory as the file.
			wchar_t* slash = wcsrchr( path, L'\\' );
			size_t dirLen = slash ? static_cast<size_t>( slash - path ) + 1 : 0;
			if ( !slash || dirLen + chars >= std::size( path ) ) g_cache.InvalidateVolume( -1 );
			else
			{
				memcpy( path + dirLen, name, chars * sizeof( wchar_t ) );
				path[dirLen + chars] = 0;
				OnCreated( path );
			}
		}
		else g_cache.InvalidateVolume( -1 );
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
	else g_cache.InvalidateVolume( -1 );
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
	bool invalidation = false;
	if ( g_caching && MH_Initialize() == MH_OK )
	{
		invalidation = HookApi( L"ntdll", "NtCreateFile", &Hook_NtCreateFile, &Real_NtCreateFile ) &&
			HookApi( L"ntdll", "NtSetInformationFile", &Hook_NtSetInformationFile, &Real_NtSetInformationFile ) &&
			HookApi( L"ntdll", "NtFsControlFile", &Hook_NtFsControlFile, &Real_NtFsControlFile ) &&
			MH_EnableHook( MH_ALL_HOOKS ) == MH_OK;
		if ( !invalidation ) MH_Uninitialize();
	}

	bool stat = false, create = false, fopen = false, find = false;
	if ( !g_caching || invalidation )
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

	const uint32_t hooks = ( stat ? 1u : 0u ) | ( create ? 2u : 0u ) | ( fopen ? 4u : 0u ) | ( find ? 8u : 0u ) |
		( invalidation ? 16u : 0u );
	g_hooksInstalled.store( hooks );
	Log( "cache %s: FioGetBaseFileInfo=%d FioCreateFile=%d V_fopenUTF8=%d FindFirstFileExW=%d invalidation=%d",
		hooks & 15 ? ( g_caching ? "on" : "off, counting only (SBOX_FSPROXY=count)" ) : "OFF (hooks failed)",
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
	// The IAT and ntdll detours keep pointing here, and the watch threads live until process exit.
	HMODULE pinned;
	if ( !GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
		reinterpret_cast<LPCWSTR>( &Init ), &pinned ) )
		Fatal( L"could not pin the proxy for the lifetime of the process." );

	wchar_t path[MAX_PATH];
	if ( swprintf_s( path, L"%sfilesystem_stdio_original.dll", g_binDir ) < 0 ) Fatal( L"path too long" );
	g_original = LoadLibraryExW( path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
	if ( !g_original ) Fatal( L"filesystem_stdio_original.dll could not be loaded." );

	if ( g_enabled && g_diag ) g_diagnostics = new DiagnosticCounts;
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
	const auto& stats = g_cache.Stats();
	out->learned = stats.learned.load();
	out->invalidations = stats.invalidations.load();
	out->volumeResets = stats.volumeResets.load();
	out->entries = stats.missingCount.load();
	out->enabled = g_enabled;
	out->hooksInstalled = g_hooksInstalled.load();
	out->listings = stats.listingCount.load();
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

BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, LPVOID reserved )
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
	else if ( reason == DLL_PROCESS_DETACH && reserved && g_original )
	{
		g_cache.BeginShutdown();
		const auto& stats = g_cache.Stats();
		LogStats();
		Log( "exit: %llu lookups taking %.1f ms; %llu answered from the cache, %llu missing directories learned "
			"(%zu cached), %llu directories listed (%zu cached), %llu invalidations, %llu volume resets",
			g_lookups.load(), 1000.0 * static_cast<double>( g_lookupTicks.load() ) / static_cast<double>( g_qpcFrequency ),
			g_fastMisses.load(), stats.learned.load(), stats.missingCount.load(), stats.listingsBuilt.load(),
			stats.listingCount.load(), stats.invalidations.load(), stats.volumeResets.load() );
	}
	return TRUE;
}
