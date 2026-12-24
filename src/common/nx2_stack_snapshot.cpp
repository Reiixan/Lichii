// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Nx2Sampler::StackSnapshot outside Windows (nx2_sampler.cpp has that one, which shares the
// sampler's stack walk). Neither version here pauses a thread.

#ifndef _WIN32

#include "common/nx2_sampler.h"

#if defined(__linux__) || defined(__APPLE__)

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <sstream>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <fmt/format.h>

#include "common/common_types.h"
#include "common/demangle.h"
#include "common/nx2_activity.h"
#include "common/nx2_module_table.h"

#ifdef __linux__
#include <dirent.h>
#include <link.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#else
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#endif

namespace Nx2Sampler {
namespace {

constexpr size_t MaxFrames = 48;

/// A code address as module+offset, for llvm-symbolizer with the build's symbols, and the name of
/// the exported symbol it is in.
std::string Frame(u64 address, bool names, ModuleTable& modules) {
    std::string text = modules.Describe(address);
    Dl_info info{};
    if (names && dladdr(reinterpret_cast<const void*>(address), &info) != 0 &&
        info.dli_sname != nullptr) {
        text += ' ';
        text += Common::DemangleSymbol(info.dli_sname).substr(0, 160);
    }
    return text;
}

struct ThreadSample {
    /// What the thread was doing: its run state and the system call it is in.
    std::string state;
    std::vector<u64> frames;

