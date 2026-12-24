// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/nx2_module_table.h"
#include "common/nx2_sampler.h"
#include "common/jit_symbols.h"

#ifdef _WIN32

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <windows.h>
#include <tlhelp32.h>
#include <dbghelp.h>

namespace Nx2Sampler {
namespace {

constexpr size_t MaxDepth = 40;

// DbgHelp is single-threaded: the debug server's `sample`, EDEN_NX2_SAMPLE and StackSnapshot can
// report at the same time.
std::mutex g_dbghelp_mutex;

struct Sample {
    unsigned thread;
    unsigned depth;
    bool faulted; ///< the walk stopped at an access violation
    std::array<DWORD64, MaxDepth> frames;
};

struct Target {
    HANDLE handle;
    DWORD id;
    std::string name;
    const NT_TIB* tib; ///< the thread's stack bounds, null if unknown
};

const NT_TIB* ThreadTib(HANDLE handle) {
    struct BasicInformation {
        LONG exit_status;
        PVOID teb;
        HANDLE client_id[2];
        KAFFINITY affinity;
        LONG priority;
        LONG base_priority;
    };
    using QueryFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<QueryFn>(
        GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread"));
    BasicInformation info{};
    if (query == nullptr || query(handle, 0, &info, sizeof(info), nullptr) < 0) {
        return nullptr;
    }
    // The TEB starts with the NT_TIB.
    return static_cast<const NT_TIB*>(info.teb);
}

double EnvSeconds(const char* name, double fallback) {
    const char* text = std::getenv(name);
    return text != nullptr ? std::strtod(text, nullptr) : fallback;
}

std::vector<std::string> SplitNames(const char* text) {
    std::vector<std::string> names;
    std::string current;
    for (const char* c = text; *c != '\0'; ++c) {
        if (*c == ',') {
            names.push_back(current);
            current.clear();
        } else {
            current += *c;
        }
    }
    if (!current.empty()) {
        names.push_back(current);
    }
    return names;
}

bool Matches(const std::string& thread_name, const std::vector<std::string>& patterns) {
    for (const auto& pattern : patterns) {
        if (!pattern.empty() && pattern.back() == '*') {
            if (thread_name.compare(0, pattern.size() - 1, pattern, 0, pattern.size() - 1) == 0) {
                return true;
            }
        } else if (thread_name == pattern) {
            return true;
        }
    }
    return false;
}

std::vector<Target> FindThreads(const std::vector<std::string>& patterns) {
    using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    const auto get_description = reinterpret_cast<GetThreadDescriptionFn>(
        GetProcAddress(GetModuleHandleA("KernelBase.dll"), "GetThreadDescription"));
    std::vector<Target> targets;
    if (get_description == nullptr) {
        return targets;
    }
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return targets;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    const DWORD self = GetCurrentThreadId();
    for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == self) {
            continue;
        }
        const HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                             THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION,
                                         FALSE, entry.th32ThreadID);
        if (handle == nullptr) {
            continue;
        }
        PWSTR wide{};
        std::string name;
        if (SUCCEEDED(get_description(handle, &wide)) && wide != nullptr) {
            char buffer[256]{};
            WideCharToMultiByte(CP_UTF8, 0, wide, -1, buffer, sizeof(buffer) - 1, nullptr,
                                nullptr);
            name = buffer;
            LocalFree(wide);
        }
        if (Matches(name, patterns)) {
            targets.push_back({handle, entry.th32ThreadID, name, ThreadTib(handle)});
        } else {
            CloseHandle(handle);
        }
    }
    CloseHandle(snapshot);
    return targets;
}

