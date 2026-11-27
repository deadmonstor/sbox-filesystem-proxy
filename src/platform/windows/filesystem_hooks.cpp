#include "filesystem_hooks.h"
#include "lookup_cache.h"
#include "path_key.h"
#include "proxy_stats.h"
#include "proxy_telemetry.h"

#include <winternl.h>
#include <MinHook.h>

#include <cstring>
#include <iterator>

// ABI declarations for the vendor DLL's imports and the Windows mutation hooks.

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

using NtCreateFileFn = NTSTATUS( NTAPI* )( PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER,
	ULONG, ULONG, ULONG, ULONG, PVOID, ULONG );
using NtSetInformationFileFn = NTSTATUS( NTAPI* )( HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG );
using NtFsControlFileFn = NTSTATUS( NTAPI* )( HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, ULONG, PVOID, ULONG, PVOID,
	ULONG );

// The native callbacks take no user context. Install once, before publishing the exported entry points.
struct HookContext
{
	LookupCache* cache;
	ProxyTelemetry* telemetry;
	FioGetBaseFileInfoFn stat;
	FioCreateFileFn open;
	V_fopenUTF8Fn fopen;
	FindFirstFileExWFn find;
	NtCreateFileFn createFile;
	NtSetInformationFileFn setInformation;
	NtFsControlFileFn fsControl;
};
static HookContext hooks{};

using LookupTimer = ProxyTelemetry::LookupTimer;
using Outcome = ProxyTelemetry::Outcome;
using enum ProxyTelemetry::Kind;
using enum Outcome;

// The error a cached answer stands for, or 0 to go to disk.
static DWORD Answered( LookupTimer& timer, bool keyed, const Key& k )
{
	if ( !hooks.cache || !keyed ) return 0;
	const auto answer = hooks.cache->CachedAnswer( k );
	if ( answer == LookupCache::Answer::None ) return 0;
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
	if ( hooks.cache && keyed && !found ) hooks.cache->Learn( k, error );
	if ( hooks.telemetry->HasPathDiagnostics() ) hooks.telemetry->RecordPath( timer.outcome, raw );
}

// CBaseFileSystem's FS_stat, once per search path.
static int Hook_FioGetBaseFileInfo( const char* path, FioBaseFileInfo* info, unsigned flags )
{
	LookupTimer timer( *hooks.telemetry, KindStat );
	Key k;
	bool keyed = Normalize( path, k, false ) == Norm::Ok;
	if ( DWORD error = Answered( timer, keyed, k ) )
	{
		// What tier0 does for a missing path.
		memset( info, 0, sizeof( *info ) );
		info->errorFlags = 0x40;
		return static_cast<int>( error );
	}

	int result = hooks.stat( path, info, flags );
	AfterDisk( timer, true, keyed, result == 0, static_cast<DWORD>( result ), k, path );
	return result;
}

// FS_fopen for "rb", and VPK opens. createMode 0 opens an existing file.
static int Hook_FioCreateFile( const char* path, int access, int share, int createMode, unsigned flags, void** handle )
{
	LookupTimer timer( *hooks.telemetry, KindOpen );
	Key k;
	const bool existingOnly = createMode == 0;
	const bool keyed = existingOnly && Normalize( path, k, false ) == Norm::Ok;
	if ( DWORD error = Answered( timer, keyed, k ) )
	{
		*handle = INVALID_HANDLE_VALUE;
		return static_cast<int>( error );
	}

	int result = hooks.open( path, access, share, createMode, flags, handle );
	AfterDisk( timer, existingOnly, keyed, result == 0, static_cast<DWORD>( result ), k, path );
	return result;
}

// FS_fopen for other modes. Only reads ("r", "rb", "r+") need the file to exist.
static void* Hook_V_fopenUTF8( const char* path, const char* mode )
{
	LookupTimer timer( *hooks.telemetry, KindFopen );
	Key k;
	const bool existingOnly = mode && mode[0] == 'r';
	const bool keyed = existingOnly && Normalize( path, k, false ) == Norm::Ok;
	if ( Answered( timer, keyed, k ) ) return nullptr;

	void* file = hooks.fopen( path, mode );
	DWORD error = file ? 0 : GetLastError();
	AfterDisk( timer, existingOnly, keyed, file != nullptr, error, k, path );
	if ( !file ) SetLastError( error );
	return file;
}

