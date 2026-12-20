// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include <dynarmic/interface/halt_reason.h>

#include "core/arm/arm_interface.h"

namespace Core {

constexpr Dynarmic::HaltReason StepThread = Dynarmic::HaltReason::Step;
constexpr Dynarmic::HaltReason DataAbort = Dynarmic::HaltReason::MemoryAbort;
constexpr Dynarmic::HaltReason BreakLoop = Dynarmic::HaltReason::UserDefined2;
constexpr Dynarmic::HaltReason SupervisorCall = Dynarmic::HaltReason::UserDefined3;
constexpr Dynarmic::HaltReason InstructionBreakpoint = Dynarmic::HaltReason::UserDefined4;
constexpr Dynarmic::HaltReason PrefetchAbort = Dynarmic::HaltReason::UserDefined6;

constexpr HaltReason TranslateHaltReason(Dynarmic::HaltReason hr) {
    static_assert(u64(HaltReason::StepThread) == u64(StepThread));
    static_assert(u64(HaltReason::DataAbort) == u64(DataAbort));
    static_assert(u64(HaltReason::BreakLoop) == u64(BreakLoop));
    static_assert(u64(HaltReason::SupervisorCall) == u64(SupervisorCall));
    static_assert(u64(HaltReason::InstructionBreakpoint) == u64(InstructionBreakpoint));
    static_assert(u64(HaltReason::PrefetchAbort) == u64(PrefetchAbort));
    return HaltReason(hr);
}

/// Per-core JIT code cache size for the JITs created afterwards; 0 keeps the default. A full cache
/// is cleared at once together with every block's metadata (links, ranges), so a smaller one
/// bounds the whole JIT's memory at the cost of a recompilation burst each time it fills.
inline std::atomic<u32> g_jit_code_cache_size{};
inline void SetJitCodeCacheSize(u32 bytes) {
    g_jit_code_cache_size.store(bytes, std::memory_order_relaxed);
}
inline u32 JitCodeCacheSize(u32 default_bytes) {
    const u32 bytes = g_jit_code_cache_size.load(std::memory_order_relaxed);
    return bytes != 0 ? bytes : default_bytes;
}

/// Whether JITs created afterwards emit exclusive loads and stores inline through the page table
/// when fastmem is off, instead of calling into the exclusive monitor for each one. Defaults on.
inline std::atomic<bool> g_page_table_exclusives{true};
inline void SetPageTableExclusives(bool enabled) {
    g_page_table_exclusives.store(enabled, std::memory_order_relaxed);
}

/// Whether JITs created afterwards share their page table loads and stores in thunks (off: inline
/// in each block). Defaults on: inline code fills the code caches much sooner.
inline std::atomic<bool> g_page_table_thunks{true};
inline void SetPageTableThunks(bool enabled) {
    g_page_table_thunks.store(enabled, std::memory_order_relaxed);
}

/// Whether a 64-bit guest's IC IVAU drops the code from every core's JIT, as the instruction does
/// on the console (it is broadcast to the inner shareable domain), or only from the core that ran
/// it. Code patched at run time (plugin loaders) keeps running unpatched on the others without it.
inline std::atomic<bool> g_icache_broadcast{true};
inline void SetIcacheBroadcast(bool enabled) {
    g_icache_broadcast.store(enabled, std::memory_order_relaxed);
}

/// Whether processes created afterwards give their 64-bit cores one shared JIT code cache.
/// Defaults off.
inline std::atomic<bool> g_jit_shared_code_cache{false};
inline void SetJitSharedCodeCache(bool enabled) {
    g_jit_shared_code_cache.store(enabled, std::memory_order_relaxed);
}

} // namespace Core
