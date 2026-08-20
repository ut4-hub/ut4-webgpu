// Open, clean-room definitions for a small set of free functions that
// SimplyStream's own open Core code (e.g. SimplyStreamPlatformMisc.cpp)
// declares 'extern' and calls during engine bootstrap, but whose
// definitions live only in SimplyStream's closed precompiled objects (which
// this build deliberately does not link). Providing open definitions here
// lets GEngineLoop.PreInit() proceed without those closed artifacts.
#include "CoreTypes.h"

// Whether the platform should run in a reduced-parallelism mode on very
// low-core hosts. Safe open default: false (use normal threading). The
// browser reports real core count via navigator.hardwareConcurrency; a
// future refinement can consult FPlatformMisc::NumberOfCores() here.
// Bare DawnRHITest program (WITH_ENGINE=0) only: the full game Core provides
// IsUsingLowCoreCount() itself -> guard to avoid a duplicate symbol.
#if !WITH_ENGINE
bool IsUsingLowCoreCount()
{
	return false;
}
#endif

// ============================================================================
// WNDR BADCOPY DIAG (2026-08-19): linker --wrap guards for bulk mem ops.
// SAFE_HEAP (scalar loads/stores) + STACK_OVERFLOW_CHECK both came back clean,
// so the intermittent pool-worker "memory access out of bounds" is a single
// bulk op (memory.copy/fill) with a corrupt size -- e.g. a count underflow ->
// astronomically large size_t, or a stale/null buffer pointer. These wrappers
// (enabled via -Wl,--wrap=memcpy/memmove/memset) log the offender (op + size +
// dst + src) and abort AT the call so the browser prints the -g2 named stack of
// the exact caller. The 1 GiB ceiling ignores every legitimate copy.
// ============================================================================
#include <emscripten.h>
#include <cstddef>
#include <cstdint>
extern "C" {
void* __real_memcpy(void* Dst, const void* Src, size_t N);
void* __real_memmove(void* Dst, const void* Src, size_t N);

static void WndrCheckCopy(const char* Op, const void* Dst, const void* Src, size_t N)
{
	if (N > (size_t)0x40000000ULL) // 1 GiB ceiling; an underflowed count is ~1.8e19
	{
		EM_ASM({ console.error('WNDR BADCOPY ' + UTF8ToString($0) + ' size=' + $1 + ' dst=' + $2 + ' src=' + $3); },
			Op, (double)N, (double)(uintptr_t)Dst, (double)(uintptr_t)Src);
		abort();
	}
}
void* __wrap_memcpy(void* Dst, const void* Src, size_t N)  { WndrCheckCopy("memcpy", Dst, Src, N);   return __real_memcpy(Dst, Src, N); }
void* __wrap_memmove(void* Dst, const void* Src, size_t N) { WndrCheckCopy("memmove", Dst, Src, N);  return __real_memmove(Dst, Src, N); }
}