// FindFirst/FindNext over search paths, through the CRT's _findfirst. Patterns only use the missing directories.
static HANDLE WINAPI Hook_FindFirstFileExW( LPCWSTR pattern, FINDEX_INFO_LEVELS level, LPVOID data,
	FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags )
{
	LookupTimer timer( *hooks.telemetry, KindFind );
	Key k;
	bool keyed = Normalize( pattern, k, false ) == Norm::Ok;
	if ( Answered( timer, keyed, k ) ) return INVALID_HANDLE_VALUE;

	HANDLE h = hooks.find( pattern, level, data, op, filter, flags );
	DWORD error = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
	AfterDisk( timer, true, keyed, h != INVALID_HANDLE_VALUE, error, k, pattern );
	if ( error ) SetLastError( error );
	return h;
}

// Synchronous invalidation for in-process mutations.

using Origin = LookupCache::Origin;

// A file or directory now exists at `path` (a Win32 path, maybe \\?\-prefixed), made by this process.
static void OnCreated( const wchar_t* path, Origin origin = Origin::Mutation, uint64_t genBefore = 0 )
{
	Key k;
	Norm norm = Normalize( path, k, true );
	if ( norm == Norm::Ok && k.n > 0 ) hooks.cache->OnNameAppeared( { k.buf, k.len }, origin, genBefore );
	else if ( norm == Norm::Unsupported ) hooks.cache->InvalidateVolume( k.drive );
	else hooks.cache->FenceUnknownMutation();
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
			hooks.cache->InvalidateVolume( -1 );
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
		hooks.cache->InvalidateVolume( -1 ); // a device path may refer to any cached volume
		return;
	}
	else
	{
		hooks.cache->FenceUnknownMutation();
		return;
	}

	if ( len + chars >= std::size( path ) )
	{
		hooks.cache->InvalidateVolume( -1 );
		return;
	}
	memcpy( path + len, name, chars * sizeof( wchar_t ) );
	path[len + chars] = 0;
	OnCreated( path, origin, genBefore );
}

constexpr ULONG kDispositionOpen = 1;      // FILE_OPEN
constexpr ULONG kDispositionOverwrite = 4; // FILE_OVERWRITE
constexpr ULONG kDirectoryFile = 1;        // FILE_DIRECTORY_FILE
constexpr ULONG_PTR kFileCreated = 2;      // IO_STATUS_BLOCK.Information after a create
constexpr ULONG kFileRenameInformation = 10, kFileLinkInformation = 11, kFileRenameInformationEx = 65,
	kFileLinkInformationEx = 72, kFileCaseSensitiveInformation = 71;
constexpr ULONG kFsctlSetReparsePoint = 0x900A4, kFsctlSetReparsePointEx = 0x9040C, kFsctlDeleteReparsePoint = 0x900AC;

// Cache maintenance can call Win32 APIs that reach these same hooks.
static thread_local bool inMutation;

class ScopedMutation
{
public:
	ScopedMutation() : error_( GetLastError() ) { inMutation = true; }
	~ScopedMutation()
	{
		inMutation = false;
		SetLastError( error_ );
	}

private:
	DWORD error_;
};

static NTSTATUS NTAPI Hook_NtCreateFile( PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes,
	PIO_STATUS_BLOCK io, PLARGE_INTEGER allocation, ULONG fileAttributes, ULONG share, ULONG disposition, ULONG options,
	PVOID ea, ULONG eaLength )
{
	const uint64_t genBefore = hooks.cache->Generation();
	NTSTATUS status = hooks.createFile( handle, access, attributes, io, allocation, fileAttributes, share, disposition,
		options, ea, eaLength );
	if ( disposition == kDispositionOpen || disposition == kDispositionOverwrite || status < 0 || !io ||
		io->Information != kFileCreated || inMutation )
		return status;

	const ScopedMutation mutation;
	if ( attributes && attributes->ObjectName && attributes->ObjectName->Buffer )
		OnNtNameCreated( attributes->RootDirectory, attributes->ObjectName->Buffer,
			attributes->ObjectName->Length / sizeof( wchar_t ),
			( options & kDirectoryFile ) ? Origin::CreatedDirectory : Origin::Mutation, genBefore );
	else
		hooks.cache->InvalidateVolume( -1 );
	return status;
}