// One unwind step. RtlVirtualUnwind reads saved registers through the frame's own registers, and
// on a guest core those can hold guest values (JIT code uses them all): it then read address 0x36
// and the access violation ended the process (Ocarina of Time, sampling CPUCore_* while a save
// loaded). False when the step faults, which ends the walk. In a function of its own: __try
// does not go with objects that have destructors.
__declspec(noinline) bool UnwindStep(DWORD64 image_base, PRUNTIME_FUNCTION function, CONTEXT& context) {
    __try {
        PVOID handler_data{};
        DWORD64 establisher_frame{};
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, function, &context,
                         &handler_data, &establisher_frame, nullptr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

/// The address range of every loaded module, sorted.
using Modules = std::vector<std::pair<DWORD64, DWORD64>>;

Modules LoadedModules() {
    Modules modules;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return modules;
    }
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = Module32FirstW(snapshot, &entry); ok; ok = Module32NextW(snapshot, &entry)) {
        const auto begin = reinterpret_cast<DWORD64>(entry.modBaseAddr);
        modules.emplace_back(begin, begin + entry.modBaseSize);
    }
    CloseHandle(snapshot);
    std::sort(modules.begin(), modules.end());
    return modules;
}

bool InModule(const Modules& modules, DWORD64 address) {
    const auto next = std::upper_bound(modules.begin(), modules.end(),
                                       std::pair{address, ~DWORD64{0}});
    return next != modules.begin() && address < std::prev(next)->second;
}

// Walks a suspended thread's stack from its context. Nothing here may allocate: the thread
// could be paused holding the heap lock. A wrong unwind step (code with missing or wrong unwind
// data) leaves a garbage stack pointer: reading through it crashed the process, so the walk
// stops once the stack pointer leaves the thread's stack.
void Walk(CONTEXT context, std::array<DWORD64, MaxDepth>& frames, const NT_TIB* tib,
          const Modules& modules, unsigned& depth) {
    if (tib == nullptr) {
        return;
    }
    const auto on_stack = [tib](DWORD64 rsp) {
        return rsp >= reinterpret_cast<DWORD64>(tib->StackLimit) &&
               rsp + 8 <= reinterpret_cast<DWORD64>(tib->StackBase) && (rsp & 7) == 0;
    };
    while (depth < MaxDepth && context.Rip != 0 && on_stack(context.Rsp)) {
        frames[depth++] = context.Rip;
        // Generated code ends the walk. The JIT's unwind data describes its entry prologue only,
        // so unwinding from inside a block restores guest values as registers, and the next
        // frame that reads its stack through a frame pointer crashed the process.
        if (!InModule(modules, context.Rip)) {
            break;
        }
        DWORD64 image_base{};
        const PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
        if (function == nullptr) {
            // A leaf function (no unwind data): its return address is on top of the stack.
            if (depth != 1) {
                break;
            }
            context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
            context.Rsp += 8;
            continue;
        }
        if (!UnwindStep(image_base, function, context)) {
            break;
        }
    }
}

// RtlVirtualUnwind also reads through the frame register, which the stack check above doesn't
// cover: a thread paused in a fiber switch with Rbp 0 made it read address 0, and the access
// violation took the process down (EDEN_NX2_SAMPLE=CPUCore_*). Such a walk keeps the frames it
// found.
unsigned GuardedWalk(const CONTEXT& context, std::array<DWORD64, MaxDepth>& frames,
                     const NT_TIB* tib, const Modules& modules, bool& faulted) {
    unsigned depth = 0;
    faulted = false;
#ifdef _MSC_VER
    __try {
        Walk(context, frames, tib, modules, depth);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                        GetExceptionCode() == EXCEPTION_GUARD_PAGE ||
                        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        faulted = true;
    }
#else
    Walk(context, frames, tib, modules, depth);
#endif
    return depth;
}

struct Symbolizer {
    using SymInitializeFn = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
    using SymSetOptionsFn = DWORD(WINAPI*)(DWORD);
    using SymFromAddrFn = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
    using SymRefreshModuleListFn = BOOL(WINAPI*)(HANDLE);

