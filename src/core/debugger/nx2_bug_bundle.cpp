// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <iterator>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <stdexcept>
#include <thread>

#include <fmt/format.h>

#include "common/code_module.h"
#include "common/cpu_features.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/memory_detect.h"
#include "common/nx2_activity.h"
#include "common/nx2_sampler.h"
#include "common/scm_rev.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/debugger/nx2_bug_bundle.h"
#include "core/debugger/nx2_bug_bundle_order.h"
#include "core/debugger/nx2_debug_tools.h"
#include "core/debugger/nx2_report_parts.h"
#include "core/debugger/nx2_report_text.h"
#include "core/debugger/nx2_session_use.h"
#include "core/debugger/nx2_timed_part.h"
#include "core/debugger/nx2_zip.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/loader/loader.h"
#include "video_core/gpu.h"
#include "video_core/nx2_debug_control.h"
#include "video_core/renderer_base.h"

namespace Core::Nx2Debug {
namespace {

using nlohmann::json;
using namespace std::chrono_literals;

constexpr u64 MiB = 1ULL << 20;
/// Room kept for bundle.json and README.md, which are written last.
constexpr u64 MANIFEST_RESERVE = 256 * 1024;
/// A log is kept whole when it takes no more than this share of the limit once compressed, and is
/// otherwise cut to LOG_TRIM.
constexpr u64 LOG_SHARE = 4;
constexpr size_t LOG_TRIM = 8 * MiB;
constexpr size_t CRASH_RECORDS = 5;
/// Frame times kept: the last this many seconds of guest presents.
constexpr u64 FRAME_TIME_SECONDS = 10;
constexpr s64 FRAME_HISTORY_SECONDS = 5 * 60;
/// Capture ids of bug bundles, apart from the debug server's capture_frame ids.
constexpr u64 CAPTURE_ID_BIT = 1ULL << 63;
std::atomic<u64> captures{};

constexpr std::string_view README = R"(# Lichii bug bundle

Written by Lichii's "Report a Bug" (hotkey or Help menu). It holds a screenshot, logs and game
textures and shaders: keep it private to the maintainers.

- bundle.json: start here. Build, game, GPU, what the frame capture holds, frame times, and the
  parts left out to stay under the size limit ("dropped").
- system.json, settings.txt, mods.json: the machine, every setting (with this game's overrides),
  and the game's update, DLC and mods.
- threads-host.txt: every thread of Lichii with its call stack, looked at three times half a second
  apart. Frames are module+offset: resolve them with llvm-symbolizer and this build's symbols.
- threads-guest.txt: every thread of the game with what it waits for and its call stack.
- activity.json: the last frame, the GPU queue, what is waiting on the driver now and for how long,
  pipeline builds, audio streams and video decoders. memory.json: RAM and GPU memory in use.
- events.txt: what happened in the session: boots, pauses, changed settings, sleep.
- frame_history.json: frames per second and the longest frame of each second, up to five minutes.
- crashes/: the crash lines and the end of the log of earlier sessions that crashed.
- screenshot.png: the frame on screen.
- frame/: a frame dump of the next frame (EDEN_NX2_FRAME_DUMP with _SAMPLED). manifest.jsonl lists
  every pass's colour targets, compute storage images, sampled textures and the present source,
  with shader hashes, formats and per-channel stats. Previews are JPEGs, downscaled; stats are
  from the full-precision data.
- frame/shaders/: shaders.jsonl lists each pipeline the frame used, with its key, SPIR-V and
  native programs (named as EDEN_NX2_SHADER_DUMP names them).
- frame_times.json: guest present intervals over the last seconds.
- logs/: eden_log.txt and eden_log.txt.old. A trimmed one keeps the first warnings and errors of
  each kind from the part that was cut.

Browse it with: python3 -I tools/nx2/bundle_index.py <this zip>
)";

std::string LocalStamp(std::time_t time) {
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &time);
#else
    localtime_r(&time, &local);
#endif
    return fmt::format("{:04}{:02}{:02}-{:02}{:02}{:02}", local.tm_year + 1900, local.tm_mon + 1,
                       local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
}

std::string UtcStamp(std::time_t time) {
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &time);
#else
    gmtime_r(&time, &utc);
#endif
    return fmt::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", utc.tm_year + 1900, utc.tm_mon + 1,
                       utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
}

/// The release tag (build-177), nightly-<sha> for a nightly build, or dev-<sha> for a build
/// without one.
std::string BuildTag() {
    const std::string_view tag{Common::g_build_release_tag};
    const auto commit = std::string_view{Common::g_scm_rev}.substr(0, 10);
    std::string out = tag == "nightly"                        ? fmt::format("nightly-{}", commit)
                      : !tag.empty() && !tag.starts_with('@') ? std::string{tag}
                                                              : fmt::format("dev-{}", commit);
    std::ranges::replace_if(
        out, [](char c) { return !std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '.'; },
        '_');
    return out;
}

std::vector<u8> ReadFile(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

/// The text after "<key>" on the first line holding it, in the head of the log.
std::string LogValue(std::string_view head, std::string_view key) {
    const size_t at = head.find(key);
    if (at == std::string_view::npos) {
        return {};
    }
    const size_t begin = at + key.size();
    const size_t end = head.find_first_of("\r\n", begin);
    return std::string{head.substr(begin, end == std::string_view::npos ? end : end - begin)};
}

std::string_view PatchTypeName(FileSys::PatchType type) {
    switch (type) {
    case FileSys::PatchType::Update:
        return "update";
    case FileSys::PatchType::DLC:
        return "dlc";
    case FileSys::PatchType::Mod:
        return "mod";
    }
    return "other";
}

std::vector<u8> Bytes(std::string_view text) {
    return {text.begin(), text.end()};
}

/// The game's name and version, and its update, DLC and mods. Reads the game's files.
json GameReport(System& system, u64 program_id) {
    const FileSys::PatchManager patches{program_id, system.GetFileSystemController(),
                                        system.GetContentProvider()};
    std::string title;
    if (const auto metadata = patches.GetControlMetadata(); metadata.first) {
        title = metadata.first->GetApplicationName();
    }
    if (title.empty()) {
        void(system.GetGameName(title));
    }
    FileSys::VirtualFile update_raw;
    void(system.GetAppLoader().ReadUpdateRaw(update_raw));
    json mods = json::array();
    for (const FileSys::Patch& patch : patches.GetPatches(update_raw)) {
        mods.push_back({{"name", patch.name},
                        {"version", patch.version},
                        {"type", PatchTypeName(patch.type)},
                        {"enabled", patch.enabled}});
    }
    return {{"title", title},
            {"version", system.GetAppLoader().ReadBootVersion(system)},
            {"mods", std::move(mods)}};
}

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

std::filesystem::path PreviousLogPath() {
    auto path = Common::Log::FilePath();
    if (!path.empty()) {
        path += ".old.txt";
    }
    return path;
}

std::filesystem::path CrashRecordDirectory() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "crash-records";
}

/// The records' files, the newest first: their names are the crashes' times.
std::vector<std::filesystem::path> CrashRecords() {
    std::vector<std::filesystem::path> records;
    std::error_code error;
    for (const auto& item : std::filesystem::directory_iterator{CrashRecordDirectory(), error}) {
        if (item.path().extension() == ".txt") {
            records.push_back(item.path());
        }
    }
    std::ranges::sort(records, std::greater{});
    return records;
}

std::time_t FileTime(const std::filesystem::path& path) {
    std::error_code error;
    const auto written = std::filesystem::last_write_time(path, error);
    if (error) {
        return 0;
    }
    const auto age = std::filesystem::file_time_type::clock::now() - written;
    return std::time(nullptr) -
           static_cast<std::time_t>(std::chrono::duration_cast<std::chrono::seconds>(age).count());
}

} // Anonymous namespace

