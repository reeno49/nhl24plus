// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <ctime>
#include <initializer_list>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <fmt/format.h>

#include "core/libraries/fiber/fiber.h"
#include "core/libraries/kernel/threads/pthread.h"

#include "common/diag_log.h"
#include "common/error.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "ntapi.h"
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#elif defined(_WIN32)
#include <windows.h>
#include "common/string_util.h"
#else
#if defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
#include <pthread_np.h>
#else
#include <pthread.h>
#endif
#include <sched.h>
#endif
#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __FreeBSD__
#define cpu_set_t cpuset_t
#endif

namespace Common {

#ifdef __APPLE__

void SetCurrentThreadRealtime(const std::chrono::nanoseconds period_ns) {
    // CPU time to grant.
    const std::chrono::nanoseconds computation_ns = period_ns / 2;

    // Determine the timebase for converting time to ticks.
    struct mach_timebase_info timebase{};
    mach_timebase_info(&timebase);
    const auto ticks_per_ns =
        static_cast<double>(timebase.denom) / static_cast<double>(timebase.numer);

    const auto period_ticks =
        static_cast<u32>(static_cast<double>(period_ns.count()) * ticks_per_ns);
    const auto computation_ticks =
        static_cast<u32>(static_cast<double>(computation_ns.count()) * ticks_per_ns);

    thread_time_constraint_policy policy = {
        .period = period_ticks,
        .computation = computation_ticks,
        // Should not matter since preemptible is false, but needs to be >= computation regardless.
        .constraint = computation_ticks,
        .preemptible = false,
    };

    int ret = thread_policy_set(
        pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
        reinterpret_cast<thread_policy_t>(&policy), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (ret != KERN_SUCCESS) {
        LOG_ERROR(Common, "Could not set thread to real-time with period {} ns: {}",
                  period_ns.count(), ret);
    }
}

#else

void SetCurrentThreadRealtime(const std::chrono::nanoseconds period_ns) {
    // Not implemented
}

#endif

#ifdef _WIN32

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    auto handle = GetCurrentThread();
    int windows_priority = 0;
    switch (new_priority) {
    case ThreadPriority::Low:
        windows_priority = THREAD_PRIORITY_BELOW_NORMAL;
        break;
    case ThreadPriority::Normal:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    case ThreadPriority::High:
        windows_priority = THREAD_PRIORITY_ABOVE_NORMAL;
        break;
    case ThreadPriority::VeryHigh:
        windows_priority = THREAD_PRIORITY_HIGHEST;
        break;
    case ThreadPriority::Critical:
        windows_priority = THREAD_PRIORITY_TIME_CRITICAL;
        break;
    default:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    }
    SetThreadPriority(handle, windows_priority);
}

bool AccurateSleep(const std::chrono::nanoseconds duration, std::chrono::nanoseconds* remaining,
                   const bool interruptible) {
    const auto begin_sleep = std::chrono::high_resolution_clock::now();

    LARGE_INTEGER interval{
        .QuadPart = -1 * (duration.count() / 100u),
    };
    HANDLE timer = ::CreateWaitableTimer(NULL, TRUE, NULL);
    SetWaitableTimer(timer, &interval, 0, NULL, NULL, 0);
    const auto ret = WaitForSingleObjectEx(timer, INFINITE, interruptible);
    ::CloseHandle(timer);

    if (remaining) {
        const auto end_sleep = std::chrono::high_resolution_clock::now();
        const auto sleep_time = end_sleep - begin_sleep;
        *remaining = duration > sleep_time ? duration - sleep_time : std::chrono::nanoseconds(0);
    }
    return ret == WAIT_OBJECT_0;
}

#else

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    pthread_t this_thread = pthread_self();

    const auto scheduling_type = SCHED_OTHER;
    s32 max_prio = sched_get_priority_max(scheduling_type);
    s32 min_prio = sched_get_priority_min(scheduling_type);
    u32 level = std::max(static_cast<u32>(new_priority) + 1, 4U);

    struct sched_param params;
    if (max_prio > min_prio) {
        params.sched_priority = min_prio + ((max_prio - min_prio) * level) / 4;
    } else {
        params.sched_priority = min_prio - ((min_prio - max_prio) * level) / 4;
    }

    pthread_setschedparam(this_thread, scheduling_type, &params);
}