    auto operator<=>(const ThreadSample&) const = default;
};

struct ThreadReport {
    std::string name;
    double cpu_ms{};
    std::map<ThreadSample, unsigned> samples;
};

std::string Print(const std::map<u64, ThreadReport>& threads, unsigned samples, double window_ms,
                  bool names, std::string_view note) {
    std::string text{note};
    ModuleTable modules;
    for (const auto& [id, thread] : threads) {
        text += fmt::format("\nthread \"{}\" id {}: {:.0f}% of a CPU\n", thread.name, id,
                            window_ms > 0 ? 100.0 * thread.cpu_ms / window_ms : 0.0);
        for (const auto& [sample, count] : thread.samples) {
            text += fmt::format("  {} of {} samples: {}\n", count, samples, sample.state);
            for (size_t i = 0; i < sample.frames.size(); ++i) {
                text += fmt::format("    #{} {}\n", i, Frame(sample.frames[i], names, modules));
            }
        }
    }
    text += modules.List();
    return text;
}

#ifdef __linux__

bool ReadMemory(u64 address, void* out, size_t size) {
    const iovec local{out, size};
    const iovec remote{reinterpret_cast<void*>(address), size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(size);
}

struct Range {
    u64 begin;
    u64 end;
};

bool Contains(const std::vector<Range>& sorted, u64 address) {
    const auto next = std::ranges::upper_bound(sorted, address, {}, &Range::begin);
    return next != sorted.begin() && address < std::prev(next)->end;
}

/// The executable segments of every loaded module, sorted.
std::vector<Range> CodeRanges() {
    std::vector<Range> ranges;
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* out) {
            for (int i = 0; i < info->dlpi_phnum; ++i) {
                const auto& header = info->dlpi_phdr[i];
                if (header.p_type == PT_LOAD && (header.p_flags & PF_X) != 0) {
                    const u64 begin = info->dlpi_addr + header.p_vaddr;
                    static_cast<std::vector<Range>*>(out)->push_back(
                        {begin, begin + header.p_memsz});
                }
            }
            return 0;
        },
        &ranges);
    std::ranges::sort(ranges, {}, &Range::begin);
    return ranges;
}

/// Every mapping, so a stack's end is known.
std::vector<Range> Mappings() {
    std::vector<Range> ranges;
    std::ifstream maps{"/proc/self/maps"};
    for (std::string line; std::getline(maps, line);) {
        Range range{};
        const char* const end = line.data() + line.size();
        const auto [dash, error] = std::from_chars(line.data(), end, range.begin, 16);
        if (error == std::errc{} && dash != end &&
            std::from_chars(dash + 1, end, range.end, 16).ec == std::errc{}) {
            ranges.push_back(range);
        }
    }
    return ranges;
}

/// Whether the instruction before the address is a call, so the address can be a return address.
bool FollowsCall(u64 address) {
#if defined(__x86_64__)
    std::array<u8, 8> code{};
    if (!ReadMemory(address - code.size(), code.data(), code.size())) {
        return false;
    }
    const auto before = [&](size_t back) { return code[code.size() - back]; };
    if (before(5) == 0xE8) {
        return true;
    }
    for (size_t length = 2; length <= 7; ++length) {
        if (before(length) != 0xFF) {
            continue;
        }
        const u8 modrm = before(length - 1);
        if (((modrm >> 3) & 7) != 2) {
            continue;
        }
        const u8 mod = modrm >> 6;
        const u8 rm = modrm & 7;
        size_t expected = 2;
        if (mod != 3) {
            expected += rm == 4 ? 1 : 0;
            expected += mod == 1 ? 1 : mod == 2 || (mod == 0 && rm == 5) ? 4 : 0;
        }
        if (expected == length) {
            return true;
        }
    }
    return false;
#elif defined(__aarch64__)
    u32 code{};
    return ReadMemory(address - 4, &code, sizeof(code)) &&
           ((code & 0xFC000000U) == 0x94000000U || (code & 0xFFFFFC1FU) == 0xD63F0000U);
#else
    return false;
#endif
}

/// The return addresses in the stack above sp: most are the thread's callers, some are left over
/// from calls that returned.
std::vector<u64> ScanStack(u64 pc, u64 sp, const std::vector<Range>& code,
                           const std::vector<Range>& mappings) {
    std::vector<u64> frames{pc};
    const auto next = std::ranges::upper_bound(mappings, sp, {}, &Range::begin);
    if (next == mappings.begin() || sp >= std::prev(next)->end) {
        return frames;
    }
    std::vector<u64> stack((std::min<u64>)(std::prev(next)->end - sp, 64 * 1024) / sizeof(u64));
    if (stack.empty() || !ReadMemory(sp, stack.data(), stack.size() * sizeof(u64))) {
        return frames;
    }
    for (const u64 word : stack) {
        if (Contains(code, word) && FollowsCall(word)) {
            frames.push_back(word);
            if (frames.size() == MaxFrames) {
                break;
            }
        }
    }
    return frames;
}

std::string ReadLine(const std::string& path) {
    std::ifstream file{path};
    std::string line;
    std::getline(file, line);
    return line;
}

std::string SyscallName(long number, u64 argument) {
    switch (number) {
    case SYS_futex:
        return fmt::format("futex {:#x}", argument);
#ifdef SYS_poll
    case SYS_poll:
#endif
    case SYS_ppoll:
        return "poll";
#ifdef SYS_epoll_wait
    case SYS_epoll_wait:
#endif
    case SYS_epoll_pwait:
        return "epoll";
#ifdef SYS_select
    case SYS_select:
#endif
    case SYS_pselect6:
        return "select";
    case SYS_nanosleep:
    case SYS_clock_nanosleep:
        return "sleep";
    case SYS_read:
        return "read";
    case SYS_pread64:
        return "pread";
    case SYS_write:
        return "write";
    case SYS_fsync:
        return "fsync";
    case SYS_recvmsg:
    case SYS_recvfrom:
        return "receive";
    case SYS_ioctl: {
        // Which device: the GPU driver's waits are ioctls. Only device paths, which name no user.
        std::array<char, 128> target{};
        const auto length = readlink(fmt::format("/proc/self/fd/{}", argument).c_str(),
                                     target.data(), target.size() - 1);
        const std::string_view path{target.data(), length > 0 ? static_cast<size_t>(length) : 0};
        return path.starts_with("/dev/") ? fmt::format("ioctl {}", path) : "ioctl";
    }
    default:
        return fmt::format("system call {}", number);
    }
}

struct Stat {
    char state{'?'};
    u64 ticks{};
};

Stat ReadStat(const std::string& task) {
    const std::string line = ReadLine(task + "/stat");
    const size_t name_end = line.rfind(')');
    if (name_end == std::string::npos) {
        return {};
    }
    std::istringstream fields{line.substr(name_end + 1)};
    Stat stat;
    fields >> stat.state;
    std::string skipped;
    for (int i = 0; i < 10; ++i) {
        fields >> skipped;
    }
    u64 user{};
    u64 kernel{};
    fields >> user >> kernel;
    stat.ticks = user + kernel;
    return stat;
}

ThreadSample SampleThread(const std::string& task, const std::vector<Range>& code,
                          const std::vector<Range>& mappings) {
    ThreadSample sample;
    std::istringstream fields{ReadLine(task + "/syscall")};
    std::string first;
    fields >> first;
    long number = -1;
    std::from_chars(first.data(), first.data() + first.size(), number);
    if (first.empty() || first == "running") {
        sample.state = first.empty() ? "unknown" : "running";
        return sample;
    }
    std::vector<u64> values;
    for (std::string field; fields >> field;) {
        values.push_back(std::strtoull(field.c_str(), nullptr, 16));
    }
    if (values.size() < 2) {
        sample.state = "unknown";
        return sample;
    }
    sample.state =
        number < 0 ? "stopped outside a system call" : "in " + SyscallName(number, values.front());
    sample.frames = ScanStack(values[values.size() - 1], values[values.size() - 2], code, mappings);
    return sample;
}

std::vector<int> ThreadIds() {
    std::vector<int> ids;
    DIR* const directory = opendir("/proc/self/task");
    if (directory == nullptr) {
        return ids;
    }
    while (const dirent* const entry = readdir(directory)) {
        int id{};
        const char* const end = entry->d_name + std::strlen(entry->d_name);
        if (std::from_chars(entry->d_name, end, id).ptr == end) {
            ids.push_back(id);
        }
    }
    closedir(directory);
    return ids;
}

std::map<u64, ThreadReport> Collect(unsigned samples, unsigned interval_ms) {
    std::map<u64, ThreadReport> threads;
    std::map<u64, u64> first_ticks;
    const std::vector<Range> code = CodeRanges();
    const std::vector<int> ids = ThreadIds();
    const double tick_ms = 1000.0 / static_cast<double>(sysconf(_SC_CLK_TCK));
    for (unsigned round = 0; round < samples; ++round) {
        if (round != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{interval_ms});
        }
        const std::vector<Range> mappings = Mappings();
        for (const int id : ids) {
            const u64 key = static_cast<u64>(id);
            const std::string task = fmt::format("/proc/self/task/{}", id);
            if (key == Common::Nx2Activity::CurrentThreadId()) {
                continue;
            }
            const Stat stat = ReadStat(task);
            if (stat.state == '?') {
                continue;
            }
            ThreadReport& thread = threads[key];
            if (round == 0) {
                thread.name = ReadLine(task + "/comm");
                first_ticks[key] = stat.ticks;
            }
            thread.cpu_ms = static_cast<double>(stat.ticks - first_ticks[key]) * tick_ms;
            ThreadSample sample = SampleThread(task, code, mappings);
            if (stat.state == 'D') {
                sample.state += " (uninterruptible)";
            }
            ++thread.samples[std::move(sample)];
        }
    }
    return threads;
}

