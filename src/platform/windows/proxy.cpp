#include "filesystem_hooks.h"
#include "lookup_cache.h"
#include "proxy_stats.h"
#if SBOX_PROXY_LOGS
#include "proxy_telemetry.h"
#endif

#include <atomic>
#include <cstdio>
#include <iterator>
#include <mutex>

// The assembly thunks read these slots directly. Their order must match thunks.asm.
extern "C" void* g_proxyTargets[5] = {};

namespace
{
	constexpr const char* ExportNames[]{
		"CreateInterface", "BinaryProperties_GetValue", "GetResourceManifestCount", "GetResourceManifests",
		"InstallSchemaBindings"
	};
	static_assert( std::size( ExportNames ) == std::size( g_proxyTargets ) );

	enum class Mode { ForwardOnly, Count, Cache };

	struct Config
	{
		Mode mode;
#if SBOX_PROXY_LOGS
		bool diagnostics;
		bool snapshots;
#endif
	};

#if SBOX_PROXY_LOGS
	bool EnvironmentFlag( const wchar_t* name )
	{
		wchar_t value[4];
		const auto length = GetEnvironmentVariableW( name, value, static_cast<DWORD>( std::size( value ) ) );
		return length > 0 && length < std::size( value ) && value[0] == L'1';
	}
#endif

	Config ReadConfig()
	{
		wchar_t value[16];
		const auto length = GetEnvironmentVariableW( L"SBOX_FSPROXY", value, static_cast<DWORD>( std::size( value ) ) );
		const bool set = length > 0 && length < std::size( value );
		const auto* commandLine = GetCommandLineW();
		const bool disabled = ( set && value[0] == L'0' ) || ( commandLine && wcsstr( commandLine, L"-nofsproxy" ) );
		const bool count = set && _wcsicmp( value, L"count" ) == 0;
#if SBOX_PROXY_LOGS
		const bool diagnostics = EnvironmentFlag( L"SBOX_FSPROXY_DIAG" );
		const Mode mode = disabled ? Mode::ForwardOnly : count ? Mode::Count : Mode::Cache;
		return { mode, diagnostics, diagnostics || EnvironmentFlag( L"SBOX_FSPROXY_SNAPSHOT" ) };
#else
		return { disabled || count ? Mode::ForwardOnly : Mode::Cache };
#endif
	}

	[[noreturn]] void Fatal( const wchar_t* what )
	{
		wchar_t text[512];
		swprintf_s( text, L"filesystem_stdio proxy: %s\n\nRun uninstall.bat or Setup.bat to restore the original DLL.", what );
		MessageBoxW( nullptr, text, L"s&box", MB_ICONERROR | MB_OK );
		ExitProcess( 1 );
	}

	class ProxyRuntime
	{
	public:
		ProxyRuntime( HMODULE module, const wchar_t* binDir )
			: module_( module ), config_( ReadConfig() )
#if SBOX_PROXY_LOGS
			, cache_( telemetry_ )
#endif
		{
			wcscpy_s( binDir_, binDir );
#if SBOX_PROXY_LOGS
			telemetry_.Initialize( binDir_ );
#endif
		}

		void* Resolve( int index )
		{
			std::call_once( initialize_, [this] { LoadOriginal(); } );
			return g_proxyTargets[index];
		}

		SboxFsProxyStats ReadStats() const
		{
			const auto& stats = cache_.Stats();
#if SBOX_PROXY_LOGS
			const auto fastMisses = telemetry_.FastMisses();
#else
			const auto fastMisses = cache_.FastMisses();
#endif
			return { fastMisses, stats.learned.load(), stats.invalidations.load(), stats.volumeResets.load(),
				stats.missingCount.load(), config_.mode != Mode::ForwardOnly, hooksInstalled_.load(), stats.listingCount.load() };
		}

		void Shutdown()
		{
			if ( !original_ ) return;
			cache_.BeginShutdown();
#if SBOX_PROXY_LOGS
			telemetry_.LogExit( cache_ );
#endif
		}

	private:
		void LoadOriginal()
		{
			// The detours and their background threads must not outlive this DLL.
			HMODULE pinned;
			if ( !GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
				reinterpret_cast<LPCWSTR>( module_ ), &pinned ) )
				Fatal( L"could not pin the proxy for the lifetime of the process." );

			wchar_t path[MAX_PATH];
			if ( swprintf_s( path, L"%sfilesystem_stdio_original.dll", binDir_ ) < 0 ) Fatal( L"path too long" );
			original_ = LoadLibraryExW( path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
			if ( !original_ ) Fatal( L"filesystem_stdio_original.dll could not be loaded." );

#if SBOX_PROXY_LOGS
			if ( config_.mode == Mode::ForwardOnly )
			{
				telemetry_.Log( "cache off (SBOX_FSPROXY=0 or -nofsproxy): forwarding only" );
			}
			else
			{
				if ( config_.snapshots ) telemetry_.StartSnapshots( cache_, config_.diagnostics );
				hooksInstalled_.store( InstallFilesystemHooks( original_, config_.mode == Mode::Cache ? &cache_ : nullptr,
					telemetry_ ) );
			}
#else
			if ( config_.mode == Mode::Cache ) hooksInstalled_.store( InstallFilesystemHooks( original_, cache_ ) );
#endif

			for ( size_t i = 0; i < std::size( ExportNames ); ++i )
			{
				auto* target = reinterpret_cast<void*>( GetProcAddress( original_, ExportNames[i] ) );
				if ( !target ) Fatal( L"filesystem_stdio_original.dll is missing an export." );
				std::atomic_ref<void*>( g_proxyTargets[i] ).store( target );
			}
		}

		HMODULE module_;
		HMODULE original_ = nullptr;
		wchar_t binDir_[MAX_PATH];
		Config config_;
		std::once_flag initialize_;
		std::atomic<uint32_t> hooksInstalled_{};
#if SBOX_PROXY_LOGS
		ProxyTelemetry telemetry_;
#endif
		LookupCache cache_;
	};

	// Process-lifetime: Windows may stop workers in the middle of mutating a container before detach.
	ProxyRuntime* runtime;
}

extern "C" void* ProxyResolve( int index )
{
	return runtime->Resolve( index );
}

extern "C" void SboxFsProxy_GetStats( SboxFsProxyStats* out )
{
	*out = runtime->ReadStats();
}

BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, LPVOID reserved )
{
	if ( reason == DLL_PROCESS_ATTACH )
	{
		wchar_t binDir[MAX_PATH];
		const auto length = GetModuleFileNameW( instance, binDir, static_cast<DWORD>( std::size( binDir ) ) );
		if ( !length || length >= std::size( binDir ) ) return FALSE;
		auto* slash = wcsrchr( binDir, L'\\' );
		if ( !slash ) return FALSE;
		slash[1] = 0;
		DisableThreadLibraryCalls( instance );
		runtime = new ProxyRuntime( instance, binDir );
	}
	else if ( reason == DLL_PROCESS_DETACH && runtime )
	{
		if ( reserved ) runtime->Shutdown();
		else delete runtime; // explicit unload is only possible before Resolve pins the module
	}
	return TRUE;
}
