// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstring>
#include <string_view>
#include <utility>

#include "common/host_memory.h"
#include "common/permafrost.h"
#include "common/settings.h"
#include "core/arm/cpu_profile.h"
#include "core/arm/debug.h"
#include "core/arm/dynarmic/arm_dynarmic.h"
#include "core/arm/dynarmic/arm_dynarmic_64.h"
#include "core/arm/dynarmic/dynarmic_exclusive_monitor.h"
#include "core/arm/dynarmic/jit_prewarm_owner.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/jit_profile.h"

namespace Core {

using namespace Common::Literals;

DynarmicCallbacks64::DynarmicCallbacks64(ArmDynarmic64& parent, Kernel::KProcess* process)
    : m_parent{parent}, m_memory(process->GetMemory())
    , m_process(process), m_debugger_enabled{parent.m_system.DebuggerEnabled()}
    , m_check_memory_access{m_debugger_enabled || !Settings::values.cpuopt_ignore_memory_aborts.GetValue()}
{}

u64 DynarmicCallbacks64::MemoryRead(u64 vaddr, size_t size) {
    const CpuProfile::CallbackTimer read_timer{m_parent.m_core_index, true};
    CpuProfile::Add(m_parent.m_core_index, CpuProfile::Counter::Reads);
    CheckMemoryAccess(vaddr, size, Kernel::DebugWatchpointType::Read);
    u64 value{};
    switch (size) {
    case sizeof(u64): value = m_memory.Read64(vaddr); break;
    case sizeof(u32): value = m_memory.Read32(vaddr); break;
    case sizeof(u16): value = m_memory.Read16(vaddr); break;
    case sizeof(u8): value = m_memory.Read8(vaddr); break;
    default: UNREACHABLE();
    }
    if (Core::Memory::g_unmapped_access != 0) [[unlikely]] {
        NoteWildAccess();
    }
    return value;
}
Dynarmic::A64::Vector DynarmicCallbacks64::MemoryRead128(u64 vaddr) {
    CpuProfile::Add(m_parent.m_core_index, CpuProfile::Counter::Reads);
    CpuProfile::Add(m_parent.m_core_index, CpuProfile::Counter::Reads128);
    CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Read);
    const Dynarmic::A64::Vector value{m_memory.Read64(vaddr), m_memory.Read64(vaddr + 8)};
    if (Core::Memory::g_unmapped_access != 0) [[unlikely]] {
        NoteWildAccess();
    }
    return value;
}

std::optional<u32> DynarmicCallbacks64::MemoryReadCode(u64 vaddr) {
    CpuProfile::Add(m_parent.m_core_index, CpuProfile::Counter::CodeWords);
    // Dynarmic guarantees four-byte-aligned instruction fetches: a word never crosses a
    // guest page. Keep validating each fetch, but avoid the generic range walker.
    if (!m_memory.IsValidVirtualAddress(vaddr))
        return std::nullopt;
    auto const aligned_vaddr = vaddr & ~Core::Memory::YUZU_PAGEMASK;
    if (last_code_addr != aligned_vaddr) {
        m_memory.ReadBlock(aligned_vaddr, &cached_code_page, sizeof(cached_code_page));
        last_code_addr = aligned_vaddr;
    }
    return cached_code_page.inst[(vaddr & Core::Memory::YUZU_PAGEMASK) / sizeof(u32)];
}

void DynarmicCallbacks64::MemoryWrite(Dynarmic::A64::VAddr vaddr, u64 value, std::size_t size) {
    CpuProfile::Add(m_parent.m_core_index, CpuProfile::Counter::Writes);
    if (CheckMemoryAccess(vaddr, size, Kernel::DebugWatchpointType::Write)) {
        switch (size) {
        case sizeof(u64): m_memory.Write64(vaddr, u64(value)); break;
        case sizeof(u32): m_memory.Write32(vaddr, u32(value)); break;
        case sizeof(u16): m_memory.Write16(vaddr, u16(value)); break;
        case sizeof(u8): m_memory.Write8(vaddr, u8(value)); break;
        default: UNREACHABLE();
        }
        if (Core::Memory::g_unmapped_access != 0) [[unlikely]] {
            NoteWildAccess();
        }
    }
}
void DynarmicCallbacks64::MemoryWrite128(u64 vaddr, Dynarmic::A64::Vector value) {
    CpuProfile::Add(m_parent.m_core_index, CpuProfile::Counter::Writes);
    if (CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Write)) {
        m_memory.Write64(vaddr, value[0]);
        m_memory.Write64(vaddr + 8, value[1]);
        if (Core::Memory::g_unmapped_access != 0) [[unlikely]] {
            NoteWildAccess();
        }
    }
}

