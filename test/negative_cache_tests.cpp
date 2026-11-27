#include "negative_cache.h"

#include <array>
#include <cstdio>
#include <cstdlib>

using Answer = NegativeCache::Answer;

static void Require( bool condition, const char* message )
{
	if ( condition ) return;
	std::fprintf( stderr, "%s\n", message );
	std::exit( 1 );
}

static void DirectoryInvalidation()
{
	NegativeCache cache( '/' );
	cache.RecordMissingDirectory( "/mods/kit/missing" );
	cache.RecordMissingDirectory( "/mods/kit2/missing" );
	Require( cache.Lookup( "/mods/kit/missing", std::array{ 5, 9, 17 }, "file" ) == Answer::PathNotFound,
		"A missing parent must answer the lookup" );
	cache.OnNameAppeared( "/mods/kit" );
	Require( cache.Lookup( "/mods/kit/missing", std::array{ 5, 9, 17 }, "file" ) == Answer::None,
		"A replacement must discard cached children" );
	Require( cache.Lookup( "/mods/kit2/missing", std::array{ 5, 10, 18 }, "file" ) == Answer::PathNotFound,
		"A sibling with a shared prefix must survive invalidation" );
	cache.Invalidate( "/" );
	Require( cache.Lookup( "/mods/kit2/missing", std::array{ 5, 10, 18 }, "file" ) == Answer::None,
		"A POSIX root invalidation must include all descendants" );
}

static void ListingInvalidation()
{
	NegativeCache cache( '\\' );
	cache.RecordListing( "d:\\maps", { "existing" } );
	Require( cache.Lookup( "d:\\maps", std::array{ 7 }, "new" ) == Answer::FileNotFound,
		"A missing name in a complete listing must answer the lookup" );
	Require( cache.Lookup( "d:\\maps\\other", std::array{ 7, 13 }, "map" ) == Answer::PathNotFound,
		"A directory absent from its parent's listing must answer the lookup" );
	Require( cache.Lookup( "d:\\maps", std::array{ 7 }, "existing" ) == Answer::None,
		"An existing name must still go to disk" );
	cache.OnNameAppeared( "d:\\maps\\new" );
	Require( cache.Lookup( "d:\\maps", std::array{ 7 }, "new" ) == Answer::None,
		"A new name must not remain a cached miss" );
}

static void FreshDirectory()
{
	NegativeCache cache( '/' );
	cache.RecordDirectoryVerdict( "/maps", true );
	const auto beforeCreate = cache.Generation();
	cache.OnNameAppeared( "/maps/settled/file" );
	cache.OnNameAppeared( "/maps/settled", beforeCreate );
	Require( cache.Lookup( "/maps/settled", std::array{ 5, 13 }, "file" ) == Answer::None,
		"An intervening child creation must prevent an empty listing" );
	cache.OnNameAppeared( "/maps/fresh", cache.Generation() );
	Require( cache.Lookup( "/maps/fresh", std::array{ 5, 11 }, "file" ) == Answer::FileNotFound,
		"A fresh directory with no intervening changes can answer misses" );
}

int main()
{
	DirectoryInvalidation();
	ListingInvalidation();
	FreshDirectory();
}
