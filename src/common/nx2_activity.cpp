// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

#include <fmt/format.h>

#include "common/nx2_activity.h"

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach_time.h>
#include <pthread.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace Common::Nx2Activity {

Gpu g_gpu;

namespace {

constexpr size_t NoSlot = ~size_t{0};
constexpr size_t RecentBuilds = 128;
constexpr size_t SlowestBuilds = 32;
constexpr size_t MaxEvents = 400;

struct alignas(64) WorkSlot {
    std::atomic<Work> work{Work::None};
    std::atomic<u64> id{};
    std::atomic<s64> since_ns{};
    std::atomic<u64> thread{};
};
std::array<WorkSlot, 128> g_work;

struct SubmitSlot {
    std::atomic<u64> tick{};
    std::atomic<s64> ns{};
    std::atomic<bool> present{};
};
std::array<SubmitSlot, 64> g_submits;
std::atomic<u64> g_submit_count{};

std::array<std::atomic<s64>, 32768> g_presents{};
std::atomic<u64> g_present_count{};
std::atomic<s64> g_session_start_ns{};

std::atomic<const char*> g_load_stage{""};
std::atomic<u64> g_load_value{};
std::atomic<u64> g_load_total{};
std::atomic<s64> g_load_ns{};

struct BuildLog {
    std::mutex mutex;
    u64 finished{};
    double total_ms{};
    std::deque<Build> recent;
    std::vector<Build> slowest;
};
// Leaked: threads that outlive main's statics may still finish a build or log an event.
BuildLog& Log() {
    static BuildLog* const log = new BuildLog;
    return *log;
}

struct EventLog {
    std::mutex mutex;
    std::deque<Event> events;
    std::optional<std::chrono::milliseconds> slept;
};
EventLog& EventStore() {
    static EventLog* const log = new EventLog;
    return *log;
}

struct MeterList {
    std::mutex mutex;
    std::vector<Meter*> meters;
};
MeterList& MeterStore() {
    static MeterList* const list = new MeterList;
    return *list;
}

void FinishBuild(const Build& build) {
    BuildLog& log = Log();
    std::scoped_lock lock{log.mutex};
    ++log.finished;
    log.total_ms += build.ms;
    log.recent.push_back(build);
    if (log.recent.size() > RecentBuilds) {
        log.recent.pop_front();
    }
    if (log.slowest.size() == SlowestBuilds && log.slowest.back().ms >= build.ms) {
        return;
    }
    const auto at = std::ranges::upper_bound(log.slowest, build.ms, std::greater{}, &Build::ms);
    log.slowest.insert(at, build);
    if (log.slowest.size() > SlowestBuilds) {
        log.slowest.pop_back();
    }
}

/// How long the computer has slept since it started, or no value where the OS doesn't say.
std::optional<std::chrono::milliseconds> TimeAsleep() {
#if defined(_WIN32)
    ULONGLONG awake{};
    if (!QueryUnbiasedInterruptTime(&awake)) {
        return std::nullopt;
    }
    return std::chrono::milliseconds{static_cast<s64>(GetTickCount64()) -
                                     static_cast<s64>(awake / 10'000)};
#elif defined(__APPLE__)
    mach_timebase_info_data_t base{};
    mach_timebase_info(&base);
    const u64 asleep = mach_continuous_time() - mach_absolute_time();
    return std::chrono::milliseconds{
        static_cast<s64>(static_cast<double>(asleep) * base.numer / base.denom / 1'000'000.0)};
#elif defined(__linux__)
    timespec boot{};
    timespec awake{};
    if (clock_gettime(CLOCK_BOOTTIME, &boot) != 0 || clock_gettime(CLOCK_MONOTONIC, &awake) != 0) {
        return std::nullopt;
    }
    return std::chrono::milliseconds{(static_cast<s64>(boot.tv_sec) - awake.tv_sec) * 1000 +
                                     (static_cast<s64>(boot.tv_nsec) - awake.tv_nsec) / 1'000'000};
#else
    return std::nullopt;
#endif
}

} // Anonymous namespace

s64 NowNs() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

u64 CurrentThreadId() noexcept {
    static thread_local const u64 id = [] {
#if defined(_WIN32)
        return static_cast<u64>(GetCurrentThreadId());
#elif defined(__APPLE__)
        u64 thread{};
        pthread_threadid_np(nullptr, &thread);
        return thread;
#elif defined(__linux__)
        return static_cast<u64>(syscall(SYS_gettid));
#else
        return u64{0};
#endif
    }();
    return id;
}

std::string_view WorkName(Work work) noexcept {
    switch (work) {
    case Work::None:
        break;
    case Work::GpuWait:
        return "waiting for a GPU tick";
    case Work::GraphicsBuild:
        return "building a graphics pipeline";
    case Work::ComputeBuild:
        return "building a compute pipeline";
    case Work::Present:
        return "presenting to the display";
    case Work::Composite:
        return "compositing a frame";
    case Work::VideoDecode:
        return "decoding video";
    }
    return "none";
}

WorkScope::WorkScope(Work work_, u64 id_) noexcept
    : work{work_}, id{id_}, begin_ns{NowNs()}, slot{NoSlot} {
    const u64 thread = CurrentThreadId();
    for (size_t i = 0; i < g_work.size(); ++i) {
        const size_t index = (thread + i) % g_work.size();
        WorkSlot& candidate = g_work[index];
        // Fields first would need a second state; a reader that sees them change once is harmless.
        Work expected = Work::None;
        if (candidate.work.load(std::memory_order_relaxed) == Work::None &&
            candidate.work.compare_exchange_strong(expected, work, std::memory_order_acq_rel)) {
            candidate.id.store(id, std::memory_order_relaxed);
            candidate.thread.store(thread, std::memory_order_relaxed);
            candidate.since_ns.store(begin_ns, std::memory_order_release);
            slot = index;
            return;
        }
    }
}

WorkScope::~WorkScope() {
    if (slot != NoSlot) {
        g_work[slot].since_ns.store(0, std::memory_order_relaxed);
        g_work[slot].work.store(Work::None, std::memory_order_release);
    }
    if (work == Work::GraphicsBuild || work == Work::ComputeBuild) {
        const s64 now = NowNs();
        FinishBuild({work, id, now, static_cast<double>(now - begin_ns) / 1e6});
    }
}

std::vector<RunningWork> RunningWorkNow() {
    std::vector<RunningWork> running;
    for (const WorkSlot& slot : g_work) {
        const RunningWork entry{slot.work.load(std::memory_order_acquire),
                                slot.id.load(std::memory_order_relaxed),
                                slot.since_ns.load(std::memory_order_acquire),
                                slot.thread.load(std::memory_order_relaxed)};
        if (entry.work != Work::None && entry.since_ns != 0) {
            running.push_back(entry);
        }
    }
    std::ranges::sort(running, {}, &RunningWork::since_ns);
    return running;
}

Builds PipelineBuilds() {
    BuildLog& log = Log();
    std::scoped_lock lock{log.mutex};
    return {log.finished, log.total_ms, {log.recent.begin(), log.recent.end()}, log.slowest};
}

void NoteSubmit(u64 tick, bool present) noexcept {
    const s64 now = NowNs();
    SubmitSlot& slot =
        g_submits[g_submit_count.fetch_add(1, std::memory_order_relaxed) % g_submits.size()];
    slot.tick.store(tick, std::memory_order_relaxed);
    slot.ns.store(now, std::memory_order_relaxed);
    slot.present.store(present, std::memory_order_relaxed);
    g_gpu.submitted_ns.store(now, std::memory_order_relaxed);
    g_gpu.submitted_tick.store(tick, std::memory_order_relaxed);
}

void NoteGpuTick(u64 tick) noexcept {
    // Two threads can see two ticks complete and arrive here in the other order.
    u64 known = g_gpu.completed_tick.load(std::memory_order_relaxed);
    do {
        if (tick <= known) {
            return;
        }
    } while (!g_gpu.completed_tick.compare_exchange_weak(known, tick, std::memory_order_relaxed));
    g_gpu.completed_ns.store(NowNs(), std::memory_order_relaxed);
}

void NoteHostPresent() noexcept {
    g_gpu.presents.fetch_add(1, std::memory_order_relaxed);
    g_gpu.present_ns.store(NowNs(), std::memory_order_relaxed);
}

std::vector<Submit> RecentSubmits() {
    std::vector<Submit> submits;
    for (const SubmitSlot& slot : g_submits) {
        if (const s64 ns = slot.ns.load(std::memory_order_relaxed); ns != 0) {
            submits.push_back({slot.tick.load(std::memory_order_relaxed), ns,
                               slot.present.load(std::memory_order_relaxed)});
        }
    }
    std::ranges::sort(submits, {}, &Submit::ns);
    return submits;
}

void ResetGpu() noexcept {
    for (auto* const counter : {&g_gpu.submitted_tick, &g_gpu.completed_tick, &g_gpu.presents,
                                &g_gpu.commands_queued, &g_gpu.commands_done}) {
        counter->store(0, std::memory_order_relaxed);
    }
    for (auto* const time : {&g_gpu.submitted_ns, &g_gpu.completed_ns, &g_gpu.present_ns,
                             &g_gpu.command_queued_ns, &g_gpu.command_done_ns}) {
        time->store(0, std::memory_order_relaxed);
    }
    for (SubmitSlot& slot : g_submits) {
        slot.ns.store(0, std::memory_order_relaxed);
    }
}

void NoteGuestPresent(s64 ns) noexcept {
    const u64 count = g_present_count.fetch_add(1, std::memory_order_relaxed);
    g_presents[count % g_presents.size()].store(ns, std::memory_order_release);
}

std::vector<s64> GuestPresentsSince(s64 begin_ns) {
    std::vector<s64> times;
    begin_ns = (std::max)(begin_ns, SessionStartNs());
    for (const auto& slot : g_presents) {
        if (const s64 ns = slot.load(std::memory_order_acquire); ns != 0 && ns >= begin_ns) {
            times.push_back(ns);
        }
    }
    std::ranges::sort(times);
    return times;
}

s64 LastGuestPresentNs() noexcept {
    const u64 count = g_present_count.load(std::memory_order_relaxed);
    if (count == 0) {
        return 0;
    }
    const s64 ns = g_presents[(count - 1) % g_presents.size()].load(std::memory_order_acquire);
    return ns >= SessionStartNs() ? ns : 0;
}

void NoteLoadStage(const char* stage, u64 value, u64 total) noexcept {
    g_load_value.store(value, std::memory_order_relaxed);
    g_load_total.store(total, std::memory_order_relaxed);
    g_load_ns.store(NowNs(), std::memory_order_relaxed);
    g_load_stage.store(stage, std::memory_order_release);
}

LoadStage CurrentLoadStage() noexcept {
    return {
        g_load_stage.load(std::memory_order_acquire), g_load_value.load(std::memory_order_relaxed),
        g_load_total.load(std::memory_order_relaxed), g_load_ns.load(std::memory_order_relaxed)};
}

Meter::Meter(const char* kind_, std::string name_, const Labels& labels_)
    : kind{kind_}, name{std::move(name_)}, labels{labels_} {
    MeterList& list = MeterStore();
    std::scoped_lock lock{list.mutex};
    list.meters.push_back(this);
}

Meter::~Meter() {
    MeterList& list = MeterStore();
    std::scoped_lock lock{list.mutex};
    std::erase(list.meters, this);
}

void Meter::Rename(std::string name_) {
    std::scoped_lock lock{MeterStore().mutex};
    name = std::move(name_);
}

struct MeterReader {
    static MeterValues Read(const Meter& meter) {
        MeterValues values{
            meter.kind, meter.name, {}, meter.last_ns.load(std::memory_order_relaxed)};
        for (size_t i = 0; i < Meter::Counters; ++i) {
            if (meter.labels[i] != nullptr) {
                values.counters.emplace_back(meter.labels[i],
                                             meter.counters[i].load(std::memory_order_relaxed));
            }
        }
        return values;
    }
};

std::vector<MeterValues> Meters() {
    MeterList& list = MeterStore();
    std::scoped_lock lock{list.mutex};
    std::vector<MeterValues> values;
    for (const Meter* const meter : list.meters) {
        values.push_back(MeterReader::Read(*meter));
    }
    return values;
}

void AddEvent(std::string text) {
    EventLog& log = EventStore();
    std::scoped_lock lock{log.mutex};
    log.events.push_back({std::chrono::system_clock::now(), NowNs(), std::move(text)});
    if (log.events.size() > MaxEvents) {
        log.events.pop_front();
    }
}

std::vector<Event> Events() {
    EventLog& log = EventStore();
    std::scoped_lock lock{log.mutex};
    return {log.events.begin(), log.events.end()};
}

void BeginSession(std::string text) {
    g_session_start_ns.store(NowNs(), std::memory_order_relaxed);
    NoteLoadStage("", 0, 0);
    ResetGpu();
    CheckForSleep();
    AddEvent(std::move(text));
}

s64 SessionStartNs() noexcept {
    return g_session_start_ns.load(std::memory_order_relaxed);
}

void CheckForSleep() {
    const auto asleep = TimeAsleep();
    if (!asleep) {
        return;
    }
    EventLog& log = EventStore();
    std::chrono::milliseconds slept{};
    {
        std::scoped_lock lock{log.mutex};
        slept = *asleep - log.slept.value_or(*asleep);
        log.slept = asleep;
    }
    if (slept >= std::chrono::seconds{2}) {
        AddEvent(fmt::format("The computer woke up after {} s of sleep", slept.count() / 1000));
    }
}

} // namespace Common::Nx2Activity
