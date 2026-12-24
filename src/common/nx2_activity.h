// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

/// Always-on counters of what the emulator is doing, for bug reports (docs/nx2/bug-bundle.md).
/// Writers store relaxed atomics; readers take no emulator lock and touch no emulator object, so a
/// report can be made while the GPU thread, a guest core or the loader is stuck.
namespace Common::Nx2Activity {

/// Nanoseconds on the steady clock, as every *_ns below.
[[nodiscard]] s64 NowNs() noexcept;

/// The OS id of the calling thread, as Nx2Sampler::StackSnapshot prints it.
[[nodiscard]] u64 CurrentThreadId() noexcept;

/// Work that calls the driver or waits for the GPU, and so may never return.
enum class Work : u32 {
    None,
    GpuWait,
    GraphicsBuild,
    ComputeBuild,
    Present,
    Composite,
    VideoDecode
};

[[nodiscard]] std::string_view WorkName(Work work) noexcept;

/// Lists the calling thread as doing `work` while it lives. id is the GPU tick waited for or the
/// pipeline's hash. Finished pipeline builds are kept with their time.
class WorkScope {
public:
    explicit WorkScope(Work work, u64 id = 0) noexcept;
    ~WorkScope();

    WorkScope(const WorkScope&) = delete;
    WorkScope& operator=(const WorkScope&) = delete;

private:
    Work work;
    u64 id;
    s64 begin_ns;
    size_t slot;
};

struct RunningWork {
    Work work;
    u64 id;
    s64 since_ns;
    u64 thread;
};
/// Everything in a WorkScope now, the longest first.
[[nodiscard]] std::vector<RunningWork> RunningWorkNow();

struct Build {
    Work work;
    u64 hash;
    s64 end_ns;
    double ms;
};
struct Builds {
    u64 finished{};
    double total_ms{};
    /// Newest last
    std::vector<Build> recent;
    /// Slowest first
    std::vector<Build> slowest;
};
[[nodiscard]] Builds PipelineBuilds();

/// The host GPU queue and the GPU thread's command queue.
struct Gpu {
    std::atomic<u64> submitted_tick{};
    std::atomic<s64> submitted_ns{};
    std::atomic<u64> completed_tick{};
    std::atomic<s64> completed_ns{};
    std::atomic<u64> presents{};
    std::atomic<s64> present_ns{};
    std::atomic<u64> commands_queued{};
    std::atomic<s64> command_queued_ns{};
    std::atomic<u64> commands_done{};
    std::atomic<s64> command_done_ns{};
};
extern Gpu g_gpu;

struct Submit {
    u64 tick;
    s64 ns;
    bool present;
};
void NoteSubmit(u64 tick, bool present) noexcept;
void NoteGpuTick(u64 tick) noexcept;
void NoteHostPresent() noexcept;
/// Oldest first
[[nodiscard]] std::vector<Submit> RecentSubmits();
/// A new renderer counts its ticks from the start again.
void ResetGpu() noexcept;

/// Guest presents of the last minutes (a ring; at 60 fps it holds nine minutes).
void NoteGuestPresent(s64 ns) noexcept;
/// The times of the guest presents since begin_ns, oldest first.
[[nodiscard]] std::vector<s64> GuestPresentsSince(s64 begin_ns);
/// 0 before the first one of this session.
[[nodiscard]] s64 LastGuestPresentNs() noexcept;

/// The shader cache loading screen: Prepare, Build, Complete, Warm.
void NoteLoadStage(const char* stage, u64 value, u64 total) noexcept;
struct LoadStage {
    const char* stage;
    u64 value;
    u64 total;
    s64 ns;
};
[[nodiscard]] LoadStage CurrentLoadStage() noexcept;

/// A named set of counters that an audio stream or a video decoder keeps while it lives.
class Meter {
public:
    static constexpr size_t Counters = 6;
    using Labels = std::array<const char*, Counters>;

    Meter(const char* kind, std::string name, const Labels& labels);
    ~Meter();

    Meter(const Meter&) = delete;
    Meter& operator=(const Meter&) = delete;

    void Rename(std::string name);
    void Add(size_t counter, u64 value = 1) noexcept {
        counters[counter].fetch_add(value, std::memory_order_relaxed);
    }
    void Set(size_t counter, u64 value) noexcept {
        counters[counter].store(value, std::memory_order_relaxed);
    }
    void Touch() noexcept {
        last_ns.store(NowNs(), std::memory_order_relaxed);
    }

private:
    friend struct MeterReader;

    const char* kind;
    std::string name;
    Labels labels;
    std::array<std::atomic<u64>, Counters> counters{};
    std::atomic<s64> last_ns{};
};

struct MeterValues {
    std::string kind;
    std::string name;
    std::vector<std::pair<std::string, u64>> counters;
    /// Last Touch, 0 for never
    s64 last_ns;
};
[[nodiscard]] std::vector<MeterValues> Meters();

/// What happened in the session: boots, pauses, changed settings, sleep. Never player text, names
/// or paths.
struct Event {
    std::chrono::system_clock::time_point time;
    s64 ns;
    std::string text;
};
void AddEvent(std::string text);
[[nodiscard]] std::vector<Event> Events();

/// A game starts loading: ends the last session's counters.
void BeginSession(std::string text);
[[nodiscard]] s64 SessionStartNs() noexcept;

/// Adds an event when the computer slept since the last call. Cheap; frontends call it from a
/// timer.
void CheckForSleep();

} // namespace Common::Nx2Activity
