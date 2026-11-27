#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace PathTree
{
	inline std::string_view Key( const std::string& path ) { return path; }

	template <typename Value>
	std::string_view Key( const std::pair<const std::string, Value>& entry ) { return entry.first; }

	// Paths are pre-normalized by the backend and ordered lexicographically. The callback can drop
	// any borrowed views before the owning key is destroyed. A root ending in Separator is allowed.
	template <char Separator, typename Index, typename BeforeErase>
	std::size_t Erase( Index& index, std::string_view prefix, BeforeErase beforeErase )
	{
		const bool root = prefix.empty() || prefix.back() == Separator;
		std::size_t count = 0;
		for ( auto it = index.lower_bound( prefix ); it != index.end(); )
		{
			const auto path = Key( *it );
			if ( !path.starts_with( prefix ) ) break;
			if ( root || path.size() == prefix.size() || path[prefix.size()] == Separator )
			{
				beforeErase( *it );
				it = index.erase( it );
				++count;
			}
			else ++it;
		}
		return count;
	}

	template <char Separator, typename Index>
	std::size_t Erase( Index& index, std::string_view prefix )
	{
		return Erase<Separator>( index, prefix, []( const auto& ) {} );
	}
}
