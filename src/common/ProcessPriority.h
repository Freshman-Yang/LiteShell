#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>

namespace liteshell {

struct ProcessPriorityNormalizationResult {
    bool cpu_restored{false};
    bool memory_restored{false};
    bool io_restored{false};
    bool eco_qos_cleared{false};
    DWORD previous_priority_class{0};
    ULONG previous_memory_priority{0};
    int32_t previous_io_priority{-1};

    [[nodiscard]] bool AnyRepaired() const noexcept {
        return cpu_restored || memory_restored || io_restored || eco_qos_cleared;
    }
};

// Restores degraded inherited scheduling priorities (e.g. Task Scheduler default Priority=7
// imposing BELOW_NORMAL_PRIORITY_CLASS + IoPriorityLow + MEMORY_PRIORITY_LOW) back to
// standard interactive Normal levels without overriding user-configured elevations or
// disabling OS-managed dynamic power throttling (preserving ARM64/hybrid battery life).
inline ProcessPriorityNormalizationResult EnsureNormalProcessSchedulingPriority() noexcept {
    ProcessPriorityNormalizationResult res{};
    HANDLE self = ::GetCurrentProcess();

    // 1. CPU Priority Class: only repair Idle / BelowNormal -> Normal.
    const DWORD prio_class = ::GetPriorityClass(self);
    res.previous_priority_class = prio_class;
    if (prio_class == IDLE_PRIORITY_CLASS || prio_class == BELOW_NORMAL_PRIORITY_CLASS) {
        if (::SetPriorityClass(self, NORMAL_PRIORITY_CLASS) != FALSE) {
            res.cpu_restored = true;
        }
    }

    // 2. Memory (Page) Priority: only repair < MEMORY_PRIORITY_NORMAL (5) -> Normal (5).
    MEMORY_PRIORITY_INFORMATION mem_info{};
    if (::GetProcessInformation(
            self,
            ProcessMemoryPriority,
            &mem_info,
            sizeof(mem_info)) != FALSE) {
        res.previous_memory_priority = mem_info.MemoryPriority;
        if (mem_info.MemoryPriority < MEMORY_PRIORITY_NORMAL) {
            MEMORY_PRIORITY_INFORMATION target_mem{};
            target_mem.MemoryPriority = MEMORY_PRIORITY_NORMAL;
            if (::SetProcessInformation(
                    self,
                    ProcessMemoryPriority,
                    &target_mem,
                    sizeof(target_mem)) != FALSE) {
                res.memory_restored = true;
            }
        }
    }

    // 3. I/O Priority: only repair < IoPriorityNormal (2) -> Normal (2).
    if (HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr) {
        using FnNtQueryInformationProcess = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
        using FnNtSetInformationProcess = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);
        constexpr ULONG kProcessIoPriority = 33;
        constexpr int32_t kIoPriorityNormal = 2;

        const auto fn_query = reinterpret_cast<FnNtQueryInformationProcess>(
            ::GetProcAddress(ntdll, "NtQueryInformationProcess"));
        const auto fn_set = reinterpret_cast<FnNtSetInformationProcess>(
            ::GetProcAddress(ntdll, "NtSetInformationProcess"));
        if (fn_query != nullptr && fn_set != nullptr) {
            int32_t io_prio = -1;
            ULONG ret_len = 0;
            if (fn_query(self, kProcessIoPriority, &io_prio, sizeof(io_prio), &ret_len) >= 0) {
                res.previous_io_priority = io_prio;
                if (io_prio >= 0 && io_prio < kIoPriorityNormal) {
                    int32_t target_io = kIoPriorityNormal;
                    if (fn_set(self, kProcessIoPriority, &target_io, sizeof(target_io)) >= 0) {
                        res.io_restored = true;
                    }
                }
            }
        }
    }

    // 4. EcoQoS: only clear forced EcoQoS back to OS-managed dynamic scheduling (ControlMask=0).
    // Never force HighQoS (ControlMask=EXECUTION_SPEED, StateMask=0), which would waste battery
    // on Surface Pro 11 (ARM64) and prevent hybrid E-core/power-saving placement when idle.
    PROCESS_POWER_THROTTLING_STATE pt{};
    pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    if (::GetProcessInformation(self, ProcessPowerThrottling, &pt, sizeof(pt)) != FALSE) {
        const bool eco_qos_forced =
            ((pt.ControlMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) != 0) &&
            ((pt.StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) != 0);
        if (eco_qos_forced) {
            PROCESS_POWER_THROTTLING_STATE os_default{};
            os_default.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
            os_default.ControlMask = 0;
            os_default.StateMask = 0;
            if (::SetProcessInformation(
                    self,
                    ProcessPowerThrottling,
                    &os_default,
                    sizeof(os_default)) != FALSE) {
                res.eco_qos_cleared = true;
            }
        }
    }

    return res;
}

// Elevates only the calling event-driven UI / supervisor thread to THREAD_PRIORITY_ABOVE_NORMAL
// (base priority 9 under NORMAL_PRIORITY_CLASS) so shell interaction & D2D/DXGI frame pacing
// strictly preempt Normal (8) 100%-CPU workloads while keeping process priority at Normal (no child
// process priority leakage, no background worker starvation of user apps, zero idle battery cost).
inline bool ElevateInteractiveUiThreadPriority() noexcept {
    return ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) != FALSE;
}

} // namespace liteshell