static NTSTATUS NTAPI Hook_NtSetInformationFile( HANDLE file, PIO_STATUS_BLOCK io, PVOID info, ULONG length,
	ULONG infoClass )
{
	NTSTATUS status = hooks.setInformation( file, io, info, length, infoClass );
	bool rename = infoClass == kFileRenameInformation || infoClass == kFileRenameInformationEx;
	bool link = infoClass == kFileLinkInformation || infoClass == kFileLinkInformationEx;
	bool caseSensitivity = infoClass == kFileCaseSensitiveInformation;
	if ( status < 0 || ( !rename && !link && !caseSensitivity ) || inMutation ) return status;

	const ScopedMutation mutation;
	wchar_t path[kMaxPath];
	size_t len;
	if ( rename || caseSensitivity )
	{
		// A rename: the handle now names the destination, however the new name was given. A directory that changed
		// case sensitivity: nothing cached under it can be trusted.
		if ( FinalPath( file, path, std::size( path ), len ) ) OnCreated( path );
		else hooks.cache->InvalidateVolume( -1 );
	}
	else
	{
		// FILE_LINK_INFORMATION: flags at 0, RootDirectory at 8, FileNameLength at 16, FileName at 20.
		auto* bytes = static_cast<const BYTE*>( info );
		HANDLE root = length >= 20 ? *reinterpret_cast<const HANDLE*>( bytes + 8 ) : nullptr;
		ULONG nameBytes = length >= 20 ? *reinterpret_cast<const ULONG*>( bytes + 16 ) : 0;
		auto* name = reinterpret_cast<const wchar_t*>( bytes + 20 );
		size_t chars = nameBytes / sizeof( wchar_t );
		if ( length < 20 || nameBytes > length - 20 ) hooks.cache->InvalidateVolume( -1 );
		else if ( root || ( chars && name[0] == L'\\' ) ) OnNtNameCreated( root, name, chars );
		else if ( FinalPath( file, path, std::size( path ), len ) )
		{
			// A bare name: in the same directory as the file.
			wchar_t* slash = wcsrchr( path, L'\\' );
			size_t dirLen = slash ? static_cast<size_t>( slash - path ) + 1 : 0;
			if ( !slash || dirLen + chars >= std::size( path ) ) hooks.cache->InvalidateVolume( -1 );
			else
			{
				memcpy( path + dirLen, name, chars * sizeof( wchar_t ) );
				path[dirLen + chars] = 0;
				OnCreated( path );
			}
		}
		else hooks.cache->InvalidateVolume( -1 );
	}
	return status;
}

// A directory turned into a junction, symlink or mount point (or back): what's under it is somewhere else now.
static NTSTATUS NTAPI Hook_NtFsControlFile( HANDLE file, HANDLE event, PVOID apc, PVOID apcContext, PIO_STATUS_BLOCK io,
	ULONG code, PVOID input, ULONG inputLength, PVOID output, ULONG outputLength )
{
	NTSTATUS status = hooks.fsControl( file, event, apc, apcContext, io, code, input, inputLength, output, outputLength );
	if ( ( code != kFsctlSetReparsePoint && code != kFsctlSetReparsePointEx && code != kFsctlDeleteReparsePoint ) ||
		status < 0 || inMutation )
		return status;

	const ScopedMutation mutation;
	wchar_t path[kMaxPath];
	size_t len;
	if ( FinalPath( file, path, std::size( path ), len, true ) ) OnCreated( path );
	else hooks.cache->InvalidateVolume( -1 );
	return status;
}

// Hook installation

