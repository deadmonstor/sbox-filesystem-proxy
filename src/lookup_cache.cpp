#include "lookup_cache.h"
#include "path_key.h"
#include "proxy_log.h"

#include <iterator>
#include <utility>

constexpr size_t kMaxMissing = 200000;
constexpr size_t kMaxVerdicts = 50000;
constexpr size_t kMaxNamesPerListing = 50000;
constexpr size_t kMaxListedNames = 2000000;
constexpr uint32_t kListAfterMisses = 2;   // list a directory once this many names were missing from it
constexpr uint32_t kUnlistable = 0xffffffff;


static bool StartsWithDir( std::string_view s, std::string_view prefix )
{
	return s.size() >= prefix.size() && s.compare( 0, prefix.size(), prefix ) == 0 &&
		( s.size() == prefix.size() || s[prefix.size()] == '\\' );
}

static std::string_view KeyOf( const std::string& s ) { return s; }
template <typename V>
static std::string_view KeyOf( const std::pair<const std::string, V>& p ) { return p.first; }

// Erases `prefix` and its descendants, calling onErase before destroying each key.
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

size_t LookupCache::EraseMissingUnder( std::string_view prefix )
{
	return EraseUnder( missing_, prefix, [this]( const std::string& key ) { missingIndex_.erase( key ); } );
}

size_t LookupCache::EraseListingsUnder( std::string_view prefix )
{
	return EraseUnder( listings_, prefix, [this]( auto& entry ) {
		listedNames_ -= entry.second.size();
		listingIndex_.erase( entry.first );
	} );
}

void LookupCache::ClearListings()
{
	listingIndex_.clear();
	listings_.clear();
	listedNames_ = 0;
}

LookupCache::NameSet* LookupCache::FindListing( std::string_view dir )
{
	auto it = listingIndex_.find( dir );
	return it == listingIndex_.end() ? nullptr : it->second;
}

// lock_ held exclusively.
void LookupCache::SetListing( std::string_view dir, NameSet&& names )
{
	if ( listedNames_ + names.size() > kMaxListedNames || listings_.size() >= kMaxVerdicts ) ClearListings();
	auto it = listings_.lower_bound( dir );
	if ( it == listings_.end() || it->first != dir )
		it = listings_.emplace_hint( it, std::string( dir ), NameSet() );
	listedNames_ -= it->second.size();
	it->second = std::move( names );
	listedNames_ += it->second.size();
	listingIndex_.try_emplace( it->first, &it->second );
}

void LookupCache::UpdateCounts()
{
	stats_.missingCount.store( missing_.size(), std::memory_order_relaxed );
	stats_.listingCount.store( listings_.size(), std::memory_order_relaxed );
}


// True if the ring accounts for every change in [from, to) and none appeared directly in dir.
bool LookupCache::NothingAppearedIn( std::string_view dir, uint64_t from, uint64_t to ) const
{
	if ( to - from > kRecentAppearances ) return false;
	size_t hash = NameHash{}( dir );
	for ( uint64_t g = from; g < to; g++ )
	{
		const RecentAppearance& recent = recentAppearances_[g % kRecentAppearances];
		if ( recent.generation != g || recent.parentHash == hash ) return false; // unknown (volume reset), or a child
	}
	return true;
}

// Drop entries at or below the destination and add its name to the parent's listing.
void LookupCache::OnNameAppeared( std::string_view key, Origin origin, uint64_t genBefore )
{
	if ( exiting_.load( std::memory_order_relaxed ) ) return;

	AcquireSRWLockExclusive( &lock_ );
	const uint64_t previous = generation_.fetch_add( 1 );
	const auto parent = ParentOf( key );
	recentAppearances_[previous % kRecentAppearances] = { previous, NameHash{}( parent ) };

	size_t erased = EraseMissingUnder( key ) + EraseListingsUnder( key );
	EraseUnder( dirOk_, key );
	EraseUnder( dirMisses_, key );
	if ( NameSet* names = FindListing( parent ) )
	{
		if ( names->emplace( key.substr( parent.size() + 1 ) ).second ) ++listedNames_;
	}
	if ( origin == Origin::CreatedDirectory && NothingAppearedIn( key, genBefore, previous ) )
	{
		const auto ok = dirOk_.find( parent );
		if ( ok != dirOk_.end() && ok->second )
		{
			if ( dirOk_.size() >= kMaxVerdicts ) dirOk_.clear();
			dirOk_.try_emplace( std::string( key ), true );
			SetListing( key, NameSet() );
		}
	}
	UpdateCounts();
	ReleaseSRWLockExclusive( &lock_ );
	if ( erased ) stats_.invalidations.fetch_add( 1, std::memory_order_relaxed );
}

void LookupCache::InvalidateVolume( int drive )
{
	// A learner must not be able to start in the generation we are about to invalidate.
	if ( exiting_.load( std::memory_order_relaxed ) ) return;

	AcquireSRWLockExclusive( &lock_ );
	generation_.fetch_add( 1 );
	if ( drive < 0 )
	{
		missingIndex_.clear();
		missing_.clear();
		ClearListings();
		dirOk_.clear();
		dirMisses_.clear();
	}
	else
	{
		char root[3] = { static_cast<char>( 'a' + drive ), ':', 0 };
		EraseMissingUnder( root );
		EraseListingsUnder( root );
		EraseUnder( dirOk_, root );
		EraseUnder( dirMisses_, root );
	}
	UpdateCounts();
	ReleaseSRWLockExclusive( &lock_ );
	stats_.volumeResets.fetch_add( 1, std::memory_order_relaxed );
}

