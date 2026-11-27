#pragma once

#include <array>
#include <cstddef>
#include <initializer_list>
#include <string_view>

// A key is a lowercase ASCII drive path with backslashes and no trailing slash.

constexpr size_t kMaxPath = 1024;
constexpr int kMaxDepth = 64;
constexpr int kMaxName = 256;

struct Key
{
	// Keep the lookup leaf after the directory key's terminator so neither needs copying.
	char buf[kMaxPath + kMaxName];
	int ends[kMaxDepth]; // ends[i]: length of the prefix that ends with directory component i
	int n = 0;
	int drive = -1;      // 0 = a:, -1 = no drive
	size_t len = 0;
	size_t nameLen = 0;

	std::string_view Name() const { return { buf + len + 1, nameLen }; }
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

static inline constexpr char LowerAscii( unsigned c )
{
	return static_cast<char>( c >= 'A' && c <= 'Z' ? c + 32 : c );
}

inline constexpr auto kPlainAscii = [] {
	std::array<char, 128> table{};
	for ( unsigned c = 0x20; c < table.size(); ++c ) table[c] = LowerAscii( c );
	for ( unsigned c : std::string_view( ":*?\"<>|~\\/" ) ) table[c] = 0;
	return table;
}();

// CON, PRN, AUX, NUL, COM0-9, LPT0-9 (with any extension) and CONIN$/CONOUT$ open devices, not files.
inline bool IsDeviceName( const char* name, size_t len )
{
	switch ( name[0] )
	{
		case 'a': case 'c': case 'l': case 'n': case 'p': break;
		default: return false;
	}
	size_t base = 1;
	while ( base < len && base < 8 && name[base] != '.' && name[base] != ' ' ) ++base;
	if ( base == 8 ) return false; // No reserved base exceeds seven bytes.
	std::string_view b( name, base );
	if ( b == "con" || b == "prn" || b == "aux" || b == "nul" || b == "conin$" || b == "conout$" ) return true;
	return base == 4 && ( b.substr( 0, 3 ) == "com" || b.substr( 0, 3 ) == "lpt" ) && b[3] >= '0' && b[3] <= '9';
}

// Include the leaf in the key for mutations; keep it separate for lookups.
template <typename C>
Norm Normalize( const C* p, Key& k, bool keyLast )
{
	k.n = 0;
	k.len = 0;
	k.drive = -1;
	k.nameLen = 0;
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
	p += i + 3;
	while ( IsSep( *p, verbatim ) ) ++p;

	while ( *p )
	{
		char* out = k.buf + len + 1;
		size_t clen = 0;
		for ( ; clen < kMaxName - 1; ++clen )
		{
			const unsigned c = static_cast<unsigned>( p[clen] );
			if ( c >= kPlainAscii.size() || !kPlainAscii[c] ) break;
			out[clen] = kPlainAscii[c];
		}
		p += clen;

		// A bad leaf may still use the directory key, but a bad directory cannot.
		const C* end = p;
		while ( *end && *end != '\\' && *end != '/' ) ++end;
		if ( verbatim && *end == '/' ) return Norm::Unsupported;
		const bool complete = end == p;
		p = end;
		while ( IsSep( *p, verbatim ) ) ++p;

		if ( complete && ( clen == 1 || ( clen == 2 && out[1] == '.' ) ) && out[0] == '.' )
			return Norm::Unsupported;

		// Win32 strips a trailing dot or space; don't key an alias.
		const bool plain = complete && clen != 0 && out[clen - 1] != '.' && out[clen - 1] != ' ' && !IsDeviceName( out, clen );
		if ( !*p && !keyLast )
		{
			if ( plain ) k.nameLen = clen;
			break;
		}

		if ( !plain || len + 1 + clen >= kMaxPath || k.n >= kMaxDepth ) return Norm::Unsupported;
		k.buf[len] = '\\';
		len += 1 + clen;
		k.ends[k.n++] = static_cast<int>( len );
	}

	k.len = len;
	k.buf[len] = 0;
	return Norm::Ok;
}

inline int ToWideVerbatim( std::string_view key, bool trailingSlash, wchar_t* out, size_t cap )
{
	if ( key.size() + 7 > cap ) return 0;
	int n = 0;
	for ( wchar_t c : { L'\\', L'\\', L'?', L'\\' } ) out[n++] = c;
	for ( char c : key ) out[n++] = static_cast<wchar_t>( c );
	if ( trailingSlash ) out[n++] = L'\\';
	out[n] = 0;
	return n;
}

inline std::string_view ParentOf( std::string_view key )
{
	size_t slash = key.rfind( '\\' );
	return slash == std::string_view::npos ? std::string_view() : key.substr( 0, slash );
}