    Symbolizer() {
        // SymInitialize fails once the process is initialized, which left every report after
        // the first without names. Initialize once and pick up modules loaded since then.
        static const auto functions = [] {
            std::pair<SymFromAddrFn, SymRefreshModuleListFn> result{};
            const HMODULE dbghelp = LoadLibraryA("dbghelp.dll");
            if (dbghelp == nullptr) {
                return result;
            }
            const auto set_options =
                reinterpret_cast<SymSetOptionsFn>(GetProcAddress(dbghelp, "SymSetOptions"));
            const auto initialize =
                reinterpret_cast<SymInitializeFn>(GetProcAddress(dbghelp, "SymInitialize"));
            const auto symbol =
                reinterpret_cast<SymFromAddrFn>(GetProcAddress(dbghelp, "SymFromAddr"));
            if (set_options == nullptr || initialize == nullptr || symbol == nullptr) {
                return result;
            }
            set_options(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            if (initialize(GetCurrentProcess(), nullptr, TRUE)) {
                result = {symbol, reinterpret_cast<SymRefreshModuleListFn>(
                                      GetProcAddress(dbghelp, "SymRefreshModuleList"))};
            }
            return result;
        }();
        from_address = functions.first;
        refresh_modules = functions.second;
    }

    /// Picks up modules loaded since the last report; names that fell back to "module!?" get
    /// another try.
    void Refresh() {
        if (refresh_modules != nullptr) {
            refresh_modules(GetCurrentProcess());
        }
        std::erase_if(cache, [](const auto& entry) { return entry.second.ends_with("!?"); });
    }

    // By value: a JIT name is not cached, and two names may be looked up in one expression.
    std::string Name(DWORD64 address) {
        const auto [it, is_new] = cache.try_emplace(address);
        if (!is_new) {
            return it->second;
        }
        if (from_address != nullptr) {
            alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 1024]{};
            auto* const symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 1024;
            DWORD64 displacement{};
            if (from_address(GetCurrentProcess(), address, &displacement, symbol)) {
                it->second.assign(symbol->Name, std::min<size_t>(symbol->NameLen, 160));
                return it->second;
            }
        }
        HMODULE module{};
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(address), &module)) {
            char path[MAX_PATH] = "?";
            GetModuleFileNameA(module, path, sizeof(path));
            const char* base = std::strrchr(path, '\\');
            it->second = std::string{base != nullptr ? base + 1 : path} + "!?";
        } else {
            // JIT code is reused for other blocks after a cache clear, and a block may be
            // registered after this report: don't keep a JIT name or the "(jit)" fallback.
            cache.erase(it);
            if (auto block = Common::JitSymbols::Lookup(reinterpret_cast<const void*>(address))) {
                return std::move(*block);
            }
            return "(jit)";
        }
        return it->second;
    }

    SymFromAddrFn from_address{};
    SymRefreshModuleListFn refresh_modules{};
    std::unordered_map<DWORD64, std::string> cache;
};

