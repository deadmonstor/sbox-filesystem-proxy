// Check and time #12042's 23-search-path lookup using either DLL.

#include "proxy_stats.h"

#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <cerrno>
#include <climits>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <latch>
#include <thread>
#include <vector>

using CreateInterfaceFn = void* ( * )( const char*, int* );
using AddSearchPathFn = void ( * )( void*, const char* path, const char* pathID, int addType, int priority, int );
using FileExistsFn = bool ( * )( void*, const char* name, const char* pathID );

using GetStatsFn = void ( * )( SboxFsProxyStats* );

constexpr int kSearchPaths = 23;
constexpr int kHasCommon = 18;

static void* g_base;
static FileExistsFn g_fileExists;
static int g_failures;

static bool Exists( const char* name )
{
	return g_fileExists( g_base, name, "GAME" );
}

static void Check( bool ok, const char* what )
{
	printf( "  %s  %s\n", ok ? "pass" : "FAIL", what );
	if ( !ok ) g_failures++;
}

static std::string Narrow( const std::wstring& w )
{
	std::string s;
	for ( wchar_t c : w ) s += static_cast<char>( c );
	return s;
}

static void Touch( const std::wstring& path )
{
	HANDLE h = CreateFileW( path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr );
	if ( h != INVALID_HANDLE_VALUE ) CloseHandle( h );
}

static void DeleteTree( const std::wstring& dir )
{
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW( ( dir + L"\\*" ).c_str(), &fd );
	if ( h != INVALID_HANDLE_VALUE )
	{
		do
		{
			std::wstring name = fd.cFileName;
			if ( name == L"." || name == L".." ) continue;
			std::wstring child = dir + L"\\" + name;
			if ( ( fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ) == 0 &&
				( fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) ) DeleteTree( child );
			else if ( fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) RemoveDirectoryW( child.c_str() );
			else DeleteFileW( child.c_str() );
		} while ( FindNextFileW( h, &fd ) );
		FindClose( h );
	}
	RemoveDirectoryW( dir.c_str() );
}

static bool RunCmd( const std::wstring& command )
{
	std::wstring line = L"cmd.exe /c " + command;
	STARTUPINFOW si = { sizeof( si ) };
	PROCESS_INFORMATION pi;
	if ( !CreateProcessW( nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi ) )
		return false;
	DWORD exitCode = 1;
	bool succeeded = WaitForSingleObject( pi.hProcess, INFINITE ) == WAIT_OBJECT_0 &&
		GetExitCodeProcess( pi.hProcess, &exitCode ) && exitCode == 0;
	CloseHandle( pi.hThread );
	CloseHandle( pi.hProcess );
	return succeeded;
}

static double MicrosPerCall( const char* name, int iterations, int callers, bool expected )
{
	using Clock = std::chrono::steady_clock;
	auto run = [name, iterations] {
		int found = 0;
		for ( int i = 0; i < iterations; ++i ) found += Exists( name );
		return found;
	};

	Clock::time_point start, end;
	uint64_t found;
	if ( callers == 1 )
	{
		start = Clock::now();
		found = run();
		end = Clock::now();
	}
	else
	{
		struct Sample { Clock::time_point end; int found; };
		std::vector<Sample> samples( callers );
		std::latch ready( callers ), go( 1 );
		std::vector<std::jthread> workers;
		workers.reserve( callers );
		try
		{
			for ( auto& sample : samples )
			{
				workers.emplace_back( [&ready, &go, &run, &sample] {
					ready.count_down();
					go.wait();
					const int hits = run();
					sample = { Clock::now(), hits };
				} );
			}
		}
		catch ( ... )
		{
			go.count_down(); // let the started workers exit before their destructors join
			throw;
		}
		ready.wait();
		start = Clock::now();
		go.count_down();
		workers.clear(); // join before reading the samples

		end = start;
		found = 0;
		for ( const auto& sample : samples )
		{
			end = std::max( end, sample.end );
			found += sample.found;
		}
	}

	const auto calls = static_cast<uint64_t>( iterations ) * callers;
	if ( found != ( expected ? calls : 0 ) )
	{
		printf( "  FAIL  %s: %llu of %llu calls reported a hit\n", name, found, calls );
		++g_failures;
	}
	return std::chrono::duration<double, std::micro>( end - start ).count() / static_cast<double>( calls );
}