constexpr std::string_view Note =
    "Host threads. Frames are return addresses found on the stack without pausing the thread: the "
    "first is where it is, a few of the rest can be left over from earlier calls. A running thread "
    "has no frames.\n";

#else

bool ReadMemory(u64 address, void* out, size_t size) {
    mach_vm_size_t read{};
    return mach_vm_read_overwrite(mach_task_self(), address, size,
                                  reinterpret_cast<mach_vm_address_t>(out),
                                  &read) == KERN_SUCCESS &&
           read == size;
}

std::string_view RunState(integer_t state) {
    switch (state) {
    case TH_STATE_RUNNING:
        return "running";
    case TH_STATE_STOPPED:
        return "stopped";
    case TH_STATE_WAITING:
        return "waiting";
    case TH_STATE_UNINTERRUPTIBLE:
        return "waiting (uninterruptible)";
    case TH_STATE_HALTED:
        return "halted";
    default:
        return "unknown";
    }
}

std::vector<u64> WalkFrames(thread_act_t thread) {
#if defined(__aarch64__)
    arm_thread_state64_t state{};
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(thread, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state),
                         &count) != KERN_SUCCESS) {
        return {};
    }
    u64 frame = arm_thread_state64_get_fp(state);
    std::vector<u64> frames{arm_thread_state64_get_pc(state)};
    frames.push_back(arm_thread_state64_get_lr(state));