std::string Report(const std::vector<Target>& targets, const std::vector<Sample>& samples,
                   const char* path) {
    // SymInitialize fails on a second call without SymCleanup, so keep one symbolizer.
    static Symbolizer symbolizer;
    symbolizer.Refresh();
    std::string text;
    for (unsigned thread = 0; thread < targets.size(); ++thread) {
        std::map<std::string, unsigned> self;
        std::map<std::string, unsigned> inclusive;
        std::map<std::string, unsigned> self_caller;
        unsigned total = 0;
        unsigned faulted = 0;
        unsigned empty = 0;
        for (const Sample& sample : samples) {
            if (sample.thread != thread) {
                continue;
            }
            faulted += sample.faulted ? 1 : 0;
            if (sample.depth == 0) {
                ++empty;
                continue;
            }
            ++total;
            const std::string& top = symbolizer.Name(sample.frames[0]);
            ++self[top];
            if (sample.depth > 1) {
                ++self_caller[top + "  <-  " + symbolizer.Name(sample.frames[1])];
            }
            std::set<std::string> seen;
            for (unsigned i = 0; i < sample.depth; ++i) {
                const std::string& name = symbolizer.Name(sample.frames[i]);
                if (seen.insert(name).second) {
                    ++inclusive[name];
                }
            }
        }
        const auto print = [&](const char* title, const std::map<std::string, unsigned>& counts,
                               size_t limit) {
            std::vector<std::pair<unsigned, std::string>> sorted;
            for (const auto& [name, count] : counts) {
                sorted.emplace_back(count, name);
            }
            std::sort(sorted.rbegin(), sorted.rend());
            text += fmt::format("-- {}\n", title);
            for (size_t i = 0; i < (std::min)(limit, sorted.size()); ++i) {
                text += fmt::format("{:6} {:5.1f}% {}\n", sorted[i].first,
                             100.0 * sorted[i].first / (std::max)(total, 1U),
                             sorted[i].second.c_str());
            }
        };
        text += fmt::format("=== thread \"{}\": {} samples ({} without a stack, {} walks stopped "
                            "by a fault)\n",
                            targets[thread].name, total + empty, empty, faulted);
        print("self (where the thread is)", self, 60);
        // The hottest instructions as module offsets, for llvm-symbolizer --relative-address
        // (which line of a function, inlined code included).
        std::map<DWORD64, unsigned> addresses;
        for (const Sample& sample : samples) {
            if (sample.thread == thread && sample.depth != 0) {
                ++addresses[sample.frames[0]];
            }
        }
        std::vector<std::pair<unsigned, DWORD64>> hot;
        for (const auto& [address, count] : addresses) {
            hot.emplace_back(count, address);
        }
        std::sort(hot.rbegin(), hot.rend());
        text += "-- self by instruction (module+offset)\n";
        for (size_t i = 0; i < (std::min<size_t>)(hot.size(), 60); ++i) {
            const DWORD64 address = hot[i].second;
            HMODULE module{};
            char module_path[MAX_PATH] = "?";
            DWORD64 offset = address;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(address), &module)) {
                GetModuleFileNameA(module, module_path, sizeof(module_path));
                offset = address - reinterpret_cast<DWORD64>(module);
            }
            const char* base = std::strrchr(module_path, '\\');
            text += fmt::format("{:6} {}+{:#x} {}\n", hot[i].first, base != nullptr ? base + 1 : module_path,
                                offset, symbolizer.Name(address));
        }
        print("self <- caller", self_caller, 50);
        print("inclusive (on the stack)", inclusive, 90);
        text += "\n";
    }
    if (std::FILE* const file = std::fopen(path, "w")) {
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
    }

    // <out>.folded: every distinct stack with its count, root first ("thread;a;b;c count").
    std::map<std::string, unsigned> folded;
    for (const Sample& sample : samples) {
        std::string line = targets[sample.thread].name;
        for (unsigned i = sample.depth; i-- > 0;) {
            line += ';';
            line += symbolizer.Name(sample.frames[i]);
        }
        ++folded[line];
    }
    if (std::FILE* const out = std::fopen((std::string{path} + ".folded").c_str(), "w")) {
        for (const auto& [line, count] : folded) {
            std::fprintf(out, "%s %u\n", line.c_str(), count);
        }
        std::fclose(out);
    }
    return text;
}

