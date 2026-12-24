// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <ctime>
#include <iterator>
#include <list>
#include <optional>
#include <vector>

#include <fmt/chrono.h>
#include <fmt/format.h>

#include "common/memory_detect.h"
#include "common/nx2_activity.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/debugger/nx2_report_parts.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_light_lock.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"

namespace Core::Nx2Debug {
namespace {

using nlohmann::json;
namespace Activity = Common::Nx2Activity;

constexpr s64 Second = 1'000'000'000;

/// Seconds before now with milliseconds, or null for never.
json Ago(s64 now_ns, s64 ns) {
    return ns == 0 ? json{} : json(static_cast<double>((now_ns - ns) / 1'000'000) / 1000.0);
}

json BuildList(const std::vector<Activity::Build>& builds, s64 now_ns) {
    json list = json::array();
    for (const Activity::Build& build : builds) {
        list.push_back(
            {{"kind", build.work == Activity::Work::ComputeBuild ? "compute" : "graphics"},
             {"hash", fmt::format("{:016x}", build.hash)},
             {"ms", static_cast<double>(static_cast<s64>(build.ms * 100.0)) / 100.0},
             {"finished_s_ago", Ago(now_ns, build.end_ns)}});
    }
    return list;
}

struct GuestThread {
    Kernel::KThread* thread;
    u64 id;
    s32 priority;
    s32 core;
    bool running;
    std::string state;
    u64 wait_key;
    u64 wait_address;
    std::optional<u64> lock_owner;
};

std::string Describe(const GuestThread& guest) {
    std::string text = fmt::format("t{} prio {} core {}: {}{}", guest.id, guest.priority,
                                   guest.core, guest.state, guest.running ? ", on a core now" : "");
    if (guest.wait_key != 0) {
        text += fmt::format(", key {:#x}", guest.wait_key);
    }
    if (guest.lock_owner) {
        text += fmt::format(", lock {:#x} held by t{}", guest.wait_address, *guest.lock_owner);
    }
    return text;
}

} // Anonymous namespace

std::string_view ReportState(const Liveness& live) {
    if (!live.powered) {
        return "menu";
    }
    if (live.paused) {
        return "paused";
    }
    if (live.last_present_ns != 0) {
        return live.now_ns - live.last_present_ns > 5 * Second ? "stuck" : "running";
    }
    const s64 last_step = (std::max)(live.last_load_step_ns, live.session_start_ns);
    return live.now_ns - last_step > 60 * Second ? "stuck" : "loading";
}

json FrameHistory(std::span<const s64> present_ns, s64 now_ns) {
    json fps = json::array();
    json longest = json::array();
    json slow = json::array();
    if (present_ns.empty()) {
        return {{"seconds", 0}, {"fps", fps}, {"longest_ms", longest}, {"slow_frames", slow}};
    }
    const auto seconds =
        static_cast<size_t>((std::max<s64>)(now_ns - present_ns.front(), 0) / Second) + 1;
    std::vector<u32> count(seconds);
    std::vector<double> worst(seconds);
    // Second 0 is the oldest one; the last one ends now.
    const auto second_of = [&](s64 ns) {
        return seconds - 1 - static_cast<size_t>((std::max<s64>)(now_ns - ns, 0) / Second);
    };
    for (size_t i = 0; i < present_ns.size(); ++i) {
        ++count[second_of(present_ns[i])];
        if (i == 0) {
            continue;
        }
        const double ms = static_cast<double>(present_ns[i] - present_ns[i - 1]) / 1e6;
        double& second_worst = worst[second_of(present_ns[i])];
        second_worst = (std::max)(second_worst, ms);
        if (ms > 50.0) {
            slow.push_back({{"s_ago", Ago(now_ns, present_ns[i])}, {"ms", static_cast<s64>(ms)}});
        }
    }
    for (size_t i = 0; i < seconds; ++i) {
        fps.push_back(count[i]);
        longest.push_back(static_cast<double>(static_cast<s64>(worst[i] * 10.0)) / 10.0);
    }
    return {{"seconds", seconds},
            {"fps", std::move(fps)},
            {"longest_ms", std::move(longest)},
            {"slow_frames", std::move(slow)}};
}

json ActivityReport(s64 now_ns) {
    const auto& gpu = Activity::g_gpu;
    const auto load = [](const auto& value) { return value.load(std::memory_order_relaxed); };
    const auto ago = [&](const std::atomic<s64>& time) { return Ago(now_ns, load(time)); };

    json submits = json::array();
    for (const Activity::Submit& submit : Activity::RecentSubmits()) {
        submits.push_back({{"tick", submit.tick},
                           {"s_ago", Ago(now_ns, submit.ns)},
                           {"present", submit.present},
                           {"done", submit.tick <= load(gpu.completed_tick)}});
    }
    json working = json::array();
    for (const Activity::RunningWork& work : Activity::RunningWorkNow()) {
        json entry = {{"what", Activity::WorkName(work.work)},
                      {"thread", work.thread},
                      {"for_s", Ago(now_ns, work.since_ns)}};
        if (work.work == Activity::Work::GpuWait) {
            entry["tick"] = work.id;
        } else if (work.id != 0) {
            entry["id"] = fmt::format("{:016x}", work.id);
        }
        working.push_back(std::move(entry));
    }
    const Activity::Builds builds = Activity::PipelineBuilds();
    json meters = json::array();
    for (const Activity::MeterValues& meter : Activity::Meters()) {
        json counters = json::object();
        for (const auto& [name, value] : meter.counters) {
            counters[name] = value;
        }
        meters.push_back({{"kind", meter.kind},
                          {"name", meter.name},
                          {"last_active_s_ago", Ago(now_ns, meter.last_ns)},
                          {"counters", std::move(counters)}});
    }
    const Activity::LoadStage stage = Activity::CurrentLoadStage();
    return {
        {"session_s", Ago(now_ns, Activity::SessionStartNs())},
        {"last_game_frame_s_ago", Ago(now_ns, Activity::LastGuestPresentNs())},
        {"loading",
         {{"stage", stage.stage},
          {"done", stage.value},
          {"total", stage.total},
          {"last_step_s_ago", Ago(now_ns, stage.ns)}}},
        {"gpu_queue",
         {{"submitted_tick", load(gpu.submitted_tick)},
          {"submitted_s_ago", ago(gpu.submitted_ns)},
          {"completed_tick", load(gpu.completed_tick)},
          {"completed_s_ago", ago(gpu.completed_ns)},
          {"recent_submits", std::move(submits)}}},
        {"display",
         {{"presents", load(gpu.presents)}, {"last_present_s_ago", ago(gpu.present_ns)}}},
        {"gpu_thread",
         {{"commands_queued", load(gpu.commands_queued)},
          {"last_queued_s_ago", ago(gpu.command_queued_ns)},
          {"commands_done", load(gpu.commands_done)},
          {"last_done_s_ago", ago(gpu.command_done_ns)}}},
        {"working_now", std::move(working)},
        {"pipeline_builds",
         {{"finished", builds.finished},
          {"total_ms", static_cast<u64>(builds.total_ms)},
          {"recent", BuildList(builds.recent, now_ns)},
          {"slowest", BuildList(builds.slowest, now_ns)}}},
        {"audio_and_video", std::move(meters)},
    };
}

std::string EventsReport(s64 now_ns) {
    std::string text;
    for (const Activity::Event& event : Activity::Events()) {
        const std::time_t time = std::chrono::system_clock::to_time_t(event.time);
        text += fmt::format("{:%Y-%m-%dT%H:%M:%S}Z ({:.1f} s before the report): {}\n",
                            fmt::gmtime(time), static_cast<double>(now_ns - event.ns) / 1e9,
                            event.text);
    }
    return text;
}

json HostMemoryReport() {
    const Common::ProcessMemoryUsage usage = Common::GetProcessMemoryUsage();
    const auto available = Common::GetAvailablePhysicalMemory();
    const auto commit_room = Common::GetProcessCommitRoom();
    return {
        {"process",
         {{"commit_mib", usage.commit >> 20},
          {"resident_mib", usage.working_set >> 20},
          {"private_resident_mib", usage.private_working_set >> 20},
          {"page_faults", Common::GetProcessPageFaults()}}},
        {"host",
         {{"ram_mib", Common::GetMemInfo().TotalPhysicalMemory >> 20},
          {"swap_mib", Common::GetMemInfo().TotalSwapMemory >> 20},
          {"available_mib", available ? json(*available >> 20) : json{}},
          {"commit_mib", usage.system_commit >> 20},
          {"commit_limit_mib", usage.system_commit_limit >> 20},
          {"commit_room_mib", commit_room ? json(*commit_room >> 20) : json{}}}},
    };
}

std::string GuestThreadsReport(System& system, const std::function<void(std::string)>& early) {
    Kernel::KernelCore& kernel = system.Kernel();
    system.RegisterHostThread();

    std::string text = "Guest threads. A thread that is on a core now shows where it was when it "
                       "last left one.\n";
    auto processes = kernel.GetProcessList();
    std::vector<std::pair<Kernel::KProcess*, std::vector<GuestThread>>> groups;
    for (auto& entry : processes) {
        Kernel::KProcess* const process = entry.GetPointerUnsafe();
        if (process == nullptr) {
            continue;
        }
        auto& [owner, threads] = groups.emplace_back(process, std::vector<GuestThread>{});
        Kernel::KScopedLightLock list_lock{process->GetListLock()};
        for (Kernel::KThread& thread : process->GetThreadList()) {
            if (thread.Open(kernel)) {
                threads.push_back({.thread = &thread});
            }
        }
    }
    {
        Kernel::KScopedSchedulerLock scheduler_lock{kernel};
        for (auto& [process, threads] : groups) {
            for (GuestThread& guest : threads) {
                const Kernel::KThread& thread = *guest.thread;
                guest.id = thread.GetThreadId();
                guest.priority = thread.GetPriority();
                guest.core = thread.GetActiveCore();
                guest.state = GetThreadState(&thread);
                for (size_t core = 0; core < Core::Hardware::NUM_CPU_CORES; ++core) {
                    guest.running |= kernel.Scheduler(core).GetSchedulerCurrentThread() == &thread;
                }
                if (thread.IsWaitingForConditionVariable()) {
                    guest.wait_key = thread.GetConditionVariableKey();
                }
                if (const Kernel::KThread* const holder = thread.GetLockOwner(kernel)) {
                    guest.lock_owner = holder->GetThreadId();
                    guest.wait_address = GetInteger(thread.GetAddressKey());
                }
            }
        }
    }
    const auto process_line = [](const Kernel::KProcess& process) {
        return fmt::format("\nprocess {} \"{}\" {:016X}\n", process.GetProcessId(),
                           process.GetName(), process.GetProgramId());
    };
    std::string without_stacks = text;
    for (const auto& [process, threads] : groups) {
        without_stacks += process_line(*process);
        for (const GuestThread& guest : threads) {
            without_stacks += Describe(guest) + '\n';
        }
    }
    early(std::move(without_stacks));

    for (const auto& [process, threads] : groups) {
        text += process_line(*process);
        std::vector<const Kernel::KThread*> pointers;
        for (const GuestThread& guest : threads) {
            pointers.push_back(guest.thread);
        }
        const auto backtraces = GetBacktraces(process, pointers);
        for (size_t i = 0; i < threads.size(); ++i) {
            text += fmt::format("{} \"{}\"\n", Describe(threads[i]),
                                GetThreadName(threads[i].thread).value_or(""));
            for (size_t frame = 0; frame < backtraces[i].size() && frame < 32; ++frame) {
                const BacktraceEntry& entry = backtraces[i][frame];
                text += fmt::format("    #{} {}+{:#x}{}{}\n", frame, entry.module, entry.offset,
                                    entry.name.empty() ? "" : " ", entry.name.substr(0, 160));
            }
            threads[i].thread->Close(kernel);
        }
    }
    return text;
}

} // namespace Core::Nx2Debug