#else
    x86_thread_state64_t state{};
    mach_msg_type_number_t count = x86_THREAD_STATE64_COUNT;
    if (thread_get_state(thread, x86_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state),
                         &count) != KERN_SUCCESS) {
        return {};
    }
    u64 frame = state.__rbp;
    std::vector<u64> frames{state.__rip};
#endif
    std::array<u64, 2> record{};
    while (frames.size() < MaxFrames && frame != 0 && frame % 8 == 0 &&
           ReadMemory(frame, record.data(), sizeof(record)) && record[1] != 0) {
        // Drops the pointer authentication bits a system library's return address may carry.
        frames.push_back(record[1] & 0x7FFF'FFFF'FFFFULL);
        if (record[0] <= frame) {
            break;
        }
        frame = record[0];
    }
    return frames;
}

std::map<u64, ThreadReport> Collect(unsigned samples, unsigned interval_ms) {
    std::map<u64, ThreadReport> threads;
    std::map<u64, double> first_cpu;
    for (unsigned round = 0; round < samples; ++round) {
        if (round != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{interval_ms});
        }
        thread_act_array_t list{};
        mach_msg_type_number_t list_count{};
        if (task_threads(mach_task_self(), &list, &list_count) != KERN_SUCCESS) {
            break;
        }
        for (mach_msg_type_number_t i = 0; i < list_count; ++i) {
            thread_identifier_info_data_t identity{};
            thread_basic_info_data_t basic{};
            mach_msg_type_number_t identity_count = THREAD_IDENTIFIER_INFO_COUNT;
            mach_msg_type_number_t basic_count = THREAD_BASIC_INFO_COUNT;
            if (thread_info(list[i], THREAD_IDENTIFIER_INFO,
                            reinterpret_cast<thread_info_t>(&identity),
                            &identity_count) == KERN_SUCCESS &&
                thread_info(list[i], THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&basic),
                            &basic_count) == KERN_SUCCESS &&
                identity.thread_id != Common::Nx2Activity::CurrentThreadId()) {
                ThreadReport& thread = threads[identity.thread_id];
                const auto ms = [](const time_value_t& time) {
                    return time.seconds * 1000.0 + time.microseconds / 1000.0;
                };
                const double cpu = ms(basic.user_time) + ms(basic.system_time);
                if (thread.samples.empty()) {
                    std::array<char, 128> name{};
                    if (const pthread_t handle = pthread_from_mach_thread_np(list[i]);
                        handle != nullptr) {
                        pthread_getname_np(handle, name.data(), name.size());
                    }
                    thread.name = name.data();
                    first_cpu[identity.thread_id] = cpu;
                }
                thread.cpu_ms = cpu - first_cpu[identity.thread_id];
                ++thread.samples[{std::string{RunState(basic.run_state)}, WalkFrames(list[i])}];
            }
            mach_port_deallocate(mach_task_self(), list[i]);
        }
        vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list),
                      list_count * sizeof(thread_act_t));
    }
    return threads;
}

constexpr std::string_view Note =
    "Host threads, read without pausing them: the stack of a thread that was running can be "
    "wrong.\n";

#endif

} // Anonymous namespace

std::string StackSnapshot(unsigned samples, unsigned interval_ms,
                          const std::function<void(const std::string&)>& unnamed) {
    const auto threads = Collect(samples, interval_ms);
    const double window_ms = static_cast<double>((samples - 1) * interval_ms);
    if (unnamed) {
        unnamed(Print(threads, samples, window_ms, false, Note));
    }
    return Print(threads, samples, window_ms, true, Note);
}

} // namespace Nx2Sampler

#else

namespace Nx2Sampler {
std::string StackSnapshot(unsigned, unsigned, const std::function<void(const std::string&)>&) {
    return "Host thread stacks are not supported on this system.\n";
}
} // namespace Nx2Sampler

#endif

#endif // _WIN32
