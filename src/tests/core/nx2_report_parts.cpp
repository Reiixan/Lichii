// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/code_module.h"
#include "common/nx2_activity.h"
#include "common/nx2_sampler.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/debugger/nx2_bug_bundle.h"
#include "core/debugger/nx2_report_parts.h"
#include "core/debugger/nx2_session_use.h"
#include "core/debugger/nx2_timed_part.h"
#include "tests/common/temp_dir.h"
#include "tests/core/system_test_context.h"

using namespace std::chrono_literals;
using Core::Nx2Debug::FrameHistory;
using Core::Nx2Debug::ReportState;
using Core::Nx2Debug::TimedPart;
namespace Activity = Common::Nx2Activity;

namespace {

constexpr s64 Second = 1'000'000'000;

/// A thread stuck in a lock until it is let go.
class StuckThread {
public:
    explicit StuckThread(const char* name)
        : thread{[this, name] {
              Common::SetCurrentThreadName(name);
              const Activity::WorkScope work{Activity::Work::GpuWait, 4242};
              started = true;
              std::scoped_lock lock{gate};
          }} {
        while (!started) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(50ms);
    }
    ~StuckThread() {
        held.unlock();
        thread.join();
    }

private:
    std::mutex gate;
    std::unique_lock<std::mutex> held{gate};
    std::atomic<bool> started{};
    std::thread thread;
};

} // Anonymous namespace

TEST_CASE("A stuck part of a report is left behind when its time is up", "[core][nx2_report]") {
    const auto gate = std::make_shared<std::mutex>();
    std::unique_lock held{*gate};
    const std::atomic<bool> stop{false};
    const auto begin = std::chrono::steady_clock::now();
    TimedPart<std::string> stuck{200ms, [gate](const TimedPart<std::string>::Early& early) {
                                     early("early");
                                     std::scoped_lock lock{*gate};
                                     return std::string{"whole"};
                                 }};
    TimedPart<std::string> quick{10s, [](const auto&) { return std::string{"quick"}; }};
    TimedPart<std::string> failing{
        10s, [](const auto&) -> std::string { throw std::runtime_error{"broken"}; }};

    const auto outcome = stuck.Take(stop);
    REQUIRE(std::chrono::steady_clock::now() - begin < 5s);
    REQUIRE(outcome.value == "early");
    REQUIRE_FALSE(outcome.error.empty());
    REQUIRE(quick.Take(stop).value == "quick");
    REQUIRE(quick.Take(stop).error.empty());
    REQUIRE_FALSE(failing.Take(stop).value);
    REQUIRE(failing.Take(stop).error == "broken");

    REQUIRE_FALSE(stuck.State()->WaitEnded(std::chrono::steady_clock::now()));
    held.unlock();
    REQUIRE(stuck.State()->WaitEnded(std::chrono::steady_clock::now() + 10s));
    REQUIRE(stuck.Take(stop).value == "whole");
}

TEST_CASE("The end of the game stops the wait for a part", "[core][nx2_report]") {
    const auto gate = std::make_shared<std::mutex>();
    const std::scoped_lock held{*gate};
    std::atomic<bool> stop{false};
    TimedPart<int> stuck{1h, [gate](const auto&) {
                             std::scoped_lock lock{*gate};
                             return 1;
                         }};
    std::jthread stopper{[&stop] {
        std::this_thread::sleep_for(100ms);
        stop = true;
    }};
    REQUIRE_FALSE(stuck.Take(stop).value);
}

TEST_CASE("A report tells a stuck game from a loading one", "[core][nx2_report]") {
    const s64 now = 1000 * Second;
    REQUIRE(ReportState({false, false, now, 0, 0, 0}) == "menu");
    REQUIRE(ReportState({true, true, now, now - 90 * Second, 0, 0}) == "paused");
    REQUIRE(ReportState({true, false, now, now - 90 * Second, now - Second, 0}) == "running");
    REQUIRE(ReportState({true, false, now, now - 90 * Second, now - 6 * Second, 0}) == "stuck");
    REQUIRE(ReportState({true, false, now, now - 90 * Second, 0, now - Second}) == "loading");
    REQUIRE(ReportState({true, false, now, now - 90 * Second, 0, now - 61 * Second}) == "stuck");
    REQUIRE(ReportState({true, false, now, now - 30 * Second, 0, 0}) == "loading");
}

TEST_CASE("Frame history shows when frames stopped", "[core][nx2_report]") {
    std::vector<s64> frames;
    for (s64 ns = 0; ns < 2 * Second; ns += Second / 50) {
        frames.push_back(100 * Second + ns);
    }
    frames.push_back(102 * Second + Second / 2);
    const auto history = FrameHistory(frames, 105 * Second);
    REQUIRE(history["seconds"] == 6);
    u64 total = 0;
    for (const auto& fps : history["fps"]) {
        total += fps.get<u64>();
    }
    REQUIRE(total == frames.size());
    REQUIRE(history["fps"].back() == 0);
    REQUIRE(history["slow_frames"].size() == 1);
    REQUIRE(history["slow_frames"][0]["ms"] == 520);
    REQUIRE(FrameHistory({}, 0)["seconds"] == 0);
}