bool DynarmicCallbacks64::MemoryWriteExclusive8(u64 vaddr, std::uint8_t value, std::uint8_t expected) {
    return CheckMemoryAccess(vaddr, 1, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive8(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive16(u64 vaddr, std::uint16_t value, std::uint16_t expected) {
    return CheckMemoryAccess(vaddr, 2, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive16(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive32(u64 vaddr, std::uint32_t value, std::uint32_t expected) {
    return CheckMemoryAccess(vaddr, 4, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive32(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive64(u64 vaddr, std::uint64_t value, std::uint64_t expected) {
    return CheckMemoryAccess(vaddr, 8, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive64(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive128(u64 vaddr, Dynarmic::A64::Vector value, Dynarmic::A64::Vector expected) {
    return CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive128(vaddr, value, expected);
}

void DynarmicCallbacks64::InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, u64 value) {
    const CpuProfile::TraceCallbackTimer trace{m_parent.m_core_index, CpuProfile::Counter::IcacheNs};
    last_code_addr = u64(-1); //invalidate cached page
    switch (op) {
    case Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU: {
        static constexpr u64 ICACHE_LINE_SIZE = 64;
        const u64 cache_line_start = value & ~(ICACHE_LINE_SIZE - 1);
        if (g_icache_broadcast.load(std::memory_order_relaxed)) {
            InvalidateInstructionCacheRange(m_process, cache_line_start, ICACHE_LINE_SIZE);
        } else {
            m_parent.InvalidateCacheRange(cache_line_start, ICACHE_LINE_SIZE);
        }
        break;
    }
    case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoU:
        m_parent.ClearInstructionCache();
        break;
    case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoUInnerSharable:
    default:
        LOG_DEBUG(Core_ARM, "Unprocesseed instruction cache operation: {}", op);
        break;
    }
    m_parent.m_jit->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
}

void DynarmicCallbacks64::ExceptionRaised(u64 pc, Dynarmic::A64::Exception exception) {
    switch (exception) {
    case Dynarmic::A64::Exception::WaitForInterrupt:
    case Dynarmic::A64::Exception::WaitForEvent:
    case Dynarmic::A64::Exception::SendEvent:
    case Dynarmic::A64::Exception::SendEventLocal:
    case Dynarmic::A64::Exception::Yield:
        LOG_TRACE(Core_ARM, "ExceptionRaised(exception = {}, pc = {:08X}, code = {:08X}, cached = {:08X})", std::size_t(exception), pc, m_memory.Read32(pc), MemoryReadCode(pc).value_or(0));
        return;
    case Dynarmic::A64::Exception::NoExecuteFault:
        LOG_CRITICAL(Core_ARM, "Cannot execute instruction at unmapped address {:#016x}", pc);
        if (pc < 0x10000) {
            LogNullJump();
        }
        ReturnException(pc, PrefetchAbort);
        return;
    default:
        if (m_debugger_enabled) {
            ReturnException(pc, InstructionBreakpoint);
        } else {
            m_parent.LogBacktrace(m_process);
            LOG_CRITICAL(Core_ARM, "ExceptionRaised(exception = {}, pc = {:08X}, code = {:08X})", static_cast<std::size_t>(exception), pc, m_memory.Read32(pc));
        }
    }
}

// Diagnostic, once per run: a jump to null usually follows a pointer the guest read as zero. Each
// register that points into guest memory is reported with what the swap did to its page lately.
void DynarmicCallbacks64::LogNullJump() {
    static std::atomic<bool> logged{};
    if (logged.exchange(true)) {
        return;
    }
    LogRegisters("Null jump");
}

// Diagnostic, once per run: the first access through a pointer that leads nowhere (away from null,
// which LogNullJump and the null read report cover). The guest loops on such a pointer once it has
// one, so the registers are what tells where it came from. The access only halts the JIT: the
// registers are read when the block ends, in RunThread.
void DynarmicCallbacks64::NoteWildAccess() {
    const u64 address = std::exchange(Core::Memory::g_unmapped_access, 0);
    static std::atomic<bool> noted{};
    if (noted.exchange(true)) {
        return;
    }
    m_wild_access = address;
    m_parent.m_jit->HaltExecution(BreakLoop);
}

void DynarmicCallbacks64::LogRegisters(std::string_view what) {
    const auto& jit = *m_parent.m_jit;
    const auto gpr = jit.GetRegisters();
    const u64 lr = gpr[30];
    const u64 pc = jit.GetPC();
    LOG_CRITICAL(Core_ARM,
                 "{}: core {}, pc {:#x}, lr {:#x}, sp {:#x}, code before lr {:08x} {:08x} {:08x} "
                 "{:08x}, code at pc {:08x} {:08x} {:08x} {:08x}",
                 what, m_parent.m_core_index, pc, lr, jit.GetSP(), m_memory.Read32(lr - 16),
                 m_memory.Read32(lr - 12), m_memory.Read32(lr - 8), m_memory.Read32(lr - 4),
                 m_memory.Read32(pc - 8), m_memory.Read32(pc - 4), m_memory.Read32(pc),
                 m_memory.Read32(pc + 4));
    const auto describe = [&](const char* name, size_t index, u64 value) {
        u8* const host = value >= 0x10000 ? m_memory.GetPointerSilent(value) : nullptr;
        if (host == nullptr) {
            LOG_CRITICAL(Core_ARM, "  {}{} = {:#x}", name, index, value);
            return;
        }
        u64 word{};
        std::memcpy(&word, host, sizeof(word));
        LOG_CRITICAL(Core_ARM, "  {}{} = {:#x} -> [{:#x}] {}; {}", name, index, value, word,
                     Common::DescribeDramPage(host), Common::Permafrost::DescribePage(host));
    };
    for (size_t i = 0; i < 31; ++i) {
        describe("x", i, gpr[i]);
    }
    describe("sp", 0, jit.GetSP());
    LOG_CRITICAL(Core_ARM, "{}: {}; latest reads back: {}", what, Common::Permafrost::Describe(),
                 Common::Permafrost::DescribeRecentReads(12));
    // The dump itself may read unmapped words; they are not the guest's.
    Core::Memory::g_unmapped_access = 0;
}

void DynarmicCallbacks64::CallSVC(u32 svc) {
    m_parent.m_svc = svc;
    m_parent.m_jit->HaltExecution(SupervisorCall);
}

void DynarmicCallbacks64::AddTicks(u64 ticks) {
    ASSERT(!m_parent.m_uses_wall_clock && "Dynarmic ticking disabled");
    // Divide the number of ticks by the amount of CPU cores. TODO(Subv): This yields only a
    // rough approximation of the amount of executed ticks in the system, it may be thrown off
    // if not all cores are doing a similar amount of work. Instead of doing this, we should
    // device a way so that timing is consistent across all cores without increasing the ticks 4
    // times.
    u64 amortized_ticks = ticks / Core::Hardware::NUM_CPU_CORES;
    // Always execute at least one tick.
    amortized_ticks = std::max<u64>(amortized_ticks, 1);
    m_parent.m_system.CoreTiming().AddTicks(amortized_ticks);
}

u64 DynarmicCallbacks64::GetTicksRemaining() {
    ASSERT(!m_parent.m_uses_wall_clock && "Dynarmic ticking disabled");
    return std::max<s64>(m_parent.m_system.CoreTiming().downcount, 0);
}

u64 DynarmicCallbacks64::GetCNTPCT() {
    const CpuProfile::TraceCallbackTimer trace{m_parent.m_core_index, CpuProfile::Counter::ClockNs};
    CpuProfile::Add(m_parent.m_core_index, CpuProfile::Counter::ClockReads);
    return m_parent.m_system.CoreTiming().GetClockTicks();
}

bool DynarmicCallbacks64::CheckMemoryAccess(u64 addr, u64 size, Kernel::DebugWatchpointType type) {
    if (!m_check_memory_access) {
        return true;
    }

    if (!m_memory.IsValidVirtualAddressRange(addr, size)) {
        LOG_CRITICAL(Core_ARM, "Stopping execution due to unmapped memory access at {:#x}",
                        addr);
        m_parent.m_jit->HaltExecution(PrefetchAbort);
        return false;
    }

    if (!m_debugger_enabled) {
        return true;
    }

    const auto match{m_parent.MatchingWatchpoint(addr, size, type)};
    if (match) {
        m_parent.m_halted_watchpoint = match;
        m_parent.m_jit->HaltExecution(DataAbort);
        return false;
    }

    return true;
}

void DynarmicCallbacks64::ReturnException(u64 pc, Dynarmic::HaltReason hr) {
    m_parent.GetContext(m_parent.m_breakpoint_context);
    m_parent.m_breakpoint_context.pc = pc;
    m_parent.m_jit->HaltExecution(hr);
}

void ArmDynarmic64::MakeJit(Common::PageTable* page_table, std::size_t address_space_bits) {
    Dynarmic::JitProfile::SetEnabled(CpuProfile::Enabled());
    Dynarmic::A64::UserConfig config;

    // Callbacks
    config.callbacks = std::addressof(*m_cb);

    // Memory
    if (page_table) {
        // Dynarmic will not write to the page table, const_cast is safe here
        config.page_table = reinterpret_cast<void**>(
            const_cast<Common::PageTable::JitPageEntry*>(page_table->jit_entries.data()));
        config.page_table_address_space_bits = std::uint32_t(address_space_bits);
        config.page_table_pointer_mask = 0;
        config.page_table_marked_bit = std::nullopt;
        // jit_read_table=1: loads take the second table (Common::PageTable::SetJitReadTable).
        if (page_table->HasJitReadTable() &&
            Common::PageTable::GetJitReadTable() == Common::PageTable::JitReadTable::On) {
            ASSERT(page_table->JitReadOffsetBytes() <= std::size_t(INT32_MAX));
            config.page_table_read_offset = std::int32_t(page_table->JitReadOffsetBytes());
        }
        config.page_table_thunks = g_page_table_thunks.load(std::memory_order_relaxed);
        config.silently_mirror_page_table = false;
        config.absolute_offset_page_table = true;
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;

        config.fastmem_pointer = page_table->fastmem_arena ?
            std::optional<uintptr_t>{reinterpret_cast<uintptr_t>(page_table->fastmem_arena)} :
            std::nullopt;
        config.fastmem_address_space_bits = std::uint32_t(address_space_bits);
        config.silently_mirror_fastmem = false;

        config.fastmem_exclusive_access = config.fastmem_pointer != std::nullopt;
        config.recompile_on_exclusive_fastmem_failure = true;
        config.page_table_exclusive_access = g_page_table_exclusives.load(std::memory_order_relaxed);

        config.page_table_sign_extension = std::nullopt;
    }

    // Multi-process state
    config.processor_id = std::uint8_t(m_core_index);
    config.global_monitor = &m_exclusive_monitor.monitor;

    // System registers
    config.tpidrro_el0 = &m_cb->m_tpidrro_el0;
    config.tpidr_el0 = &m_cb->m_tpidr_el0;
    config.dczid_el0 = 4;
    config.ctr_el0 = 0x8444c004;
    config.cntfrq_el0 = Hardware::CNTFREQ;

    // Unpredictable instructions
    config.define_unpredictable_behaviour = true;

    // Timing
    config.wall_clock_cntpct = m_uses_wall_clock;
    config.enable_cycle_counting = !m_uses_wall_clock;

    // Code cache size
#if defined(ARCHITECTURE_arm64) || defined(__sun__) || defined(__NetBSD__) || defined(__DragonFly__) || defined(__OpenBSD__)
    config.code_cache_size = std::uint32_t(128_MiB);
#else
    config.code_cache_size = JitCodeCacheSize(std::uint32_t(512_MiB));
#endif

    // Allow memory fault handling to work
    if (m_system.DebuggerEnabled()) {
        config.check_halt_on_memory_access = true;
    }

    // null_jit
    if (!page_table) {
        // Don't waste too much memory on null_jit
        config.code_cache_size = std::uint32_t(8_MiB);
    }

    switch (Settings::values.cpu_accuracy.GetValue()) {
    // Debug mode
    case Settings::CpuAccuracy::Debugging:
        if (!Settings::values.cpuopt_page_tables) {
            config.page_table = nullptr;
        }
        if (!Settings::values.cpuopt_block_linking) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::BlockLinking;
        }
        if (!Settings::values.cpuopt_return_stack_buffer) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ReturnStackBuffer;
        }
        if (!Settings::values.cpuopt_fast_dispatcher) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::FastDispatch;
        }
        if (!Settings::values.cpuopt_context_elimination) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::GetSetElimination;
        }
        if (!Settings::values.cpuopt_const_prop) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ConstProp;
        }
        if (!Settings::values.cpuopt_misc_ir) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::MiscIROpt;
        }
        if (!Settings::values.cpuopt_reduce_misalign_checks) {
            config.only_detect_misalignment_via_page_table_on_page_boundary = false;
        }
        if (!Settings::values.cpuopt_fastmem) {
            config.fastmem_pointer = std::nullopt;
            config.fastmem_exclusive_access = false;
        }
        if (!Settings::values.cpuopt_fastmem_exclusives) {
            config.fastmem_exclusive_access = false;
            config.page_table_exclusive_access = false;
        }
        if (!Settings::values.cpuopt_recompile_exclusives) {
            config.recompile_on_exclusive_fastmem_failure = false;
        }
        if (!Settings::values.cpuopt_ignore_memory_aborts) {
            config.check_halt_on_memory_access = true;
        }
        break;
    // Unsafe optimizations
    case Settings::CpuAccuracy::Unsafe:
        config.unsafe_optimizations = true;
        if (!Settings::values.cpuopt_unsafe_host_mmu) {
            config.fastmem_pointer = std::nullopt;
            config.fastmem_exclusive_access = false;
        }
        if (Settings::values.cpuopt_unsafe_unfuse_fma) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        }
        if (Settings::values.cpuopt_unsafe_reduce_fp_error) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP;
        }
        if (Settings::values.cpuopt_unsafe_inaccurate_nan) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
        }
        if (Settings::values.cpuopt_unsafe_fastmem_check) {
            config.fastmem_address_space_bits = 64;
        }
        if (Settings::values.cpuopt_unsafe_ignore_global_monitor) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        }
        break;
    // Safe optimisations
    case Settings::CpuAccuracy::Auto:
        config.unsafe_optimizations = true;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        config.fastmem_address_space_bits = 64;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        break;
    // Paranoia mode for debugging optimizations
    case Settings::CpuAccuracy::Paranoid:
        config.unsafe_optimizations = false;
        config.optimizations = Dynarmic::no_optimizations;
        break;
    case Settings::CpuAccuracy::Accurate:
    default:
        break;
    }
    if (!Settings::IsFastmemEnabled()) {
        config.fastmem_pointer = std::nullopt;
        config.fastmem_exclusive_access = false;
    }
    if (page_table) {
        config.shared_code_cache = m_shared_code_cache;
    }
    m_jit.emplace(config);
    if (m_shared_code_cache && m_core_index + 1 == m_shared_code_cache->ExpectedCores()) {
        const auto& stats = m_shared_code_cache->GetStats();
        LOG_INFO(Core_ARM, "JIT shared code cache: {} cores in, {} on a cache of their own",
                 stats.cores.load(std::memory_order_relaxed),
                 stats.private_fallbacks.load(std::memory_order_relaxed));
    }
}

HaltReason ArmDynarmic64::RunThread(Kernel::KThread* thread) {
    // Another core may have invalidated code this core's page copy still holds; the copy belongs
    // to this thread, so it is dropped here and not by the core that invalidates.
    m_cb->last_code_addr = u64(-1);
    const CpuProfile::RunTimer timer{m_core_index};
    m_jit->ClearExclusiveState();
    // A miss left by HLE code on this thread is not the guest's.
    Core::Memory::g_unmapped_access = 0;
    const Dynarmic::HaltReason halt = m_jit->Run();
    if (m_cb->m_wild_access != 0) [[unlikely]] {
        m_cb->LogRegisters(fmt::format("Wild access @ {:#x}", std::exchange(m_cb->m_wild_access, 0)));
    }
    return TranslateHaltReason(halt);
}

HaltReason ArmDynarmic64::StepThread(Kernel::KThread* thread) {
    m_cb->last_code_addr = u64(-1);
    m_jit->ClearExclusiveState();
    return TranslateHaltReason(m_jit->Step());
}

u32 ArmDynarmic64::GetSvcNumber() const {
    return m_svc;
}

void ArmDynarmic64::GetSvcArguments(std::span<uint64_t, 8> args) const {
    Dynarmic::A64::Jit const& j = *m_jit;
    for (size_t i = 0; i < 8; i++)
        args[i] = j.GetRegister(i);
}

void ArmDynarmic64::SetSvcArguments(std::span<const uint64_t, 8> args) {
    Dynarmic::A64::Jit& j = *m_jit;
    for (size_t i = 0; i < 8; i++)
        j.SetRegister(i, args[i]);
}

const Kernel::DebugWatchpoint* ArmDynarmic64::HaltedWatchpoint() const {
    return m_halted_watchpoint;
}

void ArmDynarmic64::RewindBreakpointInstruction() {
    this->SetContext(m_breakpoint_context);
}

ArmDynarmic64::ArmDynarmic64(System& system, bool uses_wall_clock, Kernel::KProcess* process, DynarmicExclusiveMonitor& exclusive_monitor, std::size_t core_index,
                             std::shared_ptr<Dynarmic::A64::SharedCodeCache> shared_code_cache)
    : ArmInterface{uses_wall_clock}, m_system{system}, m_exclusive_monitor{exclusive_monitor}
    , m_cb(std::make_optional<DynarmicCallbacks64>(*this, process))
    , m_core_index{core_index}
    , m_shared_code_cache{std::move(shared_code_cache)}
{
    auto& page_table = process->GetPageTable().GetBasePageTable();
    auto& page_table_impl = page_table.GetImpl();
    MakeJit(&page_table_impl, page_table.GetAddressSpaceWidth());
}

ArmDynarmic64::~ArmDynarmic64() {
    // Kernel finalization has already stopped the CPU owners.
    if (m_prewarm) m_prewarm->Save();
    if (m_shared_code_cache && m_core_index == 0) {
        const auto& stats = m_shared_code_cache->GetStats();
        LOG_INFO(Core_ARM,
                 "JIT shared code cache: {} blocks compiled, {} awaited from another core, {} translated twice, "
                 "{} full clears",
                 stats.blocks_compiled.load(std::memory_order_relaxed),
                 stats.compiles_awaited.load(std::memory_order_relaxed),
                 stats.duplicate_translations.load(std::memory_order_relaxed),
                 stats.full_clears.load(std::memory_order_relaxed));
    }
}

JitPrewarm::Owner* ArmDynarmic64::LoadPrewarmProfile() {
#if defined(ARCHITECTURE_x86_64)
    if (!m_prewarm) {
        using Target = JitPrewarm::DynarmicTarget<Dynarmic::A64::Jit, DynarmicCallbacks64>;
        m_prewarm = JitPrewarm::Owner::Create(m_system, *m_cb->m_process, m_core_index, JitPrewarm::A64Layout,
                                              std::make_unique<Target>(*m_jit, *m_cb));
    }
#endif
    return m_prewarm.get();
}

void ArmDynarmic64::SetTpidrroEl0(u64 value) {
    m_cb->m_tpidrro_el0 = value;
}

void ArmDynarmic64::GetContext(Kernel::Svc::ThreadContext& ctx) const {
    Dynarmic::A64::Jit const& j = *m_jit;
    auto gpr = j.GetRegisters();
    auto fpr = j.GetVectors();
    // TODO: this is inconvenient
    for (size_t i = 0; i < 29; i++)
        ctx.r[i] = gpr[i];
    ctx.fp = gpr[29];
    ctx.lr = gpr[30];
    ctx.sp = j.GetSP();
    ctx.pc = j.GetPC();
    ctx.pstate = j.GetPstate();
    ctx.v = fpr;
    ctx.fpcr = j.GetFpcr();
    ctx.fpsr = j.GetFpsr();
    ctx.tpidr = m_cb->m_tpidr_el0;
}

void ArmDynarmic64::SetContext(const Kernel::Svc::ThreadContext& ctx) {
    Dynarmic::A64::Jit& j = *m_jit;
    // TODO: this is inconvenient
    std::array<u64, 31> gpr;
    for (size_t i = 0; i < 29; i++)
        gpr[i] = ctx.r[i];
    gpr[29] = ctx.fp;
    gpr[30] = ctx.lr;
    j.SetRegisters(gpr);
    j.SetSP(ctx.sp);
    j.SetPC(ctx.pc);
    j.SetPstate(ctx.pstate);
    j.SetVectors(ctx.v);
    j.SetFpcr(ctx.fpcr);
    j.SetFpsr(ctx.fpsr);
    m_cb->m_tpidr_el0 = ctx.tpidr;
}

void ArmDynarmic64::SignalInterrupt(Kernel::KThread* thread) {
    m_jit->HaltExecution(BreakLoop);
}

void ArmDynarmic64::ClearInstructionCache() {
    m_cb->last_code_addr = u64(-1);
    m_jit->ClearCache();
}

void ArmDynarmic64::InvalidateCacheRange(u64 addr, std::size_t size) {
    m_jit->InvalidateCacheRange(addr, size);
}

} // namespace Core