// Points the IAT slot of `module` that currently holds `target` at `hook`.
template <typename F>
static bool PatchImport( HMODULE module, HMODULE from, const char* name, F hook, F& original )
{
	const auto target = from ? reinterpret_cast<F>( GetProcAddress( from, name ) ) : nullptr;
	if ( !target ) return false;
	auto* base = reinterpret_cast<BYTE*>( module );
	auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>( base + reinterpret_cast<IMAGE_DOS_HEADER*>( base )->e_lfanew );
	const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if ( !dir.VirtualAddress ) return false;

	for ( auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>( base + dir.VirtualAddress ); desc->Name; desc++ )
	{
		for ( auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA*>( base + desc->FirstThunk ); thunk->u1.Function; thunk++ )
		{
			if ( thunk->u1.Function != reinterpret_cast<ULONGLONG>( target ) ) continue;
			DWORD protect;
			if ( !VirtualProtect( &thunk->u1.Function, sizeof( void* ), PAGE_READWRITE, &protect ) ) return false;
			original = target;
			thunk->u1.Function = reinterpret_cast<ULONGLONG>( hook );
			VirtualProtect( &thunk->u1.Function, sizeof( void* ), protect, &protect );
			return true;
		}
	}
	return false;
}

template <typename F>
static bool HookNtApi( const char* name, F hook, F& original )
{
	void* trampoline;
	if ( MH_CreateHookApi( L"ntdll", name, reinterpret_cast<void*>( hook ), &trampoline ) != MH_OK ) return false;
	original = reinterpret_cast<F>( trampoline );
	return true;
}

uint32_t InstallFilesystemHooks( HMODULE original, LookupCache* cache, ProxyTelemetry& telemetry )
{
	hooks.cache = cache;
	hooks.telemetry = &telemetry;

	bool invalidation = false;
	if ( cache && MH_Initialize() == MH_OK )
	{
		invalidation = HookNtApi( "NtCreateFile", &Hook_NtCreateFile, hooks.createFile ) &&
			HookNtApi( "NtSetInformationFile", &Hook_NtSetInformationFile, hooks.setInformation ) &&
			HookNtApi( "NtFsControlFile", &Hook_NtFsControlFile, hooks.fsControl ) &&
			MH_EnableHook( MH_ALL_HOOKS ) == MH_OK;
		if ( !invalidation ) MH_Uninitialize();
	}

	bool stat = false, open = false, fopen = false, find = false;
	// Never publish cached lookups unless mutations are covered.
	if ( !cache || invalidation )
	{
		const HMODULE tier0 = GetModuleHandleW( L"tier0.dll" );
		const HMODULE kernel32 = GetModuleHandleW( L"kernel32.dll" );
		stat = PatchImport( original, tier0, "?FioGetBaseFileInfo@@YAHPEBDPEAUFioBaseFileInfo_t@@I@Z",
			&Hook_FioGetBaseFileInfo, hooks.stat );
		open = PatchImport( original, tier0,
			"?FioCreateFile@@YAHPEBDW4EFioAccessFlags@@W4EFioShareFlags@@W4EFioCreateMode@@IPEAPEAX@Z",
			&Hook_FioCreateFile, hooks.open );
		fopen = PatchImport( original, tier0, "V_fopenUTF8", &Hook_V_fopenUTF8, hooks.fopen );
		find = PatchImport( original, kernel32, "FindFirstFileExW", &Hook_FindFirstFileExW, hooks.find );
	}

	const uint32_t mask = ( stat ? HookMask::Stat : 0 ) | ( open ? HookMask::Open : 0 ) |
		( fopen ? HookMask::Fopen : 0 ) | ( find ? HookMask::Find : 0 ) | ( invalidation ? HookMask::Mutation : 0 );
	const char* mode = mask & HookMask::Lookups ? ( cache ? "on" : "off, counting only (SBOX_FSPROXY=count)" ) :
		"OFF (hooks failed)";
	telemetry.Log( "cache %s: FioGetBaseFileInfo=%d FioCreateFile=%d V_fopenUTF8=%d FindFirstFileExW=%d invalidation=%d",
		mode, stat, open, fopen, find, invalidation );
	return mask;
}
