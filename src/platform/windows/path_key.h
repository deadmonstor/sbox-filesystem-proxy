#pragma once

#include <cstddef>
#include <initializer_list>
#include <string_view>

// A key is a lowercase ASCII drive path with backslashes and no trailing slash.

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
inline bool IsDeviceName( const char* name, int len )
{
	int base = 0;
	while ( base < len && name[base] != '.' && name[base] != ' ' ) base++;
	std::string_view b( name, base );
	if ( b == "con" || b == "prn" || b == "aux" || b == "nul" || b == "conin$" || b == "conout$" ) return true;
	return base == 4 && ( b.substr( 0, 3 ) == "com" || b.substr( 0, 3 ) == "lpt" ) && b[3] >= '0' && b[3] <= '9';
}

// Lowercases a file name a directory listing can answer for into out; -1 if it isn't one.
template <typename C>
int PlainName( const C* p, size_t len, char* out )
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
Norm Normalize( const C* p, Key& k, bool keyLast )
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
		k.buf[len++] = '\\';
		if ( PlainName( p + start, clen, k.buf + len ) < 0 ) return Norm::Unsupported;
		len += clen;
		k.ends[k.n++] = static_cast<int>( len );
		i = next;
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


