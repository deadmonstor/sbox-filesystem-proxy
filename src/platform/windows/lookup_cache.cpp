#include "lookup_cache.h"
#include "path_key.h"
#if SBOX_PROXY_LOGS
#include "proxy_telemetry.h"
#endif

#include <iterator>
#include <utility>

constexpr size_t kMaxNamesPerListing = 50000;

void LookupCache::OnNameAppeared( std::string_view key, Origin origin, uint64_t genBefore )
{
	if ( exiting_.load( std::memory_order_relaxed ) ) return;

	AcquireSRWLockExclusive( &lock_ );
	cache_.OnNameAppeared( key, origin == Origin::CreatedDirectory ? std::optional( genBefore ) : std::nullopt );
	ReleaseSRWLockExclusive( &lock_ );
}

void LookupCache::InvalidateVolume( int drive )
{
	if ( exiting_.load( std::memory_order_relaxed ) ) return;

	AcquireSRWLockExclusive( &lock_ );
	if ( drive < 0 ) cache_.Invalidate( {} );
	else
	{
		const char root[]{ static_cast<char>( 'a' + drive ), ':', 0 };
		cache_.Invalidate( root );
	}
	ReleaseSRWLockExclusive( &lock_ );
}

void LookupCache::BeginShutdown()
{
	exiting_.store( true, std::memory_order_relaxed );
}

LookupCache::Answer LookupCache::CachedAnswer( const Key& k )
{
	if ( k.n == 0 || !cache_.MayHaveAnswers() ) return Answer::None;

	const auto leaf = k.nameLen > 0 ? std::string_view( k.name, k.nameLen ) : std::string_view();
	AcquireSRWLockShared( &lock_ );
	const auto answer = cache_.Lookup( { k.buf, k.len }, { k.ends, static_cast<size_t>( k.n ) }, leaf );
	ReleaseSRWLockShared( &lock_ );
#if !SBOX_PROXY_LOGS
	if ( answer != Answer::None ) fastMisses_.fetch_add( 1, std::memory_order_relaxed );
#endif
	return answer;
}

// Volume watches


void LookupCache::OnVolumeEvent( int drive, const FILE_NOTIFY_INFORMATION* info )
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

DWORD WINAPI LookupCache::WatchThreadEntry( void* context )
{
	auto& volume = *static_cast<Volume*>( context );
	volume.owner->WatchVolume( volume );
	return 0;
}

void LookupCache::WatchVolume( Volume& vol )
{
	const int drive = vol.drive;
	wchar_t root[] = L"\\\\?\\A:\\";
	root[4] = static_cast<wchar_t>( L'A' + drive );

	HANDLE dir = CreateFileW( root, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr );
	HANDLE event = CreateEventW( nullptr, TRUE, FALSE, nullptr );
	// ReadDirectoryChangesW requires DWORD alignment.
	constexpr DWORD kBufferBytes = 256 * 1024;
	auto* buffer = static_cast<DWORD*>( HeapAlloc( GetProcessHeap(), 0, kBufferBytes ) );
	DWORD error = 0;

	if ( dir == INVALID_HANDLE_VALUE || !event ) error = ERROR_OPEN_FAILED;
	else if ( !buffer ) error = ERROR_NOT_ENOUGH_MEMORY;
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
#if SBOX_PROXY_LOGS
	telemetry_.Log( "watch on %c: stopped (error %lu); nothing on it is cached any more", 'A' + drive, error );
#endif
	if ( dir != INVALID_HANDLE_VALUE ) CloseHandle( dir );
	if ( event ) CloseHandle( event );
	if ( buffer ) HeapFree( GetProcessHeap(), 0, buffer );
}

bool LookupCache::EnsureVolumeWatched( int drive )
{
	Volume& vol = volumes_[drive];
	const VolumeState state = vol.state.load();
	if ( state == VolArmed ) return true;
	if ( state == VolFailed ) return false;

	AcquireSRWLockExclusive( &volumeLock_ );
	if ( vol.state.load() == VolNone )
	{
		wchar_t root[] = L"A:\\";
		root[0] = static_cast<wchar_t>( L'A' + drive );
		vol.armed = CreateEventW( nullptr, TRUE, FALSE, nullptr );
		HANDLE thread = nullptr;
		if ( GetDriveTypeW( root ) == DRIVE_FIXED && vol.armed )
		{
			vol.owner = this;
			vol.drive = drive;
			vol.state.store( VolStarting );
			thread = CreateThread( nullptr, 64 * 1024, WatchThreadEntry, &vol,
				STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr );
		}
		if ( thread ) CloseHandle( thread );
		else vol.state.store( VolFailed );
	}
	ReleaseSRWLockExclusive( &volumeLock_ );

	// Bounded in case we're inside the loader lock and the new thread can't start yet.
	if ( vol.state.load() == VolStarting ) WaitForSingleObject( vol.armed, 2000 );
	return vol.state.load() == VolArmed;
}