std::string SampleThreads(const std::vector<std::string>& patterns, double seconds,
                          const std::string& out) {
    const std::vector<Target> targets = FindThreads(patterns);
    std::fprintf(stderr, "nx2 sampler: %zu threads match, sampling %.0f s\n", targets.size(),
                 seconds);
    if (targets.empty()) {
        return "no thread matches";
    }
    const Modules modules = LoadedModules();
    std::vector<Sample> samples;
    samples.reserve(static_cast<size_t>(seconds * 1100.0) * targets.size() + 16);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < deadline &&
           samples.size() + targets.size() <= samples.capacity()) {
        for (unsigned i = 0; i < targets.size(); ++i) {
            const HANDLE handle = targets[i].handle;
            if (SuspendThread(handle) == static_cast<DWORD>(-1)) {
                continue;
            }
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(handle, &context)) {
                Sample& sample = samples.emplace_back();
                sample.thread = i;
                sample.depth = GuardedWalk(context, sample.frames, targets[i].tib, modules,
                                           sample.faulted);
            }
            ResumeThread(handle);
        }
        Sleep(1);
    }
    std::unique_lock report_lock{g_dbghelp_mutex};
    std::string text = Report(targets, samples, out.c_str());
    report_lock.unlock();
    std::fprintf(stderr, "nx2 sampler: %zu samples written to %s\n", samples.size(), out.c_str());
    for (const auto& target : targets) {
        CloseHandle(target.handle);
    }
    return text;
}

/// A code address as module+offset, for llvm-symbolizer, and its name when one is wanted.
std::string DescribeFrame(DWORD64 address, Symbolizer* symbolizer, ModuleTable& modules) {
    std::string text = modules.Describe(address);
    if (symbolizer != nullptr) {
        if (const std::string name = symbolizer->Name(address); !name.ends_with("!?")) {
            text += ' ' + name;
        }
    }
    return text;
}

double ThreadCpuMs(HANDLE handle) {
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (!GetThreadTimes(handle, &created, &exited, &kernel, &user)) {
        return 0.0;
    }
    const auto ms = [](const FILETIME& time) {
        return static_cast<double>((ULONGLONG{time.dwHighDateTime} << 32) | time.dwLowDateTime) /
               10'000.0;
    };
    return ms(kernel) + ms(user);
}

std::string SnapshotThreads(unsigned samples, unsigned interval_ms,
                            const std::function<void(const std::string&)>& unnamed) {
    const std::vector<Target> targets = FindThreads({"*"});
    const Modules modules = LoadedModules();
    std::vector<Sample> taken;
    taken.reserve(static_cast<size_t>(samples) * targets.size());
    std::vector<double> cpu_ms;
    for (const Target& target : targets) {
        cpu_ms.push_back(ThreadCpuMs(target.handle));
    }
    for (unsigned round = 0; round < samples; ++round) {
        if (round != 0) {
            Sleep(interval_ms);
        }
        for (unsigned i = 0; i < targets.size(); ++i) {
            const HANDLE handle = targets[i].handle;
            if (SuspendThread(handle) == static_cast<DWORD>(-1)) {
                continue;
            }
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            const bool read = GetThreadContext(handle, &context) != 0;
            Sample& sample = taken.emplace_back();
            sample.thread = i;
#ifdef _MSC_VER
            // Walked once it runs again: unwinding takes the module list's lock, which the paused
            // thread could hold. A blocked thread's stack stays put, and a fault in a moving one's
            // ends that walk.
            ResumeThread(handle);
#endif
            sample.depth = read ? GuardedWalk(context, sample.frames, targets[i].tib, modules,
                                              sample.faulted)
                                : 0;
#ifndef _MSC_VER
            ResumeThread(handle);
#endif
        }
    }
    const double window_ms = static_cast<double>((samples - 1) * interval_ms);
    for (size_t i = 0; i < targets.size(); ++i) {
        cpu_ms[i] = ThreadCpuMs(targets[i].handle) - cpu_ms[i];
        CloseHandle(targets[i].handle);
    }
    const auto print = [&](Symbolizer* symbolizer) {
        std::string text = "Host threads. The stack of a thread that was running can be wrong.\n";
        ModuleTable table;
        for (unsigned thread = 0; thread < targets.size(); ++thread) {
            std::map<std::vector<DWORD64>, unsigned> stacks;
            for (const Sample& sample : taken) {
                if (sample.thread == thread) {
                    ++stacks[{sample.frames.begin(), sample.frames.begin() + sample.depth}];
                }
            }
            text += fmt::format("\nthread \"{}\" id {}: {:.0f}% of a CPU\n", targets[thread].name,
                                targets[thread].id,
                                window_ms > 0 ? 100.0 * cpu_ms[thread] / window_ms : 0.0);
            for (const auto& [frames, count] : stacks) {
                text += fmt::format("  {} of {} samples:\n", count, samples);
                for (size_t i = 0; i < frames.size(); ++i) {
                    text += fmt::format("    #{} {}\n", i, DescribeFrame(frames[i], symbolizer, table));
                }
            }
        }
        text += table.List();
        return text;
    };
    if (unnamed) {
        unnamed(print(nullptr));
    }
    std::scoped_lock report_lock{g_dbghelp_mutex};
    static Symbolizer symbolizer;
    symbolizer.Refresh();
    return print(&symbolizer);
}

} // Anonymous namespace