void KeepCrashRecord() {
    // A crash is the last thing its log holds.
    constexpr std::streamoff HeadBytes = 64 * 1024;
    constexpr std::streamoff TailBytes = 512 * 1024;
    try {
        const auto path = PreviousLogPath();
        std::error_code error;
        const auto size = static_cast<std::streamoff>(std::filesystem::file_size(path, error));
        if (path.empty() || error) {
            return;
        }
        std::ifstream file{path, std::ios::binary};
        const auto read = [&file](std::streamoff from, std::streamoff bytes) {
            std::string text(static_cast<size_t>(bytes), '\0');
            file.seekg(from);
            file.read(text.data(), bytes);
            text.resize(static_cast<size_t>(file.gcount()));
            return text;
        };
        std::string log = read(0, (std::min)(size, HeadBytes));
        const std::streamoff tail = (std::max)(HeadBytes, size - TailBytes);
        if (tail < size) {
            std::string end = read(tail, size - tail);
            log = tail == HeadBytes ? log + end : JoinLogParts(log, end);
        }
        const std::string record = CrashRecord(RedactLog(std::move(log)));
        if (record.empty()) {
            return;
        }
        const auto directory = CrashRecordDirectory();
        std::filesystem::create_directories(directory);
        std::ofstream{directory / fmt::format("{}.txt", LocalStamp(FileTime(path))), std::ios::binary}
            << record;
        const auto records = CrashRecords();
        for (size_t i = CRASH_RECORDS; i < records.size(); ++i) {
            std::filesystem::remove(records[i], error);
        }
    } catch (const std::exception& failure) {
        LOG_WARNING(Debug, "No crash record of the previous session: {}", failure.what());
    }
}