static bool ReadInt( const wchar_t* value, int min, int max, int& result )
{
	wchar_t* end;
	errno = 0;
	const long parsed = wcstol( value, &end, 10 );
	if ( errno || end == value || *end || parsed < min || parsed > max ) return false;
	result = static_cast<int>( parsed );
	return true;
}

int wmain( int argc, wchar_t** argv )
{
	if ( argc < 2 || argc > 4 )
	{
		fputs( "usage: fsproxy_bench <filesystem DLL> [iterations per caller] [callers]\n", stderr );
		return 2;
	}
	std::error_code pathError;
	const auto dll = std::filesystem::absolute( argv[1], pathError );
	if ( pathError )
	{
		fputs( "could not resolve the filesystem DLL path\n", stderr );
		return 2;
	}
	int iterations = 20000;
	int callers = 1;
	if ( argc > 2 && !ReadInt( argv[2], 0, INT_MAX, iterations ) )
	{
		fputs( "iterations must be a non-negative integer (0 runs only the checks)\n", stderr );
		return 2;
	}
	if ( argc > 3 && !ReadInt( argv[3], 1, 64, callers ) )
	{
		fputs( "callers must be an integer between 1 and 64\n", stderr );
		return 2;
	}

	const auto binDir = dll.parent_path();
	SetDllDirectoryW( binDir.c_str() );
	HMODULE module = LoadLibraryExW( dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
	if ( !module )
	{
		printf( "can't load %ls (error %lu)\n", dll.c_str(), GetLastError() );
		return 2;
	}
	auto createInterface = reinterpret_cast<CreateInterfaceFn>( GetProcAddress( module, "CreateInterface" ) );
	auto getStats = reinterpret_cast<GetStatsFn>( GetProcAddress( module, "SboxFsProxy_GetStats" ) );
	void* fs = createInterface ? createInterface( "VFileSystem017", nullptr ) : nullptr;
	g_base = createInterface ? createInterface( "VBaseFileSystem011", nullptr ) : nullptr;
	void* async = createInterface ? createInterface( "VAsyncFileSystem2_001", nullptr ) : nullptr;
	if ( !fs || !g_base || !async )
	{
		printf( "interfaces missing: fs=%p base=%p async=%p\n", fs, g_base, async );
		return 2;
	}

	// Native vtable slots verified on engine build ccb1a704.
	auto addSearchPath = reinterpret_cast<AddSearchPathFn>( ( *reinterpret_cast<void***>( fs ) )[11] );
	g_fileExists = reinterpret_cast<FileExistsFn>( ( *reinterpret_cast<void***>( g_base ) )[10] );

	wchar_t temp[MAX_PATH];
	DWORD tempLength = GetTempPathW( MAX_PATH, temp );
	if ( tempLength == 0 || tempLength >= MAX_PATH ) return 2;
	std::wstring root = std::wstring( temp ) + L"fsproxy_bench_" + std::to_wstring( GetCurrentProcessId() );
	if ( !CreateDirectoryW( root.c_str(), nullptr ) )
	{
		printf( "can't create benchmark directory %ls (error %lu)\n", root.c_str(), GetLastError() );
		return 2;
	}
	std::wstring sp[kSearchPaths];
	for ( int i = 0; i < kSearchPaths; i++ )
	{
		wchar_t name[16];
		swprintf_s( name, L"\\sp%02d", i );
		sp[i] = root + name;
		CreateDirectoryW( sp[i].c_str(), nullptr );
		addSearchPath( fs, Narrow( sp[i] ).c_str(), "GAME", 1 /* PATH_ADD_TO_TAIL */, 0, 0 );
	}
	CreateDirectoryW( ( sp[kHasCommon] + L"\\common" ).c_str(), nullptr );
	Touch( sp[kHasCommon] + L"\\common\\shared.hlsl" );

	printf( "%ls\n", dll.c_str() );
	Check( Exists( "common/shared.hlsl" ), "file in one of 23 search paths is found" );
	Check( !Exists( "common/missing.hlsl" ), "missing file is not found" );
	Check( Exists( "common/shared.hlsl" ), "found again once misses are cached" );

	Check( !Exists( "common/new.hlsl" ), "in-process: not there yet" );
	CreateDirectoryW( ( sp[3] + L"\\common" ).c_str(), nullptr );
	Touch( sp[3] + L"\\common\\new.hlsl" );
	Check( Exists( "common/new.hlsl" ), "in-process: found right after CreateDirectoryW" );

	Check( !Exists( "deep/a/b/c.txt" ), "nested: not there yet" );
	CreateDirectoryW( ( sp[9] + L"\\deep" ).c_str(), nullptr );
	CreateDirectoryW( ( sp[9] + L"\\deep\\a" ).c_str(), nullptr );
	CreateDirectoryW( ( sp[9] + L"\\deep\\a\\b" ).c_str(), nullptr );
	Touch( sp[9] + L"\\deep\\a\\b\\c.txt" );
	Check( Exists( "deep/a/b/c.txt" ), "nested: found right after creating three levels" );

	Check( !Exists( "moved/f.txt" ), "rename: not there yet" );
	std::wstring staging = root + L"\\staging";
	CreateDirectoryW( staging.c_str(), nullptr );
	Touch( staging + L"\\f.txt" );
	MoveFileExW( staging.c_str(), ( sp[7] + L"\\moved" ).c_str(), 0 );
	Check( Exists( "moved/f.txt" ), "rename: found right after MoveFileExW of its directory" );

	auto waitFound = []( const char* name ) {
		auto start = std::chrono::steady_clock::now();
		double waited = 0;
		while ( waited < 2000 )
		{
			if ( Exists( name ) ) return waited;
			Sleep( 1 );
			waited = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
		}
		return -1.0;
	};
	char what[160];

	Check( !Exists( "ext/x.txt" ), "other process: not there yet" );
	Check( RunCmd( L"mkdir \"" + sp[5] + L"\\ext\" && type nul > \"" + sp[5] + L"\\ext\\x.txt\"" ),
		"other process: created the file" );
	double waited = waitFound( "ext/x.txt" );
	snprintf( what, sizeof( what ), "other process: found %.1f ms after its mkdir returned", waited );
	Check( waited >= 0, what );

	std::wstring common = sp[kHasCommon] + L"\\common\\";
	auto missThrice = []( const char* name ) { return !Exists( name ) && !Exists( name ) && !Exists( name ); };

	Check( missThrice( "common/late.hlsl" ), "listed directory: not there yet" );
	Touch( common + L"late.hlsl" );
	Check( Exists( "common/late.hlsl" ), "listed directory: found right after CreateFileW" );

	Check( missThrice( "common/copied.hlsl" ), "listed directory, copy: not there yet" );
	CopyFileW( ( common + L"shared.hlsl" ).c_str(), ( common + L"copied.hlsl" ).c_str(), TRUE );
	Check( Exists( "common/copied.hlsl" ), "listed directory, copy: found right after CopyFileW" );

	Check( missThrice( "common/renamed.hlsl" ), "listed directory, rename: not there yet" );
	Touch( root + L"\\renamed.tmp" );
	MoveFileExW( ( root + L"\\renamed.tmp" ).c_str(), ( common + L"renamed.hlsl" ).c_str(), 0 );
	Check( Exists( "common/renamed.hlsl" ), "listed directory, rename: found right after MoveFileExW" );

	Check( missThrice( "common/linked.hlsl" ), "listed directory, hard link: not there yet" );
	CreateHardLinkW( ( common + L"linked.hlsl" ).c_str(), ( common + L"shared.hlsl" ).c_str(), nullptr );
	Check( Exists( "common/linked.hlsl" ), "listed directory, hard link: found right after CreateHardLinkW" );

	Check( missThrice( "common/external.hlsl" ), "listed directory, other process: not there yet" );
	Check( RunCmd( L"type nul > \"" + common + L"external.hlsl\"" ), "listed directory, other process: wrote the file" );
	waited = waitFound( "common/external.hlsl" );
	snprintf( what, sizeof( what ), "listed directory, other process: found %.1f ms after it was written", waited );
	Check( waited >= 0, what );

	std::wstring fresh = sp[11] + L"\\fresh";
	CreateDirectoryW( fresh.c_str(), nullptr );
	Check( !Exists( "fresh/a.txt" ), "fresh directory: empty" );
	Touch( fresh + L"\\a.txt" );
	Check( Exists( "fresh/a.txt" ), "fresh directory: file found right after it's written" );
	CreateDirectoryW( ( fresh + L"\\sub" ).c_str(), nullptr );
	Touch( fresh + L"\\sub\\b.txt" );
	Check( Exists( "fresh/sub/b.txt" ), "fresh directory: nested directory and file found" );

	std::wstring junction = sp[12] + L"\\junc";
	CreateDirectoryW( junction.c_str(), nullptr );
	Check( !Exists( "junc/shared.hlsl" ), "junction: empty before it's a junction" );
	{
		std::wstring target = sp[kHasCommon] + L"\\common";
		std::wstring sub = L"\\??\\" + target;
		std::vector<BYTE> buffer( 8 + 8 + ( sub.size() + 1 + target.size() + 1 ) * sizeof( wchar_t ) );
		auto* words = reinterpret_cast<WORD*>( buffer.data() );
		*reinterpret_cast<DWORD*>( buffer.data() ) = IO_REPARSE_TAG_MOUNT_POINT;
		words[2] = static_cast<WORD>( buffer.size() - 8 );                           // ReparseDataLength
		words[4] = 0;                                                                // SubstituteNameOffset
		words[5] = static_cast<WORD>( sub.size() * sizeof( wchar_t ) );              // SubstituteNameLength
		words[6] = static_cast<WORD>( ( sub.size() + 1 ) * sizeof( wchar_t ) );      // PrintNameOffset
		words[7] = static_cast<WORD>( target.size() * sizeof( wchar_t ) );           // PrintNameLength
		auto* names = reinterpret_cast<wchar_t*>( buffer.data() + 16 );
		memcpy( names, sub.c_str(), ( sub.size() + 1 ) * sizeof( wchar_t ) );
		memcpy( names + sub.size() + 1, target.c_str(), ( target.size() + 1 ) * sizeof( wchar_t ) );
		HANDLE h = CreateFileW( junction.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
			FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr );
		DWORD bytes = 0;
		bool made = h != INVALID_HANDLE_VALUE &&
			DeviceIoControl( h, FSCTL_SET_REPARSE_POINT, buffer.data(), static_cast<DWORD>( buffer.size() ), nullptr, 0,
				&bytes, nullptr );
		if ( h != INVALID_HANDLE_VALUE ) CloseHandle( h );
		Check( made, "junction: made" );
	}
	Check( Exists( "junc/shared.hlsl" ), "junction: target's file found right after FSCTL_SET_REPARSE_POINT" );
	RemoveDirectoryW( junction.c_str() ); // the junction itself, not the target's files

	if ( iterations )
	{
		constexpr auto missing = "common/missing.hlsl";
		constexpr auto present = "common/shared.hlsl";
		const int warmup = std::min( iterations, 1000 );
		MicrosPerCall( missing, warmup, callers, false );
		const double miss = MicrosPerCall( missing, iterations, callers, false );
		MicrosPerCall( present, warmup, callers, true );
		const double hit = MicrosPerCall( present, iterations, callers, true );
		printf( "  FileExists over %d search paths: miss %.2f us, hit %.2f us (%d calls per caller, %d caller(s))\n",
			kSearchPaths, miss, hit, iterations, callers );
	}

	if ( getStats )
	{
		SboxFsProxyStats s{};
		getStats( &s );
		wchar_t mode[16] = {};
		GetEnvironmentVariableW( L"SBOX_FSPROXY", mode, static_cast<DWORD>( std::size( mode ) ) );
		if ( !s.enabled )
			Check( s.hooksInstalled == 0 && s.fastMisses == 0, "forwarding: no hooks or cached answers" );
		else if ( _wcsicmp( mode, L"count" ) == 0 )
			Check( ( s.hooksInstalled & HookMask::Stat ) && !( s.hooksInstalled & HookMask::Mutation ) && s.fastMisses == 0,
				"counting: stat hook active, no mutation hooks or cached answers" );
		else
			Check( ( s.hooksInstalled & ( HookMask::Stat | HookMask::Mutation ) ) == ( HookMask::Stat | HookMask::Mutation ) &&
				s.fastMisses > 0 && s.learned > 0,
				"caching: stat and mutation hooks active, cached misses observed" );
		printf( "  proxy: enabled=%u hooks=0x%x answered=%llu learned=%llu cached=%llu listings=%llu invalidations=%llu "
			"resets=%llu\n", s.enabled, s.hooksInstalled, s.fastMisses, s.learned, s.entries, s.listings, s.invalidations,
			s.volumeResets );
	}

	DeleteTree( root );
	printf( g_failures ? "%d check(s) failed\n" : "all checks passed\n", g_failures );
	return g_failures ? 1 : 0;
}