bool AccurateSleep(const std::chrono::nanoseconds duration, std::chrono::nanoseconds* remaining,
                   const bool interruptible) {
    timespec request = {
        .tv_sec = duration.count() / 1'000'000'000,
        .tv_nsec = duration.count() % 1'000'000'000,
    };
    timespec remain;
    int ret;
    while ((ret = nanosleep(&request, &remain)) < 0 && errno == EINTR) {
        if (interruptible) {
            break;
        }
        request = remain;
    }
    if (remaining) {
        *remaining = std::chrono::nanoseconds(remain.tv_sec * 1'000'000'000 + remain.tv_nsec);
    }
    return ret == 0 || errno != EINTR;
}

#endif

#ifdef _WIN32

namespace {
/// nhlport stage 7 (NHLPORT_GPU_PIN=1, off by default): pins the GPU command thread to the
/// performance cores of a hybrid CPU so Windows cannot park it on an efficiency core.
void ApplyGpuPin(HANDLE thread, std::string_view name) {
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_GPU_PIN");
        return v && v[0] == '1';
    }();
    if (!enabled || name != "shadPS4:GpuCommandProcessor") {
        return;
    }
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    std::vector<unsigned char> buf(len);
    if (len == 0 || !GetLogicalProcessorInformationEx(
                        RelationProcessorCore,
                        reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
        LOG_WARNING(Common, "GPU pin: processor topology unavailable");
        return;
    }
    BYTE max_eff = 0;
    BYTE min_eff = 255;
    for (size_t off = 0; off < len;) {
        const auto* e =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        max_eff = std::max(max_eff, e->Processor.EfficiencyClass);
        min_eff = std::min(min_eff, e->Processor.EfficiencyClass);
        off += e->Size;
    }
    if (max_eff == min_eff) {
        LOG_INFO(Common, "GPU pin: CPU is not hybrid, nothing to do");
        return;
    }
    KAFFINITY mask = 0;
    for (size_t off = 0; off < len;) {
        const auto* e =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        if (e->Processor.EfficiencyClass == max_eff && e->Processor.GroupMask[0].Group == 0) {
            mask |= e->Processor.GroupMask[0].Mask;
        }
        off += e->Size;
    }
    GROUP_AFFINITY ga{};
    ga.Mask = mask;
    ga.Group = 0;
    if (mask && SetThreadGroupAffinity(thread, &ga, nullptr)) {
        LOG_INFO(Common, "GPU pin: GPU command thread pinned to performance cores, mask 0x{:x}",
                 u64(mask));
    } else {
        LOG_WARNING(Common, "GPU pin failed: {}", GetLastErrorMsg());
    }
}

/// nhlport stage 19 (NHLPORT_GPU_CORE=1, off by default): gives the GPU command thread one fast
/// core to itself. Two threads on one core share its execution units, so a busy game job thread
/// next to this thread slows every draw. Idea from GR2fork's smt_core_isolation (85b7ba5f).
/// Uses CPU sets: every other thread of the process, now or later, defaults to the other cores.
void ApplyGpuCore(HANDLE thread, std::string_view name) {
    if (name != "shadPS4:GpuCommandProcessor") {
        return;
    }
    static bool done = false; // only this thread gets here
    if (std::exchange(done, true)) {
        return;
    }
    const char* env = std::getenv("NHLPORT_GPU_CORE");
    const auto report = [](std::string state) {
        LOG_INFO(Common, "nhlport dedicated GPU thread core (NHLPORT_GPU_CORE): {}", state);
        Diag::SetSessionInfo("dedicated GPU thread core (NHLPORT_GPU_CORE)", std::move(state));
    };
    if (!env || env[0] != '1') {
        report("off");
        return;
    }
    ULONG len = 0;
    GetSystemCpuSetInformation(nullptr, 0, &len, GetCurrentProcess(), 0);
    std::vector<unsigned char> buf(len);
    if (len == 0 || !GetSystemCpuSetInformation(
                        reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data()), len, &len,
                        GetCurrentProcess(), 0)) {
        report("failed, processor list unavailable");
        return;
    }
    struct Cpu {
        ULONG id;
        u32 core;
        u32 speed;
    };
    std::vector<Cpu> cpus;
    std::vector<u32> cores;
    u32 best_speed = 0;
    for (size_t off = 0; off + sizeof(SYSTEM_CPU_SET_INFORMATION) <= len;) {
        const auto* e = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + off);
        if (e->Size == 0) {
            break;
        }
        if (e->Type == CpuSetInformation) {
            const u32 core = (u32(e->CpuSet.Group) << 8) | e->CpuSet.CoreIndex;
            cpus.push_back({e->CpuSet.Id, core, e->CpuSet.EfficiencyClass});
            best_speed = std::max<u32>(best_speed, e->CpuSet.EfficiencyClass);
            if (std::ranges::find(cores, core) == cores.end()) {
                cores.push_back(core);
            }
        }
        off += e->Size;
    }
    // The second core of the fastest class: Windows handles most interrupts on the first one.
    std::vector<u32> fast;
    for (const auto& cpu : cpus) {
        if (cpu.speed == best_speed && std::ranges::find(fast, cpu.core) == fast.end()) {
            fast.push_back(cpu.core);
        }
    }
    if (cores.size() < 6 || fast.size() < 2) {
        report(fmt::format("not used, too few cores ({} cores, {} fast)", cores.size(),
                           fast.size()));
        return;
    }
    const u32 chosen = fast[1];
    std::vector<ULONG> own;
    std::vector<ULONG> others;
    for (const auto& cpu : cpus) {
        (cpu.core == chosen ? own : others).push_back(cpu.id);
    }
    // The thread first: if the second call fails it only has a preferred core, nothing is lost.
    if (!SetThreadSelectedCpuSets(thread, own.data(), ULONG(own.size())) ||
        !SetProcessDefaultCpuSets(GetCurrentProcess(), others.data(), ULONG(others.size()))) {
        const std::string error = GetLastErrorMsg();
        SetThreadSelectedCpuSets(thread, nullptr, 0);
        report("failed: " + error);
        return;
    }
    report(fmt::format("on, core {} ({} logical CPUs), {} logical CPUs for everything else",
                       chosen, own.size(), others.size()));
}
} // Anonymous namespace