std::filesystem::path BugBundle::DefaultDirectory() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "bug-reports";
}

/// Removes what reports left behind when Lichii ended while it made them. A folder in use by
/// another Lichii is never this old.
static void RemoveAbandonedWork(const std::filesystem::path& directory) {
    std::error_code error;
    std::vector<std::filesystem::path> abandoned;
    for (const auto& item : std::filesystem::directory_iterator{directory, error}) {
        const auto changed = item.last_write_time(error);
        if (!error && item.path().filename().generic_u8string().starts_with(u8".work-") &&
            std::filesystem::file_time_type::clock::now() - changed > std::chrono::days{1}) {
            abandoned.push_back(item.path());
        }
    }
    for (const auto& path : abandoned) {
        std::filesystem::remove_all(path, error);
    }
}

BugBundle::BugBundle(System& system_, Options options_)
    : system{system_}, options{std::move(options_)} {
    if (options.directory.empty()) {
        options.directory = DefaultDirectory();
    }
    RemoveAbandonedWork(options.directory);
    const std::time_t now = std::time(nullptr);
    const u64 program_id = system.GetApplicationProcessProgramID();
    file_name =
        fmt::format("lichii-bug-{}-{:016X}-{}.zip", BuildTag(), program_id, LocalStamp(now));
    work = options.directory / fmt::format(".work-{}-{}", LocalStamp(now), captures.load() + 1);
    const std::string platform{Common::g_build_release_platform};
    const auto program = Common::MainCodeModule();
    report = {
        {"format", "lichii-bug-bundle"},
        {"version", 1},
        {"created", UtcStamp(now)},
        {"trigger", options.trigger},
        {"build",
         {{"tag", BuildTag()},
          {"name", std::string{Common::g_build_fullname}},
          {"version", std::string{Common::g_build_version}},
          {"scm_rev", std::string{Common::g_scm_rev}},
          {"branch", std::string{Common::g_scm_branch}},
          {"date", std::string{Common::g_build_date}},
          {"platform", platform.empty() ? json{} : json(platform)},
          {"package", platform.empty()             ? json{}
                      : platform.ends_with("-pgo") ? json("pgo")
                                                   : json("standard")},
          {"build_id", program && !program->build_id.empty() ? json(program->build_id) : json{}}}},
    };
}

BugBundle::~BugBundle() {
    std::error_code error;
    std::filesystem::remove_all(work, error);
}