void LookupCache::BeginShutdown()
{
	exiting_.store( true, std::memory_order_relaxed );
}

LookupCache::Answer LookupCache::CachedAnswer( const Key& k )
{
	if ( k.n == 0 ) return Answer::None;
	bool missing = stats_.missingCount.load( std::memory_order_relaxed ) != 0;
	bool listings = stats_.listingCount.load( std::memory_order_relaxed ) != 0;
	if ( !missing && !listings ) return Answer::None;

	Answer answer = Answer::None;
	AcquireSRWLockShared( &lock_ );
	// Each directory in the path: known missing, or absent from its parent's listing.
	for ( int i = k.n - 1; i >= 0 && answer == Answer::None; i-- )
	{
		std::string_view dir( k.buf, static_cast<size_t>( k.ends[i] ) );
		if ( missing && missingIndex_.contains( dir ) )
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
	ReleaseSRWLockShared( &lock_ );
	return answer;
}

// ---------------------------------------------------------------------------------------------------------------------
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
	// DWORD-aligned as ReadDirectoryChangesW requires. File names change far more often than directory names.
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
	Log( "watch on %c: stopped (error %lu); nothing on it is cached any more", 'A' + drive, error );
	if ( dir != INVALID_HANDLE_VALUE ) CloseHandle( dir );
	if ( event ) CloseHandle( event );
	if ( buffer ) HeapFree( GetProcessHeap(), 0, buffer );
}

// True once changes on the volume are being watched. The first call per volume starts the watch and waits for it.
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

// ---------------------------------------------------------------------------------------------------------------------
// Learning

// An existing directory whose children we can key: no link, SUBST or 8.3 name in its path (the final path matches),
// and neither it nor any parent is case-sensitive. `dir` is a key ("d:" for the root).
bool LookupCache::DirIsCacheable( std::string_view dir, uint64_t generation )
{
	AcquireSRWLockShared( &lock_ );
	if ( generation_.load() != generation )
	{
		ReleaseSRWLockShared( &lock_ );
		return false;
	}
	auto it = dirOk_.find( dir );
	int known = it == dirOk_.end() ? -1 : it->second;
	ReleaseSRWLockShared( &lock_ );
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
	if ( generation_.load() == generation )
	{
		if ( dirOk_.size() >= kMaxVerdicts ) dirOk_.clear();
		dirOk_.try_emplace( std::string( dir ), ok );
	}
	else ok = false;
	ReleaseSRWLockExclusive( &lock_ );
	return ok;
}

// The OS said ERROR_PATH_NOT_FOUND for k's file: some parent is missing. Find the first missing one and cache it.
void LookupCache::LearnMissingDir( const Key& k )
{
	if ( k.n == 0 || !EnsureVolumeWatched( k.drive ) ) return;
	const uint64_t generation = Generation();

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
	if ( !DirIsCacheable( parent, generation ) ) return;

	AcquireSRWLockExclusive( &lock_ );
	if ( volumes_[k.drive].state.load() == VolArmed && Generation() == generation )
	{
		if ( missing_.size() >= kMaxMissing )
		{
			missingIndex_.clear();
			missing_.clear();
		}
		auto [it, added] = missing_.emplace( missing );
		if ( added )
		{
			missingIndex_.insert( *it );
			stats_.learned.fetch_add( 1, std::memory_order_relaxed );
		}
		UpdateCounts();
	}
	ReleaseSRWLockExclusive( &lock_ );
}

// Every name in `dir`, lowercased. False if it can't be listed, has a non-ASCII name, or is too big.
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

// The OS said ERROR_FILE_NOT_FOUND for k's file: its directory exists. List the directory once enough of its names
// were looked up and missing.
void LookupCache::LearnListing( const Key& k )
{
	if ( k.n == 0 || k.nameLen <= 0 ) return;
	std::string_view dir( k.buf, k.ends[k.n - 1] );

	AcquireSRWLockExclusive( &lock_ );
	uint32_t misses = 0;
	if ( !FindListing( dir ) )
	{
		auto it = dirMisses_.find( dir );
		if ( it == dirMisses_.end() )
		{
			if ( dirMisses_.size() >= kMaxVerdicts ) dirMisses_.clear();
			it = dirMisses_.try_emplace( std::string( dir ), 0 ).first;
		}
		if ( it->second != kUnlistable ) misses = ++it->second;
	}
	ReleaseSRWLockExclusive( &lock_ );
	if ( misses < kListAfterMisses || !EnsureVolumeWatched( k.drive ) ) return;

	const uint64_t generation = Generation();
	NameSet names;
	bool listed = DirIsCacheable( dir, generation ) && ListDirectory( dir, names );

	AcquireSRWLockExclusive( &lock_ );
	if ( volumes_[k.drive].state.load() == VolArmed && Generation() == generation )
	{
		if ( listed )
		{
			SetListing( dir, std::move( names ) );
			stats_.listingsBuilt.fetch_add( 1, std::memory_order_relaxed );
			UpdateCounts();
		}
		else if ( auto it = dirMisses_.find( dir ); it != dirMisses_.end() )
		{
			it->second = kUnlistable;
		}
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