// EDEN_NX2_SAMPLE_SLOW_MS: samples the threads all the time but keeps only the samples taken
// during frames that took at least `slow_ms`, so short hitches (100-500 ms at Ocarina's zone
// changes, mostly on the guest cores) are profiled and the smooth frames around them are not.
void SampleSlowFrames(const std::vector<std::string>& patterns, double slow_ms,
                      const std::string& out) {
    constexpr unsigned long long ArmFrames = 600;
    constexpr size_t MaxKept = 200000;
    constexpr unsigned ReportEvery = 8;
    while (g_frames.load(std::memory_order_relaxed) < ArmFrames) {
        std::this_thread::sleep_for(std::chrono::milliseconds{250});
    }
    const std::vector<Target> targets = FindThreads(patterns);
    std::fprintf(stderr, "nx2 sampler: %zu threads match, sampling frames over %.0f ms\n",
                 targets.size(), slow_ms);
    if (targets.empty()) {
        return;
    }
    const Modules modules = LoadedModules();
    const long long slow_ns = static_cast<long long>(slow_ms * 1e6);
    std::deque<std::pair<long long, struct Sample>> recent;
    std::vector<struct Sample> kept;
    kept.reserve(MaxKept);
    unsigned long long seen_frames = g_frames.load(std::memory_order_relaxed);
    long long frame_start = g_last_frame_ns.load(std::memory_order_relaxed);
    unsigned slow_frames = 0;
    unsigned reported = 0;
    std::FILE* const frames_file = std::fopen((out + ".frames.txt").c_str(), "w");
    while (kept.size() + recent.size() < MaxKept) {
        const long long now = NowNs();
        for (unsigned i = 0; i < targets.size(); ++i) {
            const HANDLE handle = targets[i].handle;
            if (SuspendThread(handle) == static_cast<DWORD>(-1)) {
                continue;
            }
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(handle, &context)) {
                auto& [ns, sample] = recent.emplace_back();
                ns = now;
                sample.thread = i;
                sample.depth = GuardedWalk(context, sample.frames, targets[i].tib, modules,
                                           sample.faulted);
            }
            ResumeThread(handle);
        }
        const unsigned long long frames = g_frames.load(std::memory_order_relaxed);
        if (frames != seen_frames) {
            const long long frame_end = g_last_frame_ns.load(std::memory_order_relaxed);
            const long long length = frame_end - frame_start;
            if (length >= slow_ns) {
                size_t taken = 0;
                for (const auto& [ns, sample] : recent) {
                    if (ns >= frame_start && ns <= frame_end) {
                        kept.push_back(sample);
                        ++taken;
                    }
                }
                ++slow_frames;
                if (frames_file != nullptr) {
                    std::fprintf(frames_file, "frame %llu ms=%.1f samples=%zu\n", frames,
                                 static_cast<double>(length) / 1e6, taken);
                    std::fflush(frames_file);
                }
            }
            seen_frames = frames;
            frame_start = frame_end;
            while (!recent.empty() && recent.front().first < frame_start) {
                recent.pop_front();
            }
            if (slow_frames >= reported + ReportEvery) {
                reported = slow_frames;
                static std::mutex report_mutex;
                std::scoped_lock report_lock{report_mutex};
                Report(targets, kept, out.c_str());
            }
        }
        // A frame that never ends (a loading screen) keeps at most ~10 s of samples.
        while (recent.size() > 10000 * targets.size()) {
            recent.pop_front();
        }
        Sleep(1);
    }
    if (frames_file != nullptr) {
        std::fclose(frames_file);
    }
    std::fprintf(stderr, "nx2 sampler: slow-frame sampling stopped (%zu samples kept)\n",
                 kept.size());
}