void BugBundle::Capture(const std::atomic<bool>& stop) {
    std::filesystem::create_directories(work);
    const auto use = SessionUse::Begin();
    const bool powered = use && system.IsPoweredOn();

    // What takes no emulator lock first, so it shows the moment the player asked.
    const s64 now_ns = Common::Nx2Activity::NowNs();
    const s64 last_present_ns = Common::Nx2Activity::LastGuestPresentNs();
    activity = ActivityReport(now_ns);
    events = EventsReport(now_ns);
    frame_history = FrameHistory(
        Common::Nx2Activity::GuestPresentsSince(now_ns - FRAME_HISTORY_SECONDS * 1'000'000'000), now_ns);
    memory = HostMemoryReport();
    report["state"] =
        ReportState({.powered = powered,
                     .paused = powered && system.IsPaused(),
                     .now_ns = now_ns,
                     .session_start_ns = Common::Nx2Activity::SessionStartNs(),
                     .last_present_ns = last_present_ns,
                     .last_load_step_ns = Common::Nx2Activity::CurrentLoadStage().ns});
    report["last_game_frame_s_ago"] = activity["last_game_frame_s_ago"];
    settings = SettingsReport();
    const u64 presents = g_nx2_present_count.load(std::memory_order_relaxed);
    const u64 capacity = g_nx2_present_times_ns.size();
    frame_times = ReadFrameTimes(presents > capacity ? presents - capacity : 0, presents,
                                 static_cast<u64>(now_ns) - FRAME_TIME_SECONDS * 1'000'000'000ULL,
                                 static_cast<u64>(now_ns), 60.0, capacity);
    frame_times["seconds"] = FRAME_TIME_SECONDS;

    TimedPart<std::string> host_part{10s, [](const TimedPart<std::string>::Early& early) {
        return Nx2Sampler::StackSnapshot(3, 500, early);
    }};
    const auto take = [&](std::string_view what, auto& part, auto& target) {
        auto outcome = part.Take(stop);
        if (outcome.value) {
            target = std::move(*outcome.value);
        }
        if (!outcome.error.empty()) {
            incomplete.push_back({{"what", what}, {"error", outcome.error}});
        }
    };

    Common::Log::Flush();
    std::string head(64 * 1024, '\0');
    {
        std::ifstream log{Common::Log::FilePath(), std::ios::binary};
        log.read(head.data(), static_cast<std::streamsize>(head.size()));
        head.resize(static_cast<size_t>(log.gcount()));
    }
    std::string cpu = LogValue(head, "Host CPU: ");
#ifdef ARCHITECTURE_x86_64
    if (cpu.empty()) {
        cpu = std::string{Common::g_cpu_caps.cpu_string,
                          strnlen(Common::g_cpu_caps.cpu_string, sizeof(Common::g_cpu_caps.cpu_string))};
    }
#endif
    report["system"] = {{"os", LogValue(head, "Host OS: ")},
                        {"cpu", cpu},
                        {"threads", std::thread::hardware_concurrency()},
                        {"ram_mib", Common::GetMemInfo().TotalPhysicalMemory / MiB}};
    system_report = {{"system", report["system"]}, {"docked", Settings::IsDockedMode()}};
    mods = json::array();
    if (!powered) {
        report["game"] = nullptr;
        report["gpu"] = nullptr;
        screenshot_error = frame_error = "no game is running";
        if (options.on_screenshot) {
            options.on_screenshot({});
        }
        take("host threads", host_part, host_threads);
        return;
    }

    TimedPart<std::string> guest_part{
        8s, [use, &game_system = system](const TimedPart<std::string>::Early& early) {
            return GuestThreadsReport(game_system, early);
        }};
    TimedPart<json> gpu_memory_part{5s, [use, &game_system = system](const TimedPart<json>::Early&) {
        return json(game_system.GPU().Renderer().DescribeMemory());
    }};
    const u64 program_id = system.GetApplicationProcessProgramID();
    TimedPart<json> game_part{
        10s, [use, program_id, &game_system = system](const TimedPart<json>::Early&) {
            return GameReport(game_system, program_id);
        }};

    const bool vulkan =
        Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Vulkan;
    const auto frames_shown = [] {
        return Common::Nx2Activity::g_gpu.presents.load(std::memory_order_relaxed) +
               g_nx2_present_count.load(std::memory_order_relaxed);
    };
    const u64 id = CAPTURE_ID_BIT | ++captures;
    const u64 first_frame = frames_shown();
    const auto requested = std::chrono::steady_clock::now();
    if (vulkan) {
        VideoCore::Nx2Debug::RequestCapture({.id = id,
                                             .directory = work / "frame",
                                             .sampled = true,
                                             .buffers = false,
                                             .shaders = true,
                                             .raw = false,
                                             .size_cap = 1ULL << 30,
                                             .preview_max = 512,
                                             .preview_jpeg = true});
    } else {
        frame_error = "frame capture needs the Vulkan renderer";
    }
    try {
        screenshot = CaptureScreenshot(system, 1080, 5s, stop).bytes;
    } catch (const std::exception& failure) {
        screenshot_error = failure.what();
    }
    if (options.on_screenshot) {
        options.on_screenshot(screenshot);
    }

    const auto& device = system.GPU().Renderer().GetDeviceInfo();
    report["gpu"] = {{"renderer", vulkan ? "vulkan" : "other"},
                     {"device", device.model},
                     {"driver", device.driver},
                     {"api", device.api_version.empty() ? device.api : device.api_version}};
    json features = json::object();
    for (const auto& [feature, supported] : device.features) {
        features[feature] = supported;
    }
    system_report["gpu"] = report["gpu"];
    system_report["device_local_memory_mib"] = device.device_local_memory / MiB;
    system_report["features"] = std::move(features);
    system_report["extensions"] = device.extensions;

    json game = {{"title", ""}, {"version", ""}, {"mods", json::array()}};
    take("host threads", host_part, host_threads);
    take("guest threads", guest_part, guest_threads);
    take("GPU memory", gpu_memory_part, memory["gpu"]);
    take("game, update, DLC and mods", game_part, game);
    mods = std::move(game["mods"]);
    report["game"] = {{"title", game["title"]},
                      {"program_id", fmt::format("{:016X}", program_id)},
                      {"version", game["version"]},
                      {"switch2", Settings::CurrentProgramIsSwitch2()}};

    if (!vulkan) {
        return;
    }
    for (;;) {
        if (const auto finished = VideoCore::Nx2Debug::WaitCapture(id, 250ms)) {
            frame_error = finished->error;
            return;
        }
        const auto waited = std::chrono::steady_clock::now() - requested;
        if (stop.load(std::memory_order_relaxed) || SessionUse::Ending()) {
            frame_error = "the game stopped before the frame capture finished";
        } else if (waited >= options.capture_timeout) {
            frame_error = fmt::format("no frame capture within {} s (paused or loading?)",
                                      options.capture_timeout.count());
        } else if (waited >= options.first_frame_timeout && frames_shown() == first_frame) {
            frame_error = fmt::format("no frame was shown for {} s (stuck, paused or loading)",
                                      options.first_frame_timeout.count());
        } else {
            continue;
        }
        VideoCore::Nx2Debug::CancelCapture(id);
        return;
    }
}

BugBundle::Result BugBundle::Write(std::string_view description, std::optional<u64> size_limit) {
    std::filesystem::create_directories(options.directory);
    Result result{.path = options.directory / file_name};
    auto partial = result.path;
    partial += ".partial";
    SCOPE_EXIT {
        std::error_code error;
        std::filesystem::remove(partial, error);
    };
    ZipWriter zip{partial};
    json parts = json::array();
    json dropped = json::array();
    const u64 limit = size_limit.value_or(options.size_limit);
    const u64 budget = limit > MANIFEST_RESERVE ? limit - MANIFEST_RESERVE : 0;

    const auto add = [&](std::string name, std::span<const u8> data, bool compress,
                         std::string note = {}) {
        const ZipWriter::Entry entry = ZipWriter::Prepare(std::move(name), data, compress);
        if (zip.Size() + entry.ZipBytes() > budget) {
            return false;
        }
        zip.Add(entry);
        json part = {{"path", entry.name}, {"bytes", entry.data.size()}};
        if (!note.empty()) {
            part["note"] = std::move(note);
        }
        parts.push_back(std::move(part));
        return true;
    };
    const auto drop = [&](std::string what, size_t files, u64 bytes) {
        result.dropped.push_back(fmt::format("{}: {} files, {:.1f} MiB", what, files,
                                             static_cast<double>(bytes) / MiB));
        dropped.push_back({{"what", std::move(what)},
                           {"files", files},
                           {"bytes", bytes},
                           {"reason", "size limit"}});
    };
    /// Adds every file that fits in the room left, in the given order; the rest are listed as
    /// dropped. A file too big for the room does not keep the smaller ones behind it out.
    const auto add_group = [&](std::string_view what,
                               const std::vector<std::pair<std::string, std::filesystem::path>>& files,
                               bool compress) {
        size_t left = 0;
        u64 left_bytes = 0;
        for (const auto& [name, path] : files) {
            const std::vector<u8> data = ReadFile(path);
            if (!add(name, data, compress)) {
                ++left;
                left_bytes += data.size();
            }
        }
        if (left != 0) {
            drop(std::string{what}, left, left_bytes);
        }
    };

    add("system.json", Bytes(system_report.dump(2)), true);
    add("settings.txt", Bytes(settings), true);
    add("mods.json", Bytes(mods.dump(2)), true);
    add("frame_times.json", Bytes(frame_times.dump(2)), true);
    add("frame_history.json", Bytes(frame_history.dump()), true);
    add("activity.json", Bytes(activity.dump(2)), true);
    add("memory.json", Bytes(memory.dump(2)), true);
    add("events.txt", Bytes(events), true);
    for (const auto& [name, text] : {std::pair{"threads-host.txt", &host_threads},
                                     std::pair{"threads-guest.txt", &guest_threads}}) {
        if (!text->empty()) {
            add(name, Bytes(Redact(*text)), true);
        }
    }
    json crashes = json::array();
    for (const auto& path : CrashRecords()) {
        const std::string name = path.filename().string();
        if (add("crashes/" + name, Bytes(ReadText(path)), true)) {
            crashes.push_back(path.stem().string());
        }
    }
    if (!screenshot.empty() && !add("screenshot.png", screenshot, false)) {
        drop("screenshot", 1, screenshot.size());
    }

    const auto frame_dir = work / "frame";
    json frame = {{"captured", false}, {"error", frame_error}};
    std::map<std::string, std::vector<std::pair<std::string, std::filesystem::path>>, std::less<>>
        images;
    std::vector<u32> sampled_pass;
    if (frame_error.empty() && std::filesystem::exists(frame_dir / "manifest.jsonl")) {
        frame = {{"captured", true}, {"error", ""}, {"preview_max", 512}, {"preview", "jpeg"}};
        std::ifstream manifest{frame_dir / "manifest.jsonl"};
        for (std::string line; std::getline(manifest, line);) {
            const json entry = json::parse(line, nullptr, false);
            if (entry.is_discarded()) {
                continue;
            }
            const std::string kind = entry.value("kind", std::string{});
            if (kind == "frame") {
                frame["frame"] = entry.value("frame", u64{0});
            } else if (kind == "summary") {
                for (const char* const key :
                     {"images", "passes", "draws", "dispatches", "pipelines", "programs", "truncated"}) {
                    if (entry.contains(key)) {
                        frame[key] = entry[key];
                    }
                }
            } else if (entry.contains("preview") && entry["preview"].is_string()) {
                const std::string preview = entry["preview"].get<std::string>();
                if (kind == "sampled") {
                    sampled_pass.push_back(entry.value("pass", BUNDLE_NO_PASS));
                }
                images[kind].emplace_back("frame/" + preview, frame_dir / preview);
            }
        }
        // Nearest the present first, one image from every pass before any pass gets a second, so a
        // bundle cut short keeps a sample of each pass instead of only the earliest ones.
        auto& sampled = images["sampled"];
        if (sampled.size() == sampled_pass.size() && sampled.size() > 1) {
            const std::vector<u32> order = PresentFirstOrder(sampled_pass);
            std::vector<std::pair<std::string, std::filesystem::path>> ordered;
            ordered.reserve(sampled.size());
            for (const u32 slot : order) {
                ordered.push_back(std::move(sampled[slot]));
            }
            sampled = std::move(ordered);
        }
        add("frame/manifest.jsonl", ReadFile(frame_dir / "manifest.jsonl"), true);
        if (std::filesystem::exists(frame_dir / "shaders" / "shaders.jsonl")) {
            add("frame/shaders/shaders.jsonl", ReadFile(frame_dir / "shaders" / "shaders.jsonl"),
                true);
        }
    } else if (frame_error.empty()) {
        frame["error"] = "the frame capture wrote no manifest";
    }
    result.frame_error = frame["error"].get<std::string>();

    Common::Log::Flush();
    const auto log_path = Common::Log::FilePath();
    const auto old_log_path = PreviousLogPath();
    const auto add_log = [&](const char* name, const std::filesystem::path& path) {
        if (path.empty() || !std::filesystem::exists(path)) {
            return;
        }
        std::string note;
        if (path.filename() != "eden_log.txt" && path.filename() != "eden_log.txt.old.txt") {
            note = fmt::format("from {}", path.filename().string());
        }
        const std::string part = fmt::format("logs/{}", name);
        std::string log = RedactLog(ReadText(path));
        if (log.size() > LOG_TRIM) {
            const auto whole = ZipWriter::Prepare(part, Bytes(log), true);
            if (whole.ZipBytes() > budget / LOG_SHARE) {
                auto trimmed = TrimLog(std::move(log), LOG_TRIM);
                log = std::move(trimmed.text);
                note = trimmed.note + (note.empty() ? "" : "; " + note);
            }
        }
        if (!add(part, Bytes(log), true, std::move(note))) {
            drop(part, 1, log.size());
        }
    };
    add_log("eden_log.txt", log_path);

    const auto shader_files = [&](std::string_view folder) {
        std::vector<std::pair<std::string, std::filesystem::path>> files;
        std::error_code error;
        for (const auto& item :
             std::filesystem::directory_iterator{frame_dir / "shaders" / folder, error}) {
            files.emplace_back(fmt::format("frame/shaders/{}/{}", folder,
                                           item.path().filename().generic_string()),
                               item.path());
        }
        std::ranges::sort(files);
        return files;
    };
    add_group("native programs", shader_files("native"), true);
    add_group("pipeline keys and QMDs", shader_files("pipelines"), true);
    add_group("SPIR-V", shader_files("spirv"), true);
    add_group("frame present source", images["present"], false);
    add_group("frame pass colour targets", images["pass"], false);
    add_group("frame compute storage images", images["dispatch"], false);
    add_group("frame sampled textures", images["sampled"], false);
    add_log("eden_log.txt.old", old_log_path);

    if (!screenshot_error.empty()) {
        report["screenshot_error"] = screenshot_error;
    }
    report["description"] = std::string{description};
    report["earlier_crashes"] = std::move(crashes);
    const std::time_t dump_time = FileTime(
        Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "eden_crash.dmp");
    // Only that there is one: a dump holds raw memory with user names in it.
    report["crash_dump_on_pc"] = dump_time == 0 ? json{} : json(UtcStamp(dump_time));
    report["frame"] = std::move(frame);
    report["frame_times"] = {{"seconds", FRAME_TIME_SECONDS},
                             {"frames", frame_times.value("frames", 0)},
                             {"fps", frame_times.value("fps", 0.0)},
                             {"p99_ms", frame_times.value("p99_ms", 0.0)},
                             {"stutters", frame_times.value("stutters", 0)}};
    report["size_limit"] = limit;
    report["incomplete"] = incomplete;
    report["dropped"] = std::move(dropped);
    zip.Add(ZipWriter::Prepare("README.md", Bytes(README), true));
    report["parts"] = std::move(parts);
    // bundle.json states the zip's final size, which includes bundle.json itself.
    u64 total = zip.Size();
    for (u64 previous = 0; previous != total;) {
        previous = total;
        report["bytes"] = total;
        total = zip.Size() + ZipWriter::Prepare("bundle.json", Bytes(report.dump(2)), false).ZipBytes();
    }
    zip.Add(ZipWriter::Prepare("bundle.json", Bytes(report.dump(2)), false));
    zip.Finish();
    std::filesystem::rename(partial, result.path);
    result.bytes = std::filesystem::file_size(result.path);
    result.manifest = report;
    LOG_INFO(Debug, "Bug report written: {} ({:.1f} MiB){}", result.path.generic_string(),
             static_cast<double>(result.bytes) / MiB,
             result.frame_error.empty() ? "" : fmt::format(", no frame capture: {}", result.frame_error));
    return result;
}

} // namespace Core::Nx2Debug
