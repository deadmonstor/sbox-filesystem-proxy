#include "platform/windows/path_key.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

static void Require( bool condition, const char* message )
{
	if ( condition ) return;
	std::fprintf( stderr, "%s\n", message );
	std::exit( 1 );
}

template <typename C>
static void CheckKey( const C* path, bool includeLeaf, std::string_view parent, std::string_view leaf,
	std::initializer_list<int> ends )
{
	Key key;
	Require( Normalize( path, key, includeLeaf ) == Norm::Ok, "Expected a cacheable path" );
	Require( std::string_view( key.buf ) == parent && key.len == parent.size(), "Wrong directory key" );
	Require( key.Name() == leaf, "Wrong normalized lookup leaf" );
	Require( key.drive == parent[0] - 'a', "Wrong drive index" );
	Require( std::equal( key.ends, key.ends + key.n, ends.begin(), ends.end() ), "Wrong component prefix ends" );
}

template <typename C>
static void CheckStatus( const C* path, Norm expected )
{
	Key key;
	Require( Normalize( path, key, false ) == expected, "Unexpected lookup path status" );
	Require( Normalize( path, key, true ) == expected, "Unexpected mutation path status" );
}

static void Aliases()
{
	CheckStatus( static_cast<const char*>( nullptr ), Norm::NotLocal );
	CheckStatus( "C:", Norm::NotLocal );
	CheckStatus( R"(\\server\share\a)", Norm::NotLocal );
	CheckStatus( R"(\\?\D:/Dir)", Norm::NotLocal );
	CheckKey( "C://", false, "c:", "", {} );
	CheckKey( R"(D:/Dir\\Sub/FiLE.txt//)", false, R"(d:\dir\sub)", "file.txt", { 6, 10 } );
	CheckKey( LR"(\\?\D:\Dir\\Sub\FiLE.txt\)", true, R"(d:\dir\sub\file.txt)", "", { 6, 10, 19 } );
	CheckStatus( LR"(\\?\D:\Dir\file/)", Norm::Unsupported );
	CheckStatus( R"(D:\Dir\bad?/leaf)", Norm::Unsupported );
	CheckStatus( R"(D:\Dir\./)", Norm::Unsupported );
	CheckStatus( LR"(D:\Dir\..)", Norm::Unsupported );

	// Unsafe leaves must not prevent a missing ancestor from answering, but cannot be keyed for mutations.
	for ( auto leaf : { L"coN.txt", L"Nul x", L"COM0", L"lpt9.txt", L"CONIN$.txt", L"CONOUT$.x", L"file.", L"file ",
		L"Name~1", L"file:stream", L"caf\u00e9.txt", L"file?" } )
	{
		const std::wstring path = L"D:\\Dir\\" + std::wstring( leaf );
		CheckKey( path.c_str(), false, R"(d:\dir)", "", { 6 } );
		Key key;
		Require( Normalize( path.c_str(), key, true ) == Norm::Unsupported, "An unsafe leaf must not be keyed" );
	}
	CheckKey( R"(D:\COM10\console\CONOUT$x)", false, R"(d:\com10\console)", "conout$x", { 8, 16 } );
	CheckKey( "D:\\Dir\\\xc3\xa9", false, R"(d:\dir)", "", { 6 } );
}

static void Limits()
{
	const std::string component( kMaxName - 1, 'x' );
	const std::string dir = "d:\\" + component + '\\' + component + '\\' + component + '\\' + std::string( 252, 'y' );
	Require( dir.size() == kMaxPath - 1, "Test must fill the maximum directory key" );
	CheckKey( dir.c_str(), true, dir, "", { 258, 514, 770, 1023 } );
	CheckKey( ( dir + '\\' + component ).c_str(), false, dir, component, { 258, 514, 770, 1023 } );
	CheckKey( ( dir + '\\' + component + 'x' ).c_str(), false, dir, "", { 258, 514, 770, 1023 } );
	Key key;
	Require( Normalize( ( dir + '\\' + component ).c_str(), key, true ) == Norm::Unsupported,
		"A mutation must not exceed the directory key limit" );
	CheckStatus( ( "d:\\" + component + "x\\file" ).c_str(), Norm::Unsupported );

	std::string deep = "d:";
	for ( int i = 0; i < kMaxDepth; ++i ) deep += "\\x";
	const auto oneMore = deep + "\\leaf";
	Require( Normalize( oneMore.c_str(), key, false ) == Norm::Ok && key.Name() == "leaf" && key.n == kMaxDepth,
		"A lookup leaf must not count toward the directory depth limit" );
	Require( Normalize( oneMore.c_str(), key, true ) == Norm::Unsupported, "Mutations must obey the directory depth limit" );
}

int main()
{
	Aliases();
	Limits();
}