// Learning

// An existing directory whose children we can key: no link, SUBST or 8.3 name in its path (the final path matches),
// and neither it nor any parent is case-sensitive. `dir` is a key ("d:" for the root).
bool LookupCache::DirIsCacheable( std::string_view dir, uint64_t generation )
{
	AcquireSRWLockShared( &lock_ );
	if ( Generation() != generation )
	{
		ReleaseSRWLockShared( &lock_ );
		return false;
	}
	const auto known = cache_.DirectoryVerdict( dir );
	ReleaseSRWLockShared( &lock_ );
	if ( known ) return *known;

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
		bool caseInsensitive = GetFileInformationByHandleEx( h, FileCaseSensitiveInfo, &cs, sizeof( cs ) ) &&
			!( cs.Flags & FILE_CS_FLAG_CASE_SENSITIVE_DIR );
		CloseHandle( h );

		const wchar_t* f = final;
		if ( n >= 4 && wcsncmp( f, L"\\\\?\\", 4 ) == 0 )
		{
			f += 4;
			n -= 4;
		}
		size_t expect = dir.size() + ( isRoot ? 1 : 0 );
		ok = caseInsensitive && n == expect;
		for ( size_t i = 0; ok && i < dir.size(); i++ )
			ok = f[i] < 0x80 && LowerAscii( f[i] ) == dir[i];
	}

	if ( ok && !isRoot ) ok = DirIsCacheable( ParentOf( dir ), generation );

	AcquireSRWLockExclusive( &lock_ );
	if ( Generation() == generation ) cache_.RecordDirectoryVerdict( dir, ok );
	else ok = false;
	ReleaseSRWLockExclusive( &lock_ );
	return ok;
}

// The OS said ERROR_PATH_NOT_FOUND for k's file: some parent is missing. Find the first missing one and cache it.
void LookupCache::LearnMissingDir( const Key& k )
{
	if ( k.n == 0 || !EnsureVolumeWatched( k.drive ) ) return;
	const uint64_t generation = Generation();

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
	if ( !DirIsCacheable( parent, generation ) ) return;

	AcquireSRWLockExclusive( &lock_ );
	if ( volumes_[k.drive].state.load() == VolArmed && Generation() == generation )
		cache_.RecordMissingDirectory( missing );
	ReleaseSRWLockExclusive( &lock_ );
}

bool LookupCache::ListDirectory( std::string_view dir, NameSet& names )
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
	const DWORD error = ok ? GetLastError() : ERROR_SUCCESS;
	FindClose( h );
	return ok && error == ERROR_NO_MORE_FILES;
}

void LookupCache::LearnListing( const Key& k )
{
	if ( k.n == 0 || k.nameLen <= 0 ) return;
	std::string_view dir( k.buf, k.ends[k.n - 1] );

	AcquireSRWLockExclusive( &lock_ );
	const bool needsListing = cache_.NeedsListing( dir );
	ReleaseSRWLockExclusive( &lock_ );
	if ( !needsListing || !EnsureVolumeWatched( k.drive ) ) return;

	const uint64_t generation = Generation();
	NameSet names;
	bool listed = DirIsCacheable( dir, generation ) && ListDirectory( dir, names );

	AcquireSRWLockExclusive( &lock_ );
	if ( volumes_[k.drive].state.load() == VolArmed && Generation() == generation )
	{
		if ( listed ) cache_.RecordListing( dir, std::move( names ) );
		else cache_.SkipListing( dir );
	}
	ReleaseSRWLockExclusive( &lock_ );
}

void LookupCache::Learn( const Key& k, DWORD error )
{
	DWORD savedError = GetLastError();
	if ( error == ERROR_PATH_NOT_FOUND ) LearnMissingDir( k );
	else if ( error == ERROR_FILE_NOT_FOUND ) LearnListing( k );
	SetLastError( savedError );
}