std::string Sample(const char* names, double seconds, const std::string& out) {
    return SampleThreads(SplitNames(names), seconds, out);
}

std::string StackSnapshot(unsigned samples, unsigned interval_ms,
                          const std::function<void(const std::string&)>& unnamed) {
    return SnapshotThreads(samples, interval_ms, unnamed);
}

void StartFromEnvironment() {
    const char* names = std::getenv("EDEN_NX2_SAMPLE");
    const double stall = EnvSeconds("EDEN_NX2_SAMPLE_STALL", 0.0);
    const double slow_ms = EnvSeconds("EDEN_NX2_SAMPLE_SLOW_MS", 0.0);
    const bool has_names = names != nullptr && *names != '\0';
    if (!has_names && stall <= 0.0 && slow_ms <= 0.0) {
        return;
    }
    const char* out = std::getenv("EDEN_NX2_SAMPLE_OUT");
    if (slow_ms > 0.0) {
        std::thread{[patterns = SplitNames(has_names ? names : "CPUCore_*"), slow_ms,
                     out = std::string{out != nullptr ? out : "nx2_samples.txt"}] {
            SampleSlowFrames(patterns, slow_ms, out + ".slow.txt");
        }}.detach();
        return;
    }
    if (stall > 0.0) {
        std::thread{[patterns = SplitNames(has_names ? names : "CPUCore_*"), stall,
                     seconds = EnvSeconds("EDEN_NX2_SAMPLE_SECONDS", 20.0),
                     out = std::string{out != nullptr ? out : "nx2_samples.txt"}] {
            constexpr unsigned long long ArmFrames = 600;
            constexpr unsigned MaxReports = 8;
            const auto pause = std::chrono::milliseconds{250};
            const auto stall_ns = static_cast<long long>(stall * 1e9);
            for (unsigned report = 1; report <= MaxReports;) {
                std::this_thread::sleep_for(pause);
                const unsigned long long frames = g_frames.load(std::memory_order_relaxed);
                if (frames < ArmFrames ||
                    NowNs() - g_last_frame_ns.load(std::memory_order_relaxed) < stall_ns) {
                    continue;
                }
                SampleThreads(patterns, seconds, fmt::format("{}.stall{}.txt", out, report));
                ++report;
                // The next report is for the next stall: wait for a frame first.
                while (g_frames.load(std::memory_order_relaxed) == frames) {
                    std::this_thread::sleep_for(pause);
                }
            }
        }}.detach();
        return;
    }
    std::thread{[patterns = SplitNames(names), start = EnvSeconds("EDEN_NX2_SAMPLE_START", 60.0),
                 seconds = EnvSeconds("EDEN_NX2_SAMPLE_SECONDS", 30.0),
                 out = std::string{out != nullptr ? out : "nx2_samples.txt"}] {
        std::this_thread::sleep_for(std::chrono::duration<double>(start));
        SampleThreads(patterns, seconds, out);
    }}.detach();
}

} // namespace Nx2Sampler

#else

namespace Nx2Sampler {
void StartFromEnvironment() {}
std::string Sample(const char*, double, const std::string&) {
    return "the sampler is Windows only";
}
} // namespace Nx2Sampler

#endif
