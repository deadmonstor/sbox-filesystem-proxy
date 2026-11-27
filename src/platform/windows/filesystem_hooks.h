#pragma once

#include <windows.h>
#include <cstdint>

class LookupCache;
class ProxyTelemetry;

// A null cache installs lookup instrumentation only. The DLL keeps these objects alive until exit.
uint32_t InstallFilesystemHooks( HMODULE original, LookupCache* cache, ProxyTelemetry& telemetry );
