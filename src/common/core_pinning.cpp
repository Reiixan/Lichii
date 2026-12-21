// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <charconv>

#include "common/core_pinning.h"

namespace Common {

GpuThreadPinning PlanGpuThreadPinning(std::span<const LogicalProcessor> processors) {
    GpuThreadPinning plan;
    if (processors.empty()) {
        return plan;
    }
    const u8 fastest =
        std::ranges::max(processors, {}, &LogicalProcessor::efficiency_class).efficiency_class;
    std::vector<u32> cores;
    for (const LogicalProcessor& processor : processors) {
        if (processor.efficiency_class == fastest) {
            cores.push_back(processor.core);
        }
    }
    std::ranges::sort(cores);
    cores.erase(std::unique(cores.begin(), cores.end()), cores.end());
    plan.performance_cores = cores.size();
    plan.domain_cores = cores.size();
    if (cores.size() == CoresForGpuBackCorePinning) {
        // Only on a CPU of one class whose every core has two SMT siblings: the back's speed comes
        // from its sibling staying idle, which a 4-thread CPU cannot afford.
        const bool uniform = std::ranges::all_of(processors, [fastest](const auto& processor) {
            return processor.efficiency_class == fastest;
        });
        const bool smt = std::ranges::all_of(cores, [&processors](u32 core) {
            return std::ranges::count(processors, core, &LogicalProcessor::core) == 2;
        });
        if (!uniform || !smt) {
            return plan;
        }
        const u32 back_core = cores[1];
        for (const LogicalProcessor& processor : processors) {
            if (processor.core == back_core) {
                plan.back.push_back(processor.id);
            } else {
                plan.front.push_back(processor.id);
                plan.render.push_back(processor.id);
                plan.guest.push_back(processor.id);
            }
        }
        plan.back_core_reserved = true;
        return plan;
    }
    if (cores.size() < MinCoresForGpuThreadPinning) {
        return plan;
    }

    // On multi-CCD CPUs (e.g. dual-CCD Ryzen 9 7950X / 9950X), keep GPU front, GPU back,
    // GPU render, guest cores, and Vulkan workers inside one L3 cache domain when that domain
    // alone has at least 8 performance cores. On 6+6 dual-CCD CPUs (e.g. 5900X / 7900X / 9900X),
    // keep the three GPU pipeline threads together on one CCD while letting guest cores use both
    // CCDs so 10+ active threads aren't squeezed onto 6 cores.
    std::vector<u32> domains;
    for (const LogicalProcessor& processor : processors) {
        if (processor.efficiency_class == fastest) {
            domains.push_back(processor.cache_domain);
        }
    }
    std::ranges::sort(domains);
    domains.erase(std::unique(domains.begin(), domains.end()), domains.end());

    bool restrict_domain = false;
    u32 chosen_domain = 0;
    std::vector<u32> best_domain_cores;
    if (domains.size() >= 2) {
        for (const u32 domain : domains) {
            std::vector<u32> domain_cores;
            for (const LogicalProcessor& processor : processors) {
                if (processor.efficiency_class == fastest && processor.cache_domain == domain) {
                    domain_cores.push_back(processor.core);
                }
            }
            std::ranges::sort(domain_cores);
            domain_cores.erase(std::unique(domain_cores.begin(), domain_cores.end()),
                               domain_cores.end());
            // Prefer the domain with the most cores, tie-breaking by lowest domain id (CCD0).
            if (domain_cores.size() > best_domain_cores.size()) {
                best_domain_cores = std::move(domain_cores);
                chosen_domain = domain;
            }
        }
        if (best_domain_cores.size() >= MinCoresForDedicatedRenderThread) {
            cores = best_domain_cores;
            plan.domain_cores = cores.size();
            plan.single_cache_domain = true;
            restrict_domain = true;
        }
    }

    const bool dedicate_render = cores.size() >= MinCoresForDedicatedRenderThread;
    // Keep GPU front, back, and render inside the same L3 cache domain when possible.
    const std::vector<u32>& gpu_cores =
        (!restrict_domain && best_domain_cores.size() >= (dedicate_render ? 4u : 3u))
            ? best_domain_cores
            : cores;
    const u32 front_core = gpu_cores[1];
    const u32 back_core = gpu_cores[2];
    const u32 render_core = dedicate_render ? gpu_cores[3] : ~u32{0};
    plan.render_core_dedicated = dedicate_render;
    for (const LogicalProcessor& processor : processors) {
        if (processor.efficiency_class != fastest) {
            continue;
        }
        if (restrict_domain && processor.cache_domain != chosen_domain) {
            continue;
        }
        if (processor.core == front_core) {
            plan.front.push_back(processor.id);
        } else if (processor.core == back_core) {
            plan.back.push_back(processor.id);
        } else if (dedicate_render && processor.core == render_core) {
            plan.render.push_back(processor.id);
        } else {
            plan.guest.push_back(processor.id);
        }
    }
    if (!dedicate_render) {
        plan.render = plan.guest;
    }
    return plan;
}

std::vector<u32> ParseCpuList(std::string_view list) {
    std::vector<u32> cpus;
    while (!list.empty() && (list.back() == '\n' || list.back() == ' ')) {
        list.remove_suffix(1);
    }
    const auto number = [](std::string_view text, u32& value) {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        return error == std::errc{} && end == text.data() + text.size();
    };
    while (!list.empty()) {
        const size_t comma = list.find(',');
        const std::string_view range = list.substr(0, comma);
        list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
        const size_t dash = range.find('-');
        u32 first{};
        u32 last{};
        if (!number(range.substr(0, dash), first) ||
            !number(dash == std::string_view::npos ? range.substr(0, dash) : range.substr(dash + 1),
                    last) ||
            last < first || last - first >= 4096) {
            return {};
        }
        // 64-bit, so a range ending at the largest u32 doesn't wrap to 0 and loop forever.
        for (u64 cpu = first; cpu <= last; ++cpu) {
            cpus.push_back(static_cast<u32>(cpu));
        }
    }
    return cpus;
}

} // namespace Common