// Sets the debugger-visible name of the current thread.
void SetCurrentThreadName(const char* name) {
    if (Libraries::Kernel::g_curthread) {
        Libraries::Kernel::g_curthread->name = name;
    }
    SetThreadDescription(GetCurrentThread(), UTF8ToUTF16W(name).data());
    ApplyGpuPin(GetCurrentThread(), name);
    ApplyGpuCore(GetCurrentThread(), name);
}

void SetThreadName(void* thread, const char* name) {
    SetThreadDescription(thread, UTF8ToUTF16W(name).data());
}

#else // !_WIN32, so must be POSIX threads

// MinGW with the POSIX threading model does not support pthread_setname_np
#if !defined(_WIN32) || defined(_MSC_VER)
void SetCurrentThreadName(const char* name) {
    if (Libraries::Kernel::g_curthread) {
        Libraries::Kernel::g_curthread->name = name;
    }
#ifdef __APPLE__
    pthread_setname_np(name);
#elif defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    pthread_set_name_np(pthread_self(), name);
#elif defined(__NetBSD__)
    pthread_setname_np(pthread_self(), "%s", (void*)name);
#elif defined(__linux__)
    // Linux limits thread names to 15 characters and will outright reject any
    // attempt to set a longer name with ERANGE.
    std::string truncated(name, std::min(strlen(name), static_cast<std::size_t>(15)));
    if (int e = pthread_setname_np(pthread_self(), truncated.c_str())) {
        errno = e;
        LOG_ERROR(Common, "Failed to set thread name to '{}': {}", truncated, GetLastErrorMsg());
    }
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

void SetThreadName(void* thread, const char* name) {
    // TODO
}
#endif

#if defined(_WIN32)
void SetCurrentThreadName(const char* name) {
    if (Libraries::Kernel::g_curthread) {
        Libraries::Kernel::g_curthread->name = name;
    }
    // Do Nothing on MinGW
}

void SetThreadName(void* thread, const char* name) {
    // Do Nothing on MinGW
}
#endif

#endif

AccurateTimer::AccurateTimer(std::chrono::nanoseconds target_interval)
    : target_interval(target_interval) {}

void AccurateTimer::Start() {
    const auto begin_sleep = std::chrono::high_resolution_clock::now();
    if (total_wait.count() > 0) {
        AccurateSleep(total_wait, nullptr, false);
    }
    start_time = std::chrono::high_resolution_clock::now();
    total_wait -= std::chrono::duration_cast<std::chrono::nanoseconds>(start_time - begin_sleep);
}

void AccurateTimer::End() {
    auto now = std::chrono::high_resolution_clock::now();
    total_wait +=
        target_interval - std::chrono::duration_cast<std::chrono::nanoseconds>(now - start_time);
}

std::string GetCurrentThreadName() {
    using namespace Libraries::Kernel;
    if (g_curthread && !g_curthread->name.empty()) {
        if (g_curthread->tcb->tcb_fiber) {
            return fmt::format("{}@@{}", g_curthread->name,
                               g_curthread->tcb->tcb_fiber->current_fiber->name);
        }
        return g_curthread->name;
    }
#ifdef _WIN32
    PWSTR name{};
    if (FAILED(GetThreadDescription(GetCurrentThread(), &name)) || name == nullptr) {
        return "<unknown name>";
    }
    const auto result = Common::UTF16ToUTF8(name);
    LocalFree(name);
    return result;
#else
    char name[256];
    if (pthread_getname_np(pthread_self(), name, sizeof(name)) != 0) {
        return "<unknown name>";
    }
    return std::string{name};
#endif
}

} // namespace Common