TEST_CASE("A host stack snapshot shows the thread that is stuck", "[core][nx2_report]") {
    const StuckThread stuck{"StuckGPU"};
    std::string unnamed;
    const std::string text =
        Nx2Sampler::StackSnapshot(2, 50, [&unnamed](const std::string& early) { unnamed = early; });
    for (const std::string& report : {text, unnamed}) {
        const size_t at = report.find("thread \"StuckGPU\"");
        INFO(report);
        REQUIRE(at != std::string::npos);
        const std::string own = report.substr(at, report.find("\nthread ", at + 1) - at);
        REQUIRE(own.find("2 of 2 samples") != std::string::npos);
        REQUIRE(own.find("#0 ") != std::string::npos);
        REQUIRE(own.find("tests") != std::string::npos);
    }
}

TEST_CASE("Work that never returns is in the activity report", "[core][nx2_report]") {
    const StuckThread stuck{"StuckGPU"};
    const auto report = Core::Nx2Debug::ActivityReport(Activity::NowNs());
    bool found = false;
    for (const auto& work : report["working_now"]) {
        found |= work["what"] == "waiting for a GPU tick" && work["tick"] == 4242 &&
                 work["for_s"].get<double>() >= 0.04;
    }
    REQUIRE(found);
}

TEST_CASE("A bug report works with no game running", "[core][nx2_report]") {
    const ScopedSystemTestContext context;
    const Tests::TempDir directory{"lichii-bug-report"};
    const auto abandoned = directory.Path() / ".work-20260101-120000-1";
    const auto recent = directory.Path() / ".work-20260102-120000-1";
    std::filesystem::create_directories(abandoned / "frame");
    std::filesystem::create_directories(recent);
    std::filesystem::last_write_time(abandoned, std::filesystem::file_time_type::clock::now() -
                                                    std::chrono::hours{25});
    Core::System system;
    system.Initialize();
    Core::Nx2Debug::BugBundle bundle{system, {.trigger = "ui", .directory = directory.Path()}};
    REQUIRE_FALSE(std::filesystem::exists(abandoned));
    REQUIRE(std::filesystem::exists(recent));
    const std::atomic<bool> stop{false};
    bundle.Capture(stop);
    const auto small = bundle.Write("It never starts");
    REQUIRE(std::filesystem::exists(small.path));
    REQUIRE(small.manifest["state"] == "menu");
    REQUIRE(small.manifest["game"].is_null());
    const std::string date = small.manifest["build"]["date"];
    REQUIRE(date.size() == 20);
    REQUIRE(date[10] == 'T');
    REQUIRE(date.back() == 'Z');
    const auto program = Common::MainCodeModule();
    REQUIRE(program);
    REQUIRE(program->name.starts_with("tests"));
    if (!program->build_id.empty()) {
        REQUIRE(small.manifest["build"]["build_id"] == program->build_id);
        REQUIRE(program->build_id.find_first_not_of("0123456789abcdef") == std::string::npos);
        REQUIRE(program->build_id.size() >= 32);
    }
    REQUIRE(small.manifest["description"] == "It never starts");
    REQUIRE_FALSE(small.frame_error.empty());
    const auto large = bundle.Write("", Core::Nx2Debug::BugBundle::UPLOAD_SIZE_LIMIT);
    REQUIRE(large.manifest["size_limit"] == Core::Nx2Debug::BugBundle::UPLOAD_SIZE_LIMIT);
    std::vector<std::string> paths;
    for (const auto& part : large.manifest["parts"]) {
        paths.push_back(part["path"]);
    }
    for (const char* const wanted :
         {"activity.json", "memory.json", "threads-host.txt", "settings.txt"}) {
        INFO(wanted);
        REQUIRE(std::ranges::find(paths, wanted) != paths.end());
    }
}

TEST_CASE("The teardown of a game waits for a report that still reads it", "[core][nx2_report]") {
    using Core::Nx2Debug::SessionUse;
    const auto gate = std::make_shared<std::mutex>();
    std::unique_lock held{*gate};
    const std::atomic<bool> stop{false};
    auto use = SessionUse::Begin();
    REQUIRE(use);
    TimedPart<int> stuck{50ms, [gate, use](const auto&) {
                             std::scoped_lock lock{*gate};
                             return 1;
                         }};
    use.reset();
    REQUIRE_FALSE(stuck.Take(stop).value);

    std::atomic<bool> freed{false};
    SessionUse::BeginTeardown();
    REQUIRE(SessionUse::Ending());
    REQUIRE_FALSE(SessionUse::Begin());
    std::jthread teardown{[&freed] {
        SessionUse::WaitForAll();
        freed = true;
    }};
    std::this_thread::sleep_for(100ms);
    REQUIRE_FALSE(freed);
    held.unlock();
    teardown.join();
    REQUIRE(freed);
    SessionUse::EndTeardown();
    REQUIRE(SessionUse::Begin());
}
