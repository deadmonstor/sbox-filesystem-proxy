#pragma once

#include <windows.h>
#include <cstdint>

class LookupCache;
class ProxyTelemetry;

#if SBOX_PROXY_LOGS
// A null cache installs lookup instrumentation only.
uint32_t InstallFilesystemHooks( HMODULE original, LookupCache* cache, ProxyTelemetry& telemetry );
#else
uint32_t InstallFilesystemHooks( HMODULE original, LookupCache& cache );
#endif
