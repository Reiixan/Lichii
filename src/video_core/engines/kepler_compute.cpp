// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <bitset>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <boost/container/small_vector.hpp>
#include "common/assert.h"
#include "common/dkb_frame_trace.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/program_override.h"
#include "core/core.h"
#include "video_core/gpu_split.h"
#include "video_core/dlss_contract.h"
#include "video_core/fire_emblem_upscale.h"
#include "video_core/legends_za_upscale.h"
#include "video_core/scarlet_upscale.h"
#include "video_core/front_qmd.h"
#include "video_core/nx2_compute_writes.h"
#include "video_core/nx2_profile.h"
#include "video_core/nx2.h"
#include "video_core/nx2_drain_check.h"
#include "video_core/nx2_list_indirect.h"
#include "video_core/nx2_list_indirect_stats.h"
#include "video_core/nx2_list_macro_trace.h"
#include "video_core/nx2_mme_capture.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/native_upscale.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/game_dlss_status.h"
#include "video_core/memory_manager.h"
#include "video_core/native_query_trace.h"
#include "video_core/query_dma.h"
#include "video_core/oot_network.h"
#ifdef ARCHITECTURE_x86_64
#include "video_core/macro_turing_jit.h"
#endif
#include "video_core/rasterizer_interface.h"
#include "video_core/texture_cache/format_lookup_table.h"
#include "video_core/textures/decoders.h"

namespace Tegra::Engines {

KeplerCompute::KeplerCompute(MemoryManager& memory_manager_)
    : memory_manager{memory_manager_}
    , upload_state{memory_manager, regs.upload}
{
    // EDEN_NX2_QMD_TRACE: log the QMD scheduler's loads, dependency counts and launches.
    if (std::getenv("EDEN_NX2_QMD_TRACE")) {
        native_qmd.trace = [this](std::string_view event, u64 address, s32 value) {
            LOG_INFO(HW_GPU, "QMD trace {} {:#x} {} (engine {} as {})", event, address, value,
                     fmt::ptr(this), memory_manager.GetID());
        };
    }
    native_qmd.skipped_release = [](u64 address, std::size_t slot, std::span<const u32, 4> words) {
        static std::unordered_set<u32> logged;
        if (!logged.insert(words[1]).second) return;
        LOG_WARNING(HW_GPU, "Native QMD {:#x} skipped release slot {} with unsupported format, words={:08x}",
                    address, slot, fmt::join(words, ","));
    };
    execution_mask.reset();
    execution_mask[KEPLER_COMPUTE_REG_INDEX(exec_upload)] = true;
    execution_mask[KEPLER_COMPUTE_REG_INDEX(data_upload)] = true;
    execution_mask[KEPLER_COMPUTE_REG_INDEX(launch)] = true;
    // Everything ProcessNativeMethod acts on besides storing the value; the QMD and 0x5a
    // trace range too while native draw diagnostics trace it.
    native_plain_methods.set();
    for (const u32 method : {0x45U, 0x46U, 0x47U, 0x48U, 0xaeU, 0xafU, 0xb0U, 0x107U, 0x6c3U,
                             static_cast<u32>(KEPLER_COMPUTE_REG_INDEX(exec_upload)),
                             static_cast<u32>(KEPLER_COMPUTE_REG_INDEX(data_upload))}) {
        native_plain_methods[method] = false;
    }
    if (std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr) {
        native_plain_methods[0x5a] = false;
        for (u32 method = 0xc6; method <= 0x108; ++method) {
            native_plain_methods[method] = false;
        }
    }
}

KeplerCompute::~KeplerCompute() {
    if (native_data_ram != nullptr) {
        Nx2ListIndirect::ForgetChannel(native_data_ram);
    }
}

void KeplerCompute::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
    upload_state.BindRasterizer(rasterizer);
}

void KeplerCompute::ConsumeSinkImpl(Core::System& system) {
    for (auto [method, value] : method_sink) {
        if (method < Regs::NUM_REGS) {
            regs.reg_array[method] = value;
        }
    }
    method_sink.clear();
}

// SET_REPORT_SEMAPHORE_A-D (0x6c0-0x6c3): address high/low, payload, then operation in bits 1:0
// (release / acquire / report only / trap), reduction enable bit 3 with the op in bits 11:9, and
// a one-word (no timestamp) structure in bit 28. NVN2 releases queue syncs from compute this way.
void KeplerCompute::ProcessNativeReportSemaphore(u32 argument) {
    const GPUVAddr address = (GPUVAddr{native_registers[0x6c0] & 0x1ffffff} << 32) |
                             native_registers[0x6c1];
    const u32 payload = native_registers[0x6c2];
    const u32 operation = argument & 3;
    const bool one_word = (argument >> 28) & 1;
    static u32 logged{};
    if (logged++ < 32) {
        LOG_INFO(HW_GPU, "Native compute report semaphore {:#x} = {:#x}, control {:#x}", address,
                 payload, argument);
    }
    if (operation != 0 && operation != 2) {
        LOG_WARNING(HW_GPU, "Native compute report semaphore operation {} not supported", operation);
        return;
    }
    if ((argument >> 3) & 1) {
        const u32 reduction = (argument >> 9) & 7;
        rasterizer->SignalFence([this, address, payload, reduction] {
            memory_manager.Write<u32>(address, ReduceSemaphore(reduction, false,
                                                               memory_manager.Read<u32>(address), payload));
        });
        return;
    }
    rasterizer->Query(address, VideoCommon::QueryType::Payload,
                      one_word ? VideoCommon::QueryPropertiesFlags::IsAFence
                               : VideoCommon::QueryPropertiesFlags::HasTimeout,
                      payload, 0);
}

bool KeplerCompute::ProcessNativeMethod(Core::System& system, u32 method, u32 argument, bool is_last_call) {
    if (native_context && !front_macros) {
        if (method == 0x45) native_compute_uploaded = true;
        if (method == 0x47) native_compute_positions_bound = true;
        native_macro = native_compute_uploaded ? &native_context->compute_engine : &native_context->engine;
        native_macro_positions = native_compute_positions_bound ? std::span<u32>{native_context->compute_positions} : std::span<u32>{native_context->positions};
    }
    if (method >= native_registers.size()) {
        LOG_ERROR(HW_GPU, "Native compute method out of range: {:#x}", method);
        return true;
    }
    if (method >= 0xe00) {
        if (!native_executing_macro) {
            if (method & 1) { LOG_ERROR(HW_GPU, "Native compute macro starts on argument method"); return true; }
            native_executing_macro = method;
        }
        native_parameters.push_back(argument);
        if (!is_last_call) return true;
        const u32 entry = ((*native_executing_macro - 0xe00) / 2) % native_macro_positions.size();
        native_executing_macro_logged = native_executing_macro;
        native_executing_macro.reset();
        static const u32 watch = [] {
            const char* value = std::getenv("EDEN_NX2_SEM_WATCH");
            return value ? static_cast<u32>(std::strtoull(value, nullptr, 16)) : 0U;
        }();
        const bool watched = watch != 0 && std::ranges::any_of(native_parameters,
            [](u32 parameter) { return (parameter & ~0xfU) == watch; });
        if (watched) {
            LOG_INFO(HW_GPU, "Semaphore watch: compute macro start={:#x} parameters={:08x}",
                     native_macro_positions[entry], fmt::join(native_parameters, ","));
        }
        // EDEN_NX2_MME_DUMP: write the compute macro code once per engine, and log each macro
        // call with its entry and parameters (diagnostics).
        if (static const bool mme_dump = std::getenv("EDEN_NX2_MME_DUMP") != nullptr; mme_dump) {
            if (!native_mme_dumped && native_macro_positions[entry] == 0xda) {
                native_mme_dumped = true;
                std::ofstream dump(fmt::format("native-compute-mme-{}.bin", fmt::ptr(this)),
                                   std::ios::binary);
                dump.write(reinterpret_cast<const char*>(native_macro->native_code.data()),
                           sizeof(native_macro->native_code));
            }
            LOG_INFO(HW_GPU, "MME call engine {} method {:#x} start={:#x} parameters={:08x}",
                     fmt::ptr(this), *native_executing_macro_logged, native_macro_positions[entry],
                     fmt::join(native_parameters, ","));
        }
        if (native_data_ram) native_macro->native_interpreter.active_dram = native_data_ram;
        const u32 dram0_before = (*native_macro->native_interpreter.active_dram)[0x27];
        const u32 start = native_macro_positions[entry];
        bool read_memory = false;
        const auto emit = [&](u32 address, u32 value) {
            static u32 diagnostic_writes{};
            static const bool log_emits = std::getenv("EDEN_NX2_SEM_WATCH_EMITS") != nullptr;
            if (watched && log_emits) LOG_INFO(HW_GPU, "Semaphore watch: compute macro emit {:#x} = {:#x}", address, value);
            if (diagnostic_writes++ < 4096) LOG_DEBUG(HW_GPU, "Native compute MME emit method={:#x}, value={:#x}", address, value);
            if (address >= 0xe00) return false;
            {
                VideoCommon::Nx2Profile::Scope method_scope{VideoCommon::Nx2Profile::Zone::Method};
                CallMethod(system, address, value, true);
            }
            constexpr u32 MemAddressA = 0x154, MemAddressB = 0x155, DataRamAddress = 0x156;
            constexpr u32 DmaRead = 0x157, DmaReadFifoed = 0x158, DmaWrite = 0x159;
            constexpr u32 DmaReduction = 0x15a, DmaSync = 0x15c;
            auto& dram = *native_macro->native_interpreter.active_dram;
            if (address == DmaRead || address == DmaReadFifoed) {
                read_memory = true;
                const GPUVAddr source =
                    (GPUVAddr{native_registers[MemAddressA] & 0x1ffffff} << 32) |
                    native_registers[MemAddressB];
                const u32 ram = native_registers[DataRamAddress];
                const u32 words = std::min<u32>(value, 0x1000);
                const size_t read_bytes = size_t{words} * sizeof(u32);
                const bool owns_caches = !VideoCommon::GpuSplit::Get().Active() ||
                                         VideoCommon::GpuSplit::OnBackThread();
                if (owns_caches && rasterizer != nullptr) {
                    VideoCommon::QueryDma::FlushPending(memory_manager, *rasterizer, source,
                                                        read_bytes);
                }
                if (memory_manager.IsMemoryDirty(source, read_bytes,
                                                 VideoCommon::CacheType::BufferCache)) {
                    memory_manager.FlushRegion(source, read_bytes,
                                               VideoCommon::CacheType::BufferCache);
                }
                std::array<u32, 0x1000> dma_words;
                memory_manager.ReadWordsUnsafe(source, dma_words.data(), words);
                for (u32 i = 0; i < words; ++i) {
                    if (address == DmaReadFifoed) {
                        native_parameters.push_back(dma_words[i]);
                    } else if (ram + i < dram.size()) {
                        dram[ram + i] = dma_words[i];
                    }
                }
            } else if (address == DmaWrite) {
                const GPUVAddr dest =
                    (GPUVAddr{native_registers[MemAddressA] & 0x1ffffff} << 32) |
                    native_registers[MemAddressB];
                const u32 ram = native_registers[DataRamAddress];
                const u32 words = std::min<u32>(value, 0x1000);
                if (words > 0) {
                    std::array<u32, 0x1000> dma_words;
                    for (u32 i = 0; i < words; ++i) {
                        dma_words[i] = ram + i < dram.size() ? dram[ram + i] : 0U;
                    }
                    memory_manager.WriteBlock(dest, dma_words.data(), size_t{words} * sizeof(u32));
                }
            } else if (address == DmaReduction) {
                read_memory = true;
                const GPUVAddr dest =
                    (GPUVAddr{native_registers[MemAddressA] & 0x1ffffff} << 32) |
                    native_registers[MemAddressB];
                const u32 ram = native_registers[DataRamAddress];
                const bool is_64 = ((value >> 8) & 1) != 0;
                const size_t bytes = is_64 ? sizeof(u64) : sizeof(u32);
                const bool owns_caches = !VideoCommon::GpuSplit::Get().Active() ||
                                         VideoCommon::GpuSplit::OnBackThread();
                if (owns_caches && rasterizer != nullptr) {
                    VideoCommon::QueryDma::FlushPending(memory_manager, *rasterizer, dest, bytes);
                }
                if (memory_manager.IsMemoryDirty(dest, bytes,
                                                 VideoCommon::CacheType::BufferCache)) {
                    memory_manager.FlushRegion(dest, bytes, VideoCommon::CacheType::BufferCache);
                }
                if (is_64) {
                    const u64 lo = ram < dram.size() ? dram[ram] : 0U;
                    const u64 hi = ram + 1 < dram.size() ? dram[ram + 1] : 0U;
                    const u64 operand = lo | (hi << 32);
                    const u64 current = memory_manager.Read<u64>(dest);
                    const u64 updated =
                        TuringMacroInterpreter::ApplyDmaReduction<u64, s64>(value, current,
                                                                            operand);
                    memory_manager.WriteBlock(dest, &updated, sizeof(updated));
                } else {
                    const u32 operand = ram < dram.size() ? dram[ram] : 0U;
                    const u32 current = memory_manager.Read<u32>(dest);
                    const u32 updated =
                        TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(value, current,
                                                                            operand);
                    memory_manager.WriteBlock(dest, &updated, sizeof(updated));
                }
            } else if (address == DmaSync) {
                const u32 ram = native_registers[DataRamAddress];
                if (ram < dram.size()) {
                    dram[ram] = value;
                }
            }
            return true;
        };
#ifdef ARCHITECTURE_x86_64
        // Compiled macro code, as for 3D macros (macro_turing_jit.h); EDEN_NX2_MME_JIT=0 off.
        static const bool use_jit = [] {
            const char* value = std::getenv("EDEN_NX2_MME_JIT");
            return value == nullptr || value[0] != '0';
        }();
        if (use_jit && !watched) {
            if (!native_macro->native_jit) {
                native_macro->native_jit = std::make_shared<TuringMacroJit>();
            }
            native_macro->native_jit->Prepare(native_macro->native_code,
                                              native_macro->native_code_generation);
            const auto result = native_macro->native_jit->Execute(
                start, native_parameters,
                std::span<u32>{*native_macro->native_interpreter.active_dram},
                [&](u32 address) { return address < native_registers.size() ? native_registers[address] : 0U; },
                emit);
            if (!result.success) {
                native_macro->native_execution_failed = true;
                LOG_ERROR(HW_GPU, "Native MME (JIT) failed: compute start={:#x}, consumed={}/{}, error={}",
                          start, result.consumed, native_parameters.size(), result.error);
            }
            native_parameters.clear();
            return true;
        }
#endif
        // Repeated calls replay their writes, as for 3D macros (macro_memo.h).
        static const bool use_memo = [] {
            const char* value = std::getenv("EDEN_NX2_MME_MEMO");
            return value == nullptr || value[0] != '0';
        }();
        auto& memo = native_macro->native_memo;
        if (use_memo && !watched) {
            memo.Synchronize(native_macro->native_code_generation);
            if (std::remove_reference_t<decltype(memo)>::Effects effects;
                memo.Find(start, native_parameters, *native_macro->native_interpreter.active_dram,
                          effects)) {
                auto& data_ram = *native_macro->native_interpreter.active_dram;
                for (size_t i = 0; i < effects.data_ram_writes.size(); i += 2) {
                    data_ram[effects.data_ram_writes[i]] = effects.data_ram_writes[i + 1];
                }
                for (size_t i = 0; i < effects.writes.size(); i += 2) {
                    emit(effects.writes[i], effects.writes[i + 1]);
                }
                native_parameters.clear();
                return true;
            }
            native_macro->native_writes.clear();
        }
        // The interpreter consumes native_parameters as its FIFO: keep the call's own parameters.
        native_memo_parameters.assign(native_parameters.begin(), native_parameters.end());
        const u64 code_generation = native_macro->native_code_generation;
        const auto result = native_macro->native_interpreter.Execute(native_macro->native_code,
            start, native_parameters,
            [&](u32 address) { return address < native_registers.size() ? native_registers[address] : 0U; },
            [&](u32 address, u32 value) {
                if (use_memo) {
                    native_macro->native_writes.emplace_back(address, value);
                }
                return emit(address, value);
            });
        const auto& interpreter = native_macro->native_interpreter;
        if (use_memo && !watched && result.success && !read_memory && !interpreter.read_registers &&
            !interpreter.reread_data_ram && code_generation == native_macro->native_code_generation) {
            memo.Store(start, native_memo_parameters, interpreter.data_ram_reads,
                       interpreter.data_ram_writes, native_macro->native_writes);
        }
        if (static const bool mme_dump = std::getenv("EDEN_NX2_MME_DUMP") != nullptr;
            mme_dump && (*native_macro->native_interpreter.active_dram)[0x27] != dram0_before) {
            LOG_INFO(HW_GPU, "MME data RAM[0x27] {:#x} -> {:#x} by engine {} macro start={:#x}",
                     dram0_before, (*native_macro->native_interpreter.active_dram)[0x27], fmt::ptr(this),
                     native_macro_positions[entry]);
        }
        if (!result.success) {
            native_macro->native_execution_failed = true;
            if (static const bool diagnostics = std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr;
                diagnostics) {
                std::ofstream dump("native-compute-mme.bin", std::ios::binary);
                dump.write(reinterpret_cast<const char*>(native_macro->native_code.data()), sizeof(native_macro->native_code));
            }
            LOG_ERROR(HW_GPU, "Native MME failed: compute start={:#x}, pc={:#x}, consumed={}/{}, error={}, parameters={:08x}",
                native_macro_positions[entry], result.pc, result.consumed, native_parameters.size(), result.error,
                fmt::join(native_parameters, ","));
        }
        native_parameters.clear();
        return true;
    }
    native_registers[method] = argument;
    if (method == 0x6c3) { // SET_REPORT_SEMAPHORE_D: the compute class's semaphore release
        ProcessNativeReportSemaphore(argument);
        return true;
    }
    if (method == 0x5a || (method >= 0xc6 && method <= 0x108)) {
        VideoCommon::TraceNativeQuery(12, memory_manager.GetID(), method, 0, 0, argument, 0);
    }
    if (method == 0x107) {
        const GPUVAddr address = ((GPUVAddr{native_registers[0xc6]} << 32) |
            native_registers[0xc7]) << 8;
        const GPUVAddr program = (GPUVAddr{native_registers[0xc8 + 49] & 0x1ffff} << 32) |
            native_registers[0xc8 + 48];
        const u32 control = native_registers[0xa7];
        LOG_DEBUG(HW_GPU, "Native inline QMD: address={:#x}, program={:#x}, control={:#x}, grid={}/{}/{}",
            address, program, control, native_registers[0xc8 + 12],
            native_registers[0xc8 + 13] & 0xffff, native_registers[0xc8 + 14] & 0xffff);
        if (static const bool diagnostics = std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr;
            diagnostics) {
            std::ofstream dump("native-inline-qmd.bin", std::ios::binary);
            dump.write(reinterpret_cast<const char*>(native_registers.data() + 0xc8), 256);
            std::ofstream registers("native-inline-compute-registers.bin", std::ios::binary);
            registers.write(reinterpret_cast<const char*>(native_registers.data()), sizeof(native_registers));
            if (memory_manager.IsFullyMappedRange(program, 0x10000)) {
                std::vector<u8> code(0x10000);
                memory_manager.ReadBlockUnsafe(program, code.data(), code.size());
                std::ofstream shader("native-inline-compute-shader.bin", std::ios::binary);
                shader.write(reinterpret_cast<const char*>(code.data()), code.size());
            }
        }
        if (!memory_manager.IsFullyMappedRange(address, 256)) {
            native_macro->native_execution_failed = true;
            LOG_ERROR(HW_GPU, "Unmapped native inline QMD destination");
            return true;
        }
        rasterizer->AccelerateInlineToMemory(address, 256,
            std::span<const u8>{reinterpret_cast<const u8*>(native_registers.data() + 0xc8), 256});
        if (const auto device = memory_manager.GpuToCpuAddress(address)) {
            // The slots the grid's list word placeholders name stay for its launches.
            rasterizer->Nx2NoteInlineQmdGrid(*device, native_registers[0xc8 + 12],
                                             native_registers[0xc8 + 13],
                                             native_registers[0xc8 + 14]);
        }
        if ((control & (1U << 24)) || !(native_registers[0xcc] & (1U << 12))) {
            const u32 previous = native_registers[0xad];
            native_registers[0xad] = static_cast<u32>(address >> 8);
            ProcessNativeMethod(system, 0xb0, 3, true);
            native_registers[0xad] = previous;
        }
        return true;
    }
    if (front_macros && method >= 0x45 && method <= 0x48) {
        return true; // Loaded and bound by the split GPU thread's front (FrontApply).
    }
    switch (method) {
    case 0x45: native_macro->ClearCode(argument); return true;
    case 0x46: native_macro->AddCode(0, argument); return true;
    case 0x47: native_bind_pointer = argument; return true;
    case 0x48:
        if (native_bind_pointer < native_macro_positions.size()) native_macro_positions[native_bind_pointer++] = argument;
        else LOG_ERROR(HW_GPU, "Native compute macro bind out of bounds");
        return true;
    case 0xae: case 0xaf: case 0xb0: {
        const GPUVAddr qmd_address = GPUVAddr{native_registers[0xad]} << 8;
        const bool qmd_diagnostics = VideoCommon::NativeQueryDiagnostics::Enabled();
        if (qmd_diagnostics) {
            VideoCommon::TraceNativeQuery(9, memory_manager.GetID(), qmd_address,
                memory_manager.GpuToCpuAddress(qmd_address).value_or(0), method, argument, 0);
        }
        if (method == 0xae || (method == 0xaf && !(argument & 2)) ||
            (method == 0xb0 && ((argument & 15) == 0 || (argument & 15) == 1))) return true;
        if ((argument & 15) == 12 && qmd_diagnostics) {
            static u32 captured{};
            if (captured++ == 0 && memory_manager.IsFullyMappedRange(qmd_address, 256)) {
                std::array<u32, 64> descriptor{};
                memory_manager.ReadBlockUnsafe(qmd_address, descriptor.data(), sizeof(descriptor));
                std::ofstream dump("native-increment-qmd.bin", std::ios::binary);
                dump.write(reinterpret_cast<const char*>(descriptor.data()), sizeof(descriptor));
                LOG_WARNING(HW_GPU, "Native increment dependency descriptor: address={:#x}, words={:08x}",
                    qmd_address, fmt::join(descriptor, ","));
            }
        }
        // EDEN_NX2_DRAIN_CHECK: what the front's QMD view compares its own with.
        namespace DrainCheck = VideoCommon::Nx2DrainCheck;
        const bool checked = DrainCheck::g_enabled && VideoCommon::GpuSplit::OnBackThread();
        if (checked) {
            DrainCheck::BeginBackSignal();
        }
        const auto error = native_qmd.Signal(qmd_address, argument,
            [&](u64 address, NativeQmdScheduler::Descriptor& descriptor) {
                if (!memory_manager.IsFullyMappedRange(address, sizeof(descriptor))) return false;
                memory_manager.ReadBlockUnsafe(address, descriptor.data(), sizeof(descriptor));
                if (checked) {
                    DrainCheck::NoteBackRead(address, descriptor);
                }
                if (VideoCommon::ListMacroTrace::g_enabled) {
                    VideoCommon::ListMacroTrace::NoteQmd(address, descriptor);
                }
                if (static u32 logged{}; (descriptor[53] & (1U << 23)) && logged < 8) {
                    ++logged;
                    LOG_INFO(HW_GPU, "Native QMD {:#x} releases: {:08x} | {:08x} | {:08x}", address,
                             fmt::join(std::span{descriptor}.subspan(24, 4), ","),
                             fmt::join(std::span{descriptor}.subspan(28, 4), ","),
                             fmt::join(std::span{descriptor}.subspan(52, 4), ","));
                }
                if (qmd_diagnostics) {
                    for (u32 slot = 0; slot < 2; ++slot) {
                        const u32 flags = descriptor[25 + slot * 4];
                        if (!(flags & (1U << 23))) {
                            continue;
                        }
                        const GPUVAddr destination =
                            (GPUVAddr{flags & 0xff} << 32) | descriptor[24 + slot * 4];
                        VideoCommon::TraceNativeQuery(7 + slot, memory_manager.GetID(), destination,
                            memory_manager.GpuToCpuAddress(destination).value_or(0),
                            descriptor[4], descriptor[26 + slot * 4], flags);
                    }
                }
                return true;
            },
            [&](u64 address, u32 payload, u32 flags) {
                const bool four_words = (flags >> 30) == 0;
                if (!memory_manager.IsFullyMappedRange(address, four_words ? 16 : sizeof(payload))) return false;
                const auto checked_device =
                    checked ? memory_manager.GpuToCpuAddress(address) : std::nullopt;
                if (flags & (1U << 26)) {
                    const DrainCheck::BackRelease check{checked_device};
                    rasterizer->SignalFence([this, address, payload, flags] {
                        const auto combine = [&](u32 current) {
                            return ReduceSemaphore((flags >> 20) & 7, (flags >> 24) & 1, current, payload);
                        };
                        const u32 guest = memory_manager.Read<u32>(address);
                        const u32 value = combine(guest);
                        memory_manager.Write<u32>(address, value);
                        VideoCommon::Nx2DrainCheck::BackReleased(value);
                        if (const auto device = memory_manager.GpuToCpuAddress(address)) {
                            Tegra::Nx2SemaphoreWaiters::Get().OnWrite(
                                *device, Tegra::Nx2MirrorShadow::Get().NoteCombinedRelease(
                                             *device, address, guest, value, combine));
                        }
                        static const u64 watch = [] {
                            const char* text = std::getenv("EDEN_NX2_SEM_WATCH");
                            return text ? u64{std::strtoull(text, nullptr, 16)} : u64{};
                        }();
                        if (watch != 0 && (address & ~u64{0xf}) == watch) {
                            LOG_INFO(HW_GPU, "Semaphore watch: QMD release reduction {:#x} -> {:#x}", address, value);
                        }
                        if (VideoCommon::NativeQueryDiagnostics::Enabled()) {
                            VideoCommon::TraceNativeQuery(1, memory_manager.GetID(), address,
                                memory_manager.GpuToCpuAddress(address).value_or(0), 0, value, 1U << 26);
                        }
                    });
                } else if (four_words) {
                    if (checked_device) {
                        DrainCheck::NoteBackRelease(*checked_device, payload);
                        DrainCheck::NoteBackRelease(*checked_device + 4, 0);
                    }
                    rasterizer->Query(address, VideoCommon::QueryType::Payload,
                        VideoCommon::QueryPropertiesFlags::IsAFence | VideoCommon::QueryPropertiesFlags::HasTimeout,
                        payload, 0);
                } else if (flags & (1U << 19)) {
                    // NVN2 tracks QMD completion with a max release (bit 19) into a word other
                    // releases also advance: a plain write would move it backwards and leave
                    // GEQ acquires waiting forever.
                    const DrainCheck::BackRelease check{checked_device};
                    rasterizer->SignalFence([this, address, payload] {
                        const auto combine = [payload](u32 current) { return (std::max)(current, payload); };
                        const u32 guest = memory_manager.Read<u32>(address);
                        const u32 value = combine(guest);
                        memory_manager.Write<u32>(address, value);
                        VideoCommon::Nx2DrainCheck::BackReleased(value);
                        if (const auto device = memory_manager.GpuToCpuAddress(address)) {
                            Tegra::Nx2SemaphoreWaiters::Get().OnWrite(
                                *device, Tegra::Nx2MirrorShadow::Get().NoteCombinedRelease(
                                             *device, address, guest, value, combine));
                        }
                    });
                } else {
                    static const u64 watch = [] {
                        const char* text = std::getenv("EDEN_NX2_SEM_WATCH");
                        return text ? u64{std::strtoull(text, nullptr, 16)} : u64{};
                    }();
                    if (watch != 0 && (address & ~u64{0xf}) == (watch & ~u64{0xf})) {
                        LOG_INFO(HW_GPU, "Semaphore watch: QMD release {:#x} = {:#x} flags {:#x}", address, payload, flags);
                    }
                    if (checked_device) {
                        DrainCheck::NoteBackRelease(*checked_device, payload);
                    }
                    rasterizer->Query(address, VideoCommon::QueryType::Payload,
                        VideoCommon::QueryPropertiesFlags::IsAFence, payload, 0);
                }
                return true;
            }, [&](const auto& descriptor) { return DispatchNativeCompute(descriptor); });
        if (error.empty()) {
            LOG_DEBUG(HW_GPU, "Native QMD control action={:#x}, QMD={:#x}", argument, qmd_address);
            return true;
        }
        native_macro->native_execution_failed = true;
        std::array<u32, 128> qmd{};
        if (memory_manager.IsFullyMappedRange(qmd_address, sizeof(qmd))) {
            memory_manager.ReadBlockUnsafe(qmd_address, qmd.data(), sizeof(qmd));
        }
        // Log a failing program's first few dispatches only (QMD words 48-49 hold its code
        // address); it fails the same way every frame.
        static std::unordered_map<u64, u32> failures;
        const u64 program = (u64{qmd[49]} << 32) | qmd[48];
        if (failures[program ^ std::hash<std::string>{}(std::string{error})]++ >= 2) {
            return true;
        }
        LOG_ERROR(HW_GPU, "Native QMD failed: {}", error);
        if (qmd_diagnostics && memory_manager.IsFullyMappedRange(qmd_address, sizeof(qmd))) {
            std::ofstream dump("native-qmd.bin", std::ios::binary);
            dump.write(reinterpret_cast<const char*>(qmd.data()), sizeof(qmd));
            std::ofstream macros("native-dispatch-mme.bin", std::ios::binary);
            macros.write(reinterpret_cast<const char*>(native_macro->native_code.data()), sizeof(native_macro->native_code));
            std::ofstream registers("native-dispatch-registers.bin", std::ios::binary);
            registers.write(reinterpret_cast<const char*>(native_registers.data()), sizeof(native_registers));
        }
        LOG_ERROR(HW_GPU, "Native compute dispatch unsupported: method={:#x}, value={:#x}, QMD={:#x}, words={:08x}", method, argument,
                  qmd_address, fmt::join(qmd, ","));
        return true;
    }
    default:
        // The inline upload register block is shared with the older class.
        if (method < Regs::NUM_REGS) regs.reg_array[method] = argument;
        return method != KEPLER_COMPUTE_REG_INDEX(exec_upload) && method != KEPLER_COMPUTE_REG_INDEX(data_upload);
    }
}

void KeplerCompute::CallMethod(Core::System& system, u32 method, u32 method_argument, bool is_last_call) {
    if (front_macros && !VideoCommon::GpuSplit::OnBackThread()) {
        ReleaseFront();
    }
    if (native_mode) {
        // Most of the compute class's register writes (QMD fields replayed by its macros for
        // each of thousands of dispatches a second) only store the value: ~4% of title 1's GPU
        // thread went through ProcessNativeMethod's checks for them.
        if (method < native_plain_methods.size() && native_plain_methods[method]) {
            native_registers[method] = method_argument;
            if (method < Regs::NUM_REGS) {
                regs.reg_array[method] = method_argument;
            }
            return;
        }
        if (ProcessNativeMethod(system, method, method_argument, is_last_call)) return;
    }
    if (method >= Regs::NUM_REGS) {
        LOG_ERROR(HW_GPU, "Compute register out of range: {:#x}", method);
        return;
    }

    regs.reg_array[method] = method_argument;

    switch (method) {
    case KEPLER_COMPUTE_REG_INDEX(exec_upload): {
        UploadInfo info{.upload_address = upload_address,
                        .exec_address = upload_state.ExecTargetAddress(),
                        .copy_size = upload_state.GetUploadSize(),
                        .was_dirty = upload_dirty};
        // Only the register launch below reads and clears this list. Native (QMD) launches never
        // do, so in Ocarina it grew by one entry per upload for the whole session (768 MiB after
        // ~90 minutes). A launch only looks at uploads since the previous one: keep the newest.
        if (uploads.size() >= MaxPendingUploads) {
            uploads.erase(uploads.begin(), uploads.begin() + MaxPendingUploads / 2);
        }
        uploads.push_back(info);
        upload_state.ProcessExec(regs.exec_upload.linear != 0);
        break;
    }
    case KEPLER_COMPUTE_REG_INDEX(data_upload): {
        upload_address = current_dma_segment;
        upload_dirty = current_dirty;
        current_dirty = false;
        upload_state.ProcessData(method_argument, is_last_call);
        break;
    }
    case KEPLER_COMPUTE_REG_INDEX(launch): {
        const GPUVAddr launch_desc_loc = regs.launch_desc_loc.Address();

        for (auto& data : uploads) {
            const GPUVAddr offset = data.exec_address - launch_desc_loc;
            if (offset / sizeof(u32) == LAUNCH_REG_INDEX(grid_dim_x)) {
                const bool source_dirty = memory_manager.IsMemoryDirty(data.upload_address, data.copy_size);
                if (data.was_dirty || source_dirty) {
                    indirect_compute = {data.upload_address};
                }
            }
        }
        uploads.clear();
        ProcessLaunch();
        indirect_compute = std::nullopt;
        break;
    }
    default:
        break;
    }
}

void KeplerCompute::CallMultiMethod(Core::System& system, u32 method, const u32* base_start, u32 amount, u32 methods_pending) {
    if (amount == 0) {
        return;
    }
    if (method == KEPLER_COMPUTE_REG_INDEX(data_upload) &&
        (!native_mode || upload_state.CanFastLinearBatch())) {
        if (native_mode) {
            native_registers[method] = base_start[amount - 1];
        }
        regs.reg_array[method] = base_start[amount - 1];
        upload_address = current_dma_segment;
        upload_dirty = current_dirty;
        current_dirty = false;
        upload_state.ProcessData(base_start, amount);
        return;
    }
    if (native_mode) {
        for (u32 i = 0; i < amount; ++i) CallMethod(system, method, base_start[i], methods_pending - i <= 1);
        return;
    }
    switch (method) {
    default:
        for (u32 i = 0; i < amount; i++) {
            CallMethod(system, method, base_start[i], methods_pending - i <= 1);
        }
        break;
    }
}

/// Set up the compute registers from the native descriptor and submit the dispatch.
/// Returns true if the dispatch was submitted, skipped, or replaced.
bool KeplerCompute::DispatchNativeCompute(const NativeQmdScheduler::Descriptor& descriptor) {
    // A native launch consumes the uploads made for it (the register launch does the same).
    uploads.clear();
    // A grid of GPU-written list words (Nx2ListIndirect): one slot's three words, which the host
    // GPU dispatches from, or placeholders of several, whose words the back reads.
    NativeQmdScheduler::Descriptor resolved;
    const bool listed = Nx2ListIndirect::IsPlaceholder(descriptor[12]) ||
                        Nx2ListIndirect::IsPlaceholder(descriptor[13]) ||
                        Nx2ListIndirect::IsPlaceholder(descriptor[14]);
    if (listed) {
        indirect_list_slot =
            Nx2ListIndirect::GridSlot(descriptor[12], descriptor[13], descriptor[14]);
        if (!indirect_list_slot) {
            resolved = descriptor;
            for (const u32 word : {12U, 13U, 14U}) {
                if (Nx2ListIndirect::IsPlaceholder(resolved[word])) {
                    const u32 slot = Nx2ListIndirect::PlaceholderSlot(resolved[word]);
                    std::array<u32, Nx2ListIndirect::SlotWords> words{};
                    rasterizer->Nx2ReadListSlots(std::span<const u32>{&slot, 1}, words);
                    Nx2ListIndirect::Stats::Count(Nx2ListIndirect::Stats::Get().grids_read);
                    resolved[word] = words[Nx2ListIndirect::PlaceholderWord(resolved[word])];
                }
            }
            // An empty grid dispatches nothing (NativeQmdScheduler::Signal does not call this).
            if (!(resolved[12] && (resolved[13] & 0xffff) && (resolved[14] & 0xffff))) {
                return true;
            }
        }
    }
    SCOPE_EXIT {
        indirect_list_slot.reset();
    };
    const NativeQmdScheduler::Descriptor& qmd =
        listed && !indirect_list_slot ? resolved : descriptor;
    launch_description = {};
    launch_description.grid_dim_x.Assign(qmd[12]);
    launch_description.grid_dim_y.Assign(qmd[13] & 0xffff);
    launch_description.grid_dim_z.Assign(qmd[14] & 0xffff);
    launch_description.shared_alloc.Assign(qmd[17] & 0x3ffff);
    launch_description.block_dim_x.Assign(qmd[18] >> 16);
    launch_description.block_dim_y.Assign(qmd[19] & 0xffff);
    launch_description.block_dim_z.Assign(qmd[19] >> 16);
    launch_description.const_buffer_enable_mask.Assign(qmd[20] & 0xff);
    launch_description.local_pos_alloc.Assign(qmd[23] & 0xffffff);
    launch_description.local_crs_alloc.Assign(qmd[50] & 0xffffff);
    regs.code_loc.address_low = qmd[48];
    regs.code_loc.address_high = qmd[49] & 0x1ffff;
    for (u32 slot = 0; slot < NumConstBuffers; ++slot) {
        const u32 high = qmd[33 + slot * 2];
        if (high & 0x1ff00) {
            LOG_ERROR(HW_GPU, "Native compute constant address exceeds supported GPU width");
            return false;
        }
        auto& buffer = launch_description.const_buffer_config[slot];
        buffer.address_low = qmd[32 + slot * 2];
        buffer.address_high.Assign(high & 0xff);
        buffer.size.Assign(((high >> 19) & 0x1fff) << 4);
    }
    if (!launch_description.block_dim_x || !launch_description.block_dim_y || !launch_description.block_dim_z)
        return false;
    dlss_chain.output_pass = false;
    // Settle an outstanding prefix before any other replacement can take this launch.
    const bool continuing = !deferred_launches.empty();
    if (continuing) {
        if (!dlss_chain.active && ProcessOutputMotionChain(qmd)) {
            return true;
        }
        if (!ReplayOutputMotionChain() && DependsOnOutputMotionChain()) {
            return false;
        }
    }
    // Fortune's Weave's evaluation is 13 dispatches. Bound incomplete evaluations, including
    // skipped dispatches, so a missing output pass cannot keep the chain active indefinitely.
    constexpr u32 max_dispatches = 64;
    if (dlss_chain.active && ++dlss_chain.dispatches > max_dispatches) {
        dlss_chain.active = false;
        dlss_chain.pending.clear();
        dlss_motion_vectors.reset();
        dlss_depth.reset();
        (void)fe_upscale_jitter.Take();
    }
    // Ocarina of Time's movie network (port of Eglantine 92f119195f): a pass that reads one
    // colour image and stores none retains its colour and opens a skip window; the pass that
    // stores an image upscaling it is replaced by a plain copy and closes it. The gameplay
    // network is left alone: its pair (+0xc0 -> +0xd0) carries the tonemap.
    if (!native_upscale_disabled && !dlss_chain.active &&
        Settings::GetCurrentProgramID() == VideoCommon::OotNetwork::ProgramId &&
        (launch_description.const_buffer_enable_mask & 1)) {
        const auto& cbuf = launch_description.const_buffer_config[0];
        const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
        const auto image = [&](u32 offset) -> std::optional<Texture::TICEntry> {
            if (offset + sizeof(u32) > cbuf.size.Value()) return std::nullopt;
            const u32 handle = memory_manager.Read<u32>(cbuf_address + offset);
            if (handle == 0 || (handle & 0xfffff) > regs.tic.limit) return std::nullopt;
            return GetTICEntry(handle & 0xfffff);
        };
        const auto upscale_pair = [](const std::optional<Texture::TICEntry>& from,
                                     const std::optional<Texture::TICEntry>& to,
                                     bool same_format) {
            if (!from || !to || (same_format && from->format != to->format) ||
                from->Address() == 0 || to->Address() == 0 ||
                from->Address() == to->Address() || !from->IsBlockLinear() ||
                !to->IsBlockLinear())
                return false;
            const u64 from_width = from->Width(), from_height = from->Height();
            const u64 to_width = to->Width(), to_height = to->Height();
            const u64 cross_a = to_width * from_height, cross_b = to_height * from_width;
            return from_width >= 64 && to_width > from_width && to_width <= from_width * 4 &&
                   (cross_a > cross_b ? cross_a - cross_b : cross_b - cross_a) * 32 <= cross_a;
        };
        const auto& [reads, stores] = NativeImageHandles(regs.code_loc.Address());
        std::optional<Texture::TICEntry> replacement_input;
        std::optional<Texture::TICEntry> replacement_output;
        if (native_upscale_input && network_skip_remaining > 0 && !stores.empty()) {
            if (const auto store = FindNativeUpscaleOutput(native_upscale_input, stores, image,
                                                           upscale_pair)) {
                replacement_input = native_upscale_input;
                replacement_output = image(*store);
            }
        }
        bool skipping{};
        if (reads.size() == 1 && stores.empty() && reads.front() == 0x58) {
            // Ocarina's movie network reads its colour at +0x58; anchoring the window there
            // keeps gameplay compute untouched.
            RememberNativeUpscaleInput();
            if (native_upscale_input) {
                network_skip_remaining = 32;
                skipping = true;
            }
        } else if (!replacement_input && network_skip_remaining > 0) {
            if (--network_skip_remaining == 0) {
                native_upscale_input.reset();
            }
            skipping = true;
        }
        if (replacement_input && replacement_output) {
            const auto surface = [](const Texture::TICEntry& tic)
                -> std::optional<Fermi2D::Surface> {
                using RTFormat = Tegra::RenderTargetFormat;
                Fermi2D::Surface result{};
                switch (tic.format) {
                case Texture::TextureFormat::B10G11R11:
                    result.format = RTFormat::B10G11R11_FLOAT;
                    break;
                case Texture::TextureFormat::R16G16B16A16:
                    result.format = RTFormat::R16G16B16A16_FLOAT;
                    break;
                case Texture::TextureFormat::A8B8G8R8:
                    result.format = RTFormat::A8B8G8R8_UNORM;
                    break;
                case Texture::TextureFormat::A2B10G10R10:
                    result.format = RTFormat::A2B10G10R10_UNORM;
                    break;
                default:
                    return std::nullopt;
                }
                if (tic.Address() == 0 || !tic.IsBlockLinear()) {
                    return std::nullopt;
                }
                result.linear = Fermi2D::MemoryLayout::BlockLinear;
                result.block_width.Assign(tic.block_width);
                result.block_height.Assign(tic.block_height);
                result.block_depth.Assign(tic.block_depth);
                result.depth = 1;
                result.width = tic.Width();
                result.height = tic.Height();
                result.addr_upper = static_cast<u32>(tic.Address() >> 32);
                result.addr_lower = static_cast<u32>(tic.Address());
                return result;
            };
            const auto source = surface(*replacement_input);
            const auto dest = surface(*replacement_output);
            if (source && dest) {
                // Does the program decode sRGB itself? (Ocarina's movie network does.)
                const bool decodes_srgb = [&] {
                    const GPUVAddr program = regs.code_loc.Address();
                    if (const auto it = native_srgb_cache.find(program);
                        it != native_srgb_cache.end()) {
                        return it->second;
                    }
                    std::array<u32, 0x400> block{};
                    bool threshold = false, exponent = false;
                    for (u64 offset = 0; offset < 0x20000 && !(threshold && exponent);
                         offset += sizeof(block)) {
                        if (!memory_manager.IsFullyMappedRange(program + offset, sizeof(block)))
                            break;
                        memory_manager.ReadBlock(program + offset, block.data(), sizeof(block));
                        for (size_t word = 0; word < block.size(); word += 4) {
                            const u32 opcode = block[word] & 0xfff;
                            threshold |= opcode == 0x434 && block[word + 1] == 0x292d292d;
                            exponent |= opcode == 0x832 && block[word + 1] == 0x40cc40cc;
                        }
                    }
                    const bool result = threshold && exponent;
                    native_srgb_cache.emplace(program, result);
                    return result;
                }();
                const Fermi2D::Config config{
                    .operation = decodes_srgb ? Fermi2D::Operation::SrcCopySrgbToLinear
                                              : Fermi2D::Operation::SrcCopy,
                    .filter = Fermi2D::Filter::Bilinear,
                    .must_accelerate = true,
                    .dst_x0 = 0,
                    .dst_y0 = 0,
                    .dst_x1 = static_cast<s32>(replacement_output->Width()),
                    .dst_y1 = static_cast<s32>(replacement_output->Height()),
                    .src_x0 = 0,
                    .src_y0 = 0,
                    .src_x1 = static_cast<s32>(replacement_input->Width()),
                    .src_y1 = static_cast<s32>(replacement_input->Height()),
                };
                const bool done = rasterizer->AccelerateSurfaceCopy(*source, *dest, config);
                LOG_DEBUG(HW_GPU,
                          "Native network pass {:#x} replaced by input copy {}->{} ({}): {}",
                          regs.code_loc.Address(), replacement_input->Address(),
                          replacement_output->Address(), decodes_srgb ? "sRGB" : "plain", done);
                native_upscale_input.reset();
                network_skip_remaining = 0;
                if (done) {
                    return true;
                }
                // Run the real pass, and the whole network on later frames.
                native_upscale_disabled = true;
                skipping = false;
            }
        }
        if (skipping) {
            return true;
        }
    }
    if (BypassOotBaseNetwork()) {
        return true;
    }
    if (!continuing && !dlss_chain.active &&
        Settings::GetCurrentProgramID() == VideoCommon::DlssContract::HogwartsProgramId &&
        ProcessOutputMotionChain(qmd)) {
        return true;
    }
    bool dispatched = true;
    try {
        rasterizer->DispatchCompute();
    } catch (const VideoCommon::FireEmblemUpscale::DispatchReplaced&) {
        return true;
    } catch (const Shader::Exception& error) {
        if (Common::DkbFrameTrace::Enabled()) {
            static thread_local Common::DkbFrameTrace::RateLimit limit;
            static thread_local u64 rejected{};
            ++rejected;
            if (limit.Ready(std::chrono::steady_clock::now())) {
                LOG_INFO(HW_GPU,
                         "DKB shader rejected stage=compute address={:#x} count={} reason={}",
                         regs.code_loc.Address() + launch_description.program_start, rejected,
                         error.what());
                rejected = 0;
            }
        }
        dlss_motion_vectors.reset();
        dlss_depth.reset();
        (void)fe_upscale_jitter.Take();
        static std::unordered_set<std::string> logged;
        if (logged.insert(error.what()).second) {
            LOG_ERROR(HW_GPU, "Native compute shader rejected: {}", error.what());
        }
        dispatched = false;
        if (dlss_chain.active) {
            ++dlss_chain.rejected;
        } else {
            const GPUVAddr program = regs.code_loc.Address() + launch_description.program_start;
            if (std::string_view{error.what()}.find("matrix multiply") != std::string_view::npos) {
                matrix_rejected_programs.insert(program);
            }
            if (matrix_rejected_programs.contains(program)) {
                DescribeNativeResources(qmd);
                // The console runs this on tensor cores; stand in with a plain upscale of its input.
                return UpscaleInsteadOfNativeProgram();
            }
        }
    }
    if (dlss_chain.output_pass) {
        if (Settings::GetCurrentProgramID() == VideoCommon::LegendsZA::ProgramId) {
            if (dispatched) {
                TryLegendsZAUpscale();
            }
            return dispatched;
        }
        if (Settings::GetCurrentProgramID() == VideoCommon::ScarletUpscale::ProgramId) {
            return TryScarletUpscale() || dispatched;
        }
        return FinishDlssEvaluation() || dispatched;
    }
    return dispatched;
}

namespace {
constexpr u32 DLSS_NETWORK_CLEAN_EVALUATIONS = 8;
/// Health checks in a row the network must pass before it is shown (about a second: a network that
/// goes bad does so within its first few evaluations), and fail to be dropped.
constexpr u32 DLSS_NETWORK_GOOD_CHECKS = 30;
constexpr u32 DLSS_NETWORK_BAD_CHECKS = 10;
/// Drops for mismatched output after which the network stays dropped: one that keeps going bad
/// would switch between it and the replacement upscale.
constexpr u32 DLSS_NETWORK_MAX_DROPS = 3;
/// A check fails when more than this percentage of its blocks is mismatched (working networks:
/// at most 0.2% on Fortune's Weave's title and Kunlun Base; frozen ones: 6-10%), or when any output
/// sample is NaN or infinite.
constexpr u32 DLSS_CHECK_MISMATCH_PERCENT = 3;
} // Anonymous namespace

/// Track captured network passes and return whether native dispatch should be skipped.
/// Spatial-only chains still dispatch natively and replace the display output afterward.
bool KeplerCompute::ProcessGameDlss(u64 program_id, u64 native_key) {
    namespace ZA = VideoCommon::LegendsZA;
    if (ZA::Matches(program_id, native_key)) {
        if (native_key == ZA::PrepassKey) {
            CaptureLegendsZAInputs();
        } else {
            dlss_chain.output_pass = true;
        }
        return false;
    }
    if (VideoCommon::ScarletUpscale::Matches(program_id, native_key)) {
        dlss_chain.output_pass = VideoCommon::ScarletUpscale::Enabled(
            Settings::values.game_dlss_network.GetValue(),
            std::getenv("EDEN_NX2_DLSS_REPLACEMENT"));
        return false;
    }
    using namespace VideoCommon::FireEmblemUpscale;
    const auto passes = CapturedPasses(program_id);
    if (!passes) {
        return false;
    }
    if (passes->spatial_only && (passes->IsPrepass(native_key) || native_key == passes->output)) {
        TraceDlssContract(native_key, false);
    }
    if (passes->IsPrepass(native_key)) {
        dlss_chain.spatial_only = passes->spatial_only;
        dlss_chain.render_region = passes->render_region;
        dlss_chain.adjacent_handles = passes->adjacent_handles;
        CaptureFireEmblemJitter();
        dlss_chain.active = true;
        dlss_chain.rejected = 0;
        dlss_chain.dispatches = 0;
        dlss_chain.pending.clear();
    }
    if (!dlss_chain.active) {
        return false;
    }
    dlss_chain.pending.insert(native_key);
    dlss_chain.output_pass = native_key == passes->output;
    if (dlss_chain.spatial_only) {
        return false;
    }
    const auto blocker = GameDlssBlocker();
    const bool replacement = dlss_chain.failure != VideoCore::GameDlssReason::None ||
                             blocker != VideoCore::GameDlssReason::None;
    // While the network recovers from mismatched output, its output pass runs, so the recheck in
    // FinishDlssEvaluation (after the dispatch) sees this frame's network output; the replacement
    // upscale then draws over it.
    const bool recheck_after_dispatch =
        dlss_chain.failure == VideoCore::GameDlssReason::OutputMismatch &&
        blocker == VideoCore::GameDlssReason::None && !DlssNetworkDroppedForGood();
    if (dlss_chain.output_pass) {
        return replacement && !recheck_after_dispatch && FinishDlssEvaluation();
    }
    // While the network can't be shown at all (turned off or replaced on request, resolution
    // scaling, no support), its own passes are skipped like a network dropped for good: the
    // replacement draws over their result anyway, and a pass that can't run (tensor operations
    // unavailable) would drop the prepass's jitter, motion vectors and depth the replacement needs.
    return (blocker != VideoCore::GameDlssReason::None || DlssNetworkDroppedForGood()) &&
           !passes->IsPrepass(native_key) && dlss_chain.programs.contains(native_key);
}

// The game's own DLSS network (its translated programs) is shown once every pass of an
// evaluation has run several times in a row and its output has passed several health checks in
// a row. Until then, when any pass can't run, and for the rest of the session once the network
// fails its checks, the replacement upscale draws over the output pass's result. The setting
// "Use the game's own DLSS" defaults off; an explicit native override enables it, while fsr/dlss
// overrides keep the replacement. The network's image sizes are fixed by the game, so it is used
// only without resolution scaling; its matrix multiplies need shaders 32 threads wide.
VideoCore::GameDlssReason KeplerCompute::GameDlssBlocker() const {
    using VideoCore::GameDlssReason;
    static const char* const option = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
    const bool forced_replacement = option && VideoCommon::FireEmblemUpscale::UseReplacement(
        VideoCommon::FireEmblemUpscale::ProgramId,
        VideoCommon::FireEmblemUpscale::OutputProgramKey, option);
    const bool forced_native = option && !forced_replacement;
    if (forced_replacement ||
        (!forced_native && !Settings::values.game_dlss_network.GetValue())) {
        return GameDlssReason::TurnedOff;
    }
    // NVIDIA DLSS, when turned on and running, comes first.
    if (rasterizer->UsesNvidiaDlss()) {
        return GameDlssReason::NvidiaDlss;
    }
    const auto& scale = Settings::values.resolution_info;
    if (scale.up_scale != 1 || scale.down_shift != 0) {
        return GameDlssReason::ResolutionScaling;
    }
    if (!rasterizer->SupportsGameDlssNetwork()) {
        return GameDlssReason::Unsupported;
    }
    return GameDlssReason::None;
}

bool KeplerCompute::DlssNetworkDroppedForGood() const {
    using VideoCore::GameDlssReason;
    return dlss_chain.failure != GameDlssReason::None &&
           (dlss_chain.failure != GameDlssReason::OutputMismatch ||
            dlss_chain.drops >= DLSS_NETWORK_MAX_DROPS);
}

// Checks the network's output against its input (on the GPU; the result arrives a few frames
// later) and drops the network after DLSS_NETWORK_BAD_CHECKS failed checks in a row: a network
// that produces NaN, freezes on an old image or draws garbage would otherwise stay on screen.
// Output with NaN drops it for the session. Mismatched output can be a moment the check misjudges
// or the network gets over (The Duskbloods' was dropped minutes into play, and the replacement
// upscale drew the rest of the session): the network keeps running behind the replacement upscale
// and is shown again once DLSS_NETWORK_GOOD_CHECKS checks in a row pass, until it has been dropped
// DLSS_NETWORK_MAX_DROPS times.
void KeplerCompute::CheckDlssNetwork() {
    dlss_chain.checked = rasterizer->CanProbeGameDlssOutput();
    if (!dlss_chain.checked) {
        return;
    }
    using VideoCommon::FireEmblemUpscale::FastFusionOutputInputOffset;
    using VideoCommon::FireEmblemUpscale::FastFusionOutputOffset;
    const u32 input_offset = dlss_chain.adjacent_handles ? FastFusionOutputInputOffset : 0x328;
    const u32 output_offset = dlss_chain.adjacent_handles ? FastFusionOutputOffset : 0x348;
    const u32 needed = std::max(input_offset, output_offset) + 4;
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    if (!(launch_description.const_buffer_enable_mask & 1) || cbuf.size.Value() < needed ||
        !memory_manager.IsFullyMappedRange(cbuf_address, needed)) {
        return;
    }
    const auto surface = [&](u32 offset) -> std::optional<Fermi2D::Surface> {
        const u32 tic_index = memory_manager.Read<u32>(cbuf_address + offset) & 0xfffff;
        if (tic_index > regs.tic.limit || !memory_manager.IsFullyMappedRange(
                regs.tic.Address() + u64{tic_index} * sizeof(Texture::TICEntry),
                sizeof(Texture::TICEntry))) {
            return std::nullopt;
        }
        const auto tic = GetTICEntry(tic_index);
        using RTFormat = Tegra::RenderTargetFormat;
        Fermi2D::Surface result{};
        switch (tic.format) {
        case Texture::TextureFormat::B10G11R11:
            result.format = RTFormat::B10G11R11_FLOAT;
            break;
        case Texture::TextureFormat::R16G16B16A16:
            result.format = RTFormat::R16G16B16A16_FLOAT;
            break;
        case Texture::TextureFormat::A8B8G8R8:
            result.format = RTFormat::A8B8G8R8_UNORM;
            break;
        case Texture::TextureFormat::A2B10G10R10:
            result.format = RTFormat::A2B10G10R10_UNORM;
            break;
        default:
            return std::nullopt;
        }
        if (tic.Address() == 0 || !tic.IsBlockLinear()) {
            return std::nullopt;
        }
        result.linear = Fermi2D::MemoryLayout::BlockLinear;
        result.block_width.Assign(tic.block_width);
        result.block_height.Assign(tic.block_height);
        result.block_depth.Assign(tic.block_depth);
        result.depth = 1;
        result.width = tic.Width();
        result.height = tic.Height();
        result.addr_upper = static_cast<u32>(tic.Address() >> 32);
        result.addr_lower = static_cast<u32>(tic.Address());
        return result;
    };
    const auto input = surface(input_offset);
    const auto output = surface(output_offset);
    if (!input || !output) {
        return;
    }
    // A dynamic resolution network renders a region of its input and upscales that region to the
    // whole output: compare only the region (all of the input would mismatch the output wherever
    // the region leaves stale pixels, and drop a working network).
    std::optional<std::array<u32, 2>> input_region;
    if (dlss_chain.render_region) {
        using namespace VideoCommon::FireEmblemUpscale;
        if (cbuf.size.Value() < RenderLastColumnOffset + 4 ||
            !memory_manager.IsFullyMappedRange(cbuf_address, RenderLastColumnOffset + 4)) {
            return;
        }
        const u32 width = memory_manager.Read<u32>(cbuf_address + RenderLastColumnOffset) + 1;
        const u32 height = memory_manager.Read<u32>(cbuf_address + RenderLastRowOffset) + 1;
        if (width == 0 || height == 0 || width > input->width || height > input->height) {
            return;
        }
        input_region = std::array{width, height};
    }
    const auto probe = rasterizer->ProbeGameDlssOutput(*input, *output, input_region);
    if (!probe) {
        return;
    }
    const bool invalid = probe->invalid_samples != 0;
    const bool mismatched = probe->mismatched * 100 > probe->blocks * DLSS_CHECK_MISMATCH_PERCENT;
    using VideoCore::GameDlssReason;
    if (!invalid && !mismatched) {
        ++dlss_chain.good_checks;
        dlss_chain.bad_checks = 0;
        if (dlss_chain.failure == GameDlssReason::OutputMismatch &&
            dlss_chain.good_checks >= DLSS_NETWORK_GOOD_CHECKS) {
            dlss_chain.failure = GameDlssReason::None;
            LOG_INFO(HW_GPU, "Game DLSS network: its output checks out again in {} checks in a row",
                     dlss_chain.good_checks);
        }
        return;
    }
    dlss_chain.good_checks = 0;
    if (++dlss_chain.bad_checks < DLSS_NETWORK_BAD_CHECKS) {
        return;
    }
    if (dlss_chain.failure == GameDlssReason::OutputMismatch && !invalid) {
        // Still mismatched while it runs behind the replacement upscale.
        return;
    }
    dlss_chain.failure =
        invalid ? GameDlssReason::InvalidOutput : GameDlssReason::OutputMismatch;
    if (!invalid) {
        ++dlss_chain.drops;
    }
    LOG_WARNING(HW_GPU,
                "Game DLSS network: {} in {} checks in a row (last: {}/{} blocks mismatched, worst "
                "{:.3f}, gain {:.3f}, {} invalid samples); the replacement upscale draws the output "
                "{}",
                VideoCore::GameDlssReasonText(dlss_chain.failure), dlss_chain.bad_checks,
                probe->mismatched, probe->blocks, probe->worst, probe->gain,
                probe->invalid_samples,
                DlssNetworkDroppedForGood() ? "from now on"
                                            : "until the network's output checks out again");
}

// Logs what draws the game's DLSS evaluation, when that changes.
void KeplerCompute::UpdateGameDlssStatus(bool complete, VideoCore::GameDlssReason blocker) {
    using VideoCore::GameDlssReason;
    using VideoCore::GameDlssState;
    VideoCore::GameDlssStatus shown{.state = GameDlssState::Checking};
    if (dlss_chain.native) {
        shown.state = GameDlssState::Network;
    } else if (dlss_chain.failure != GameDlssReason::None) {
        shown = {.state = GameDlssState::Replacement, .reason = dlss_chain.failure};
    } else if (blocker != GameDlssReason::None) {
        shown = {.state = GameDlssState::Replacement, .reason = blocker};
    } else if (!complete) {
        shown = {.state = GameDlssState::Replacement,
                 .reason = GameDlssReason::PassesCannotRun,
                 .rejected_passes = dlss_chain.rejected};
    }
    if (shown.state == dlss_chain.status.state && shown.reason == dlss_chain.status.reason &&
        shown.rejected_passes == dlss_chain.status.rejected_passes) {
        return;
    }
    // A failed check was logged as it happened; the network's start is logged above.
    if (shown.state == GameDlssState::Checking) {
        LOG_INFO(HW_GPU, "Game DLSS network: checking its output; the replacement upscale draws "
                         "meanwhile");
    } else if (shown.reason == GameDlssReason::PassesCannotRun) {
        LOG_INFO(HW_GPU,
                 "Game DLSS network: {} pass(es) can't run, the replacement upscale "
                 "draws the output",
                 shown.rejected_passes);
    } else if (shown.state == GameDlssState::Replacement && shown.reason != dlss_chain.failure) {
        LOG_INFO(HW_GPU, "Game DLSS network: {}, the replacement upscale draws the output",
                 VideoCore::GameDlssReasonText(shown.reason));
    }
    dlss_chain.status = shown;
}

// Ends this frame's DLSS evaluation at its output pass: either the network's own result stays,
// or the replacement upscale draws over it. Returns whether the replacement ran.
bool KeplerCompute::FinishDlssEvaluation() {
    dlss_chain.active = false;
    dlss_chain.output_pass = false;
    if (dlss_chain.spatial_only) {
        dlss_chain.pending.clear();
        using namespace VideoCommon::FireEmblemUpscale;
        if (UseReplacement(StarFoxProgramId, StarFoxOutputProgramKey,
                           std::getenv("EDEN_NX2_DLSS_REPLACEMENT"))) {
            return TryFireEmblemUpscale(false);
        }
        dlss_motion_vectors.reset();
        dlss_depth.reset();
        (void)fe_upscale_jitter.Take();
        return false;
    }
    dlss_chain.programs.insert(dlss_chain.pending.begin(), dlss_chain.pending.end());
    dlss_chain.pending.clear();
    const bool complete = dlss_chain.rejected == 0;
    dlss_chain.clean_evaluations = complete ? dlss_chain.clean_evaluations + 1 : 0;
    ++dlss_chain.evaluations;
    using VideoCore::GameDlssReason;
    const GameDlssReason blocker = GameDlssBlocker();
    const bool can_show =
        blocker == GameDlssReason::None && dlss_chain.failure == GameDlssReason::None;
    // Checked before the replacement upscale draws over the output, also while the network runs
    // behind it after mismatched output. Checks start over whenever the network can't run.
    const bool recheck = blocker == GameDlssReason::None &&
                         dlss_chain.failure == GameDlssReason::OutputMismatch &&
                         !DlssNetworkDroppedForGood();
    if (complete && (can_show || recheck)) {
        CheckDlssNetwork();
    } else {
        dlss_chain.good_checks = 0;
        dlss_chain.bad_checks = 0;
    }
    bool native = complete && can_show && dlss_chain.failure == GameDlssReason::None;
    if (!dlss_chain.native) {
        native = native && dlss_chain.clean_evaluations >= DLSS_NETWORK_CLEAN_EVALUATIONS &&
                 (!dlss_chain.checked || dlss_chain.good_checks >= DLSS_NETWORK_GOOD_CHECKS);
    }
    if (native != dlss_chain.native) {
        dlss_chain.native = native;
        if (native) {
            LOG_INFO(HW_GPU, "Game DLSS network: every pass runs{}, its own output is shown",
                     dlss_chain.checked ? " and its output checks out" : "");
        }
    }
    UpdateGameDlssStatus(complete, blocker);
    if (native) {
        dlss_motion_vectors.reset();
        dlss_depth.reset();
        (void)fe_upscale_jitter.Take();
        return false;
    }
    return TryFireEmblemUpscale();
}


bool KeplerCompute::EmulatesNativeTensorPrograms() const {
    // Donkey Kong Bananza's programs must run: rejected, they write nothing and the screen is
    // purple from its mode select on.
    constexpr u64 DonkeyKongBananzaProgramId = 0x040074A01BF12000ULL;
    const auto mode = Settings::values.tensor_programs.GetValue();
    return Settings::GetCurrentProgramID() == DonkeyKongBananzaProgramId ||
           mode == Settings::TensorPrograms::Native ||
           (mode == Settings::TensorPrograms::Auto && rasterizer->EmulatesNativeTensorPrograms());
}

// Title 4's upscaler reads the tonemapped frame through the texture handle at cbuf0+0x90 and
// writes the output resolution image through the surface handle at cbuf0+0xa0 (from its
// TLD/SUST operands). Kirby Air Riders' reads a 2048x1152 image at cbuf0+0x80 and writes a
// 2560x1440 one at +0x90; Fire Emblem: Fortune's Weave's DLSS network ends with a pass that reads
// the input colour through cbuf0+0x328 and writes the DLSS output through cbuf0+0x348 (B10G11R11;
// 720p to 1440p docked). Blit one to the other with bilinear filtering when both are plain 2D
// images of the same format and the output is larger: title 4's slots first, then Fortune's
// Weave's, else the first two handles in cbuf0+0x80..0x11c that form such a pair.
bool KeplerCompute::UpscaleInsteadOfNativeProgram() {
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const auto image = [&](u32 offset) -> std::optional<Texture::TICEntry> {
        const u32 tic_index = memory_manager.Read<u32>(cbuf_address + offset) & 0xfffff;
        if (tic_index > regs.tic.limit) return std::nullopt;
        return GetTICEntry(tic_index);
    };
    const auto upscale_pair = [](const std::optional<Texture::TICEntry>& from,
                                 const std::optional<Texture::TICEntry>& to) {
        return from && to && from->format == to->format && from->Address() != 0 &&
               to->Address() != 0 && to->Width() > from->Width() && from->IsBlockLinear() &&
               to->IsBlockLinear();
    };
    std::optional<Texture::TICEntry> input, output;
    bool fortunes_weave = false;
    bool rgb9e5_pair = false;
    // Ocarina's pair is looked for first: its constant buffer can hold stale handles at title 4's
    // and Fortune's Weave's slots (a 128x72 B10G11R11 image at +0x328 with a 1920x1080 one at
    // +0x348), which those checks took for an upscale and blitted a near-black frame.
    {
        // Ocarina of Time's gameplay network reads the frame packed as RGB9E5, each channel the
        // square root of the tonemapped value, and writes a B10G11R11 image at least as wide. Its constant buffer keeps stale handles (a bloom level
        // at +0xa0) that the scan below pairs with the output, so this pair goes first: the widest
        // B10G11R11 image when nothing in the pass is wider, from the widest RGB9E5 image of the
        // same aspect at most 4x narrower.
        const u32 limit = (std::min)(cbuf.size.Value(), 0x200U);
        u32 widest = 0;
        boost::container::small_vector<Texture::TICEntry, 8> outputs;
        for (u32 offset = 0; offset + 4 <= limit; offset += 4) {
            const auto tic = memory_manager.Read<u32>(cbuf_address + offset) != 0 ? image(offset)
                                                                                     : std::nullopt;
            if (!tic || tic->Address() == 0 || !tic->IsBlockLinear()) continue;
            // Only the pair's own formats count: the constant buffer also keeps stale handles of
            // other passes (a 2560x1440 A8B8G8R8 image from the title network at +0xb8, for one),
            // and one wider than the output used to reject the pair, leaving the output black.
            if (tic->format == Texture::TextureFormat::B10G11R11 ||
                tic->format == Texture::TextureFormat::E5B9G9R9) {
                widest = (std::max)(widest, tic->Width());
            }
            if (tic->format == Texture::TextureFormat::B10G11R11) {
                outputs.push_back(*tic);
            }
            if (tic->format == Texture::TextureFormat::E5B9G9R9 &&
                (!input || tic->Width() > input->Width())) {
                input = tic;
            }
        }
        // Ocarina's gameplay network keeps its input at cbuf0+0xc0 and its output at +0xd0. Other
        // B10G11R11 handles in the buffer can be as wide (the scene target the packed frame
        // aliases, an item-get pass's target), and picking one of them left the presented output
        // black for seconds. Use those slots when they hold such a pair.
        if (const auto slot_in = image(0xc0), slot_out = image(0xd0);
            slot_in && slot_out && slot_in->format == Texture::TextureFormat::E5B9G9R9 &&
            slot_out->format == Texture::TextureFormat::B10G11R11 && slot_in->Address() != 0 &&
            slot_out->Address() != 0 && slot_in->Address() != slot_out->Address() &&
            slot_in->IsBlockLinear() && slot_out->IsBlockLinear()) {
            input = slot_in;
            outputs.clear();
            outputs.push_back(*slot_out);
            widest = (std::max)(slot_in->Width(), slot_out->Width());
        }
        // Otherwise the widest B10G11R11 image that is not the input's own memory (the packed
        // frame aliases the scene's render target; a blit onto itself leaves the output black).
        for (const Texture::TICEntry& candidate : outputs) {
            if (input && candidate.Address() == input->Address()) continue;
            if (!output || candidate.Width() > output->Width()) {
                output = candidate;
            }
        }
        rgb9e5_pair = [&] {
            if (!input || !output || output->Width() != widest || input->Width() > widest ||
                4 * input->Width() < widest) {
                return false;
            }
            const u64 cross_a = u64{input->Width()} * output->Height();
            const u64 cross_b = u64{output->Width()} * input->Height();
            return (std::max)(cross_a, cross_b) - (std::min)(cross_a, cross_b) <= cross_b / 50;
        }();
        if (!rgb9e5_pair) {
            input.reset();
            output.reset();
        }
    }
    if (!rgb9e5_pair) {
        input = image(0x90);
        output = image(0xa0);
        if (!upscale_pair(input, output)) {
            input = image(0x328);
            output = image(0x348);
            fortunes_weave = upscale_pair(input, output);
        }
        if (!upscale_pair(input, output)) {
            input.reset();
            output.reset();
        }
    }
    if (!input) {
        for (u32 first = 0x80; first < 0x120 && !input; first += 4) {
            const auto from = memory_manager.Read<u32>(cbuf_address + first) != 0 ? image(first)
                                                                                    : std::nullopt;
            for (u32 second = first + 4; from && second < 0x120; second += 4) {
                if (memory_manager.Read<u32>(cbuf_address + second) == 0) continue;
                const auto to = image(second);
                if (upscale_pair(from, to)) {
                    input = from;
                    output = to;
                    break;
                }
            }
        }
    }
    if (!input || !output)
        return false;
    using RTFormat = Tegra::RenderTargetFormat;
    const auto rt_format = [](Texture::TextureFormat format) -> std::optional<RTFormat> {
        switch (format) {
        case Texture::TextureFormat::A2B10G10R10: return RTFormat::A2B10G10R10_UNORM;
        case Texture::TextureFormat::A8B8G8R8: return RTFormat::A8B8G8R8_UNORM;
        case Texture::TextureFormat::B10G11R11: return RTFormat::B10G11R11_FLOAT;
        case Texture::TextureFormat::R16G16B16A16: return RTFormat::R16G16B16A16_FLOAT;
        case Texture::TextureFormat::E5B9G9R9: return RTFormat::E5B9G9R9_FLOAT;
        default: return std::nullopt;
        }
    };
    if (!rt_format(input->format) || !rt_format(output->format))
        return false;
    const auto surface = [&](const Texture::TICEntry& tic) {
        Fermi2D::Surface result{};
        result.format = *rt_format(tic.format);
        result.linear = Fermi2D::MemoryLayout::BlockLinear;
        result.block_width.Assign(tic.block_width);
        result.block_height.Assign(tic.block_height);
        result.block_depth.Assign(tic.block_depth);
        result.depth = 1;
        result.width = tic.Width();
        result.height = tic.Height();
        result.addr_upper = static_cast<u32>(tic.Address() >> 32);
        result.addr_lower = static_cast<u32>(tic.Address());
        return result;
    };
    // Title 4's program ends by decoding its result from sRGB to linear (the 0.04045 threshold
    // and the 2.4 exponent as half-precision immediates of HSETP2 and HMUL2). The copy of its
    // sRGB input left the frame gamma-encoded twice, washed out: decode in the copy when the
    // program does.
    static std::unordered_map<GPUVAddr, bool> decodes_srgb;
    const GPUVAddr program = regs.code_loc.Address();
    const auto [known, inserted] = decodes_srgb.try_emplace(program, false);
    if (inserted) {
        bool threshold = false, exponent = false;
        std::array<u32, 0x400> block{};
        for (u64 offset = 0; offset < 0x20000 && !(threshold && exponent); offset += sizeof(block)) {
            if (!memory_manager.IsFullyMappedRange(program + offset, sizeof(block))) break;
            memory_manager.ReadBlock(program + offset, block.data(), sizeof(block));
            for (size_t word = 0; word < block.size(); word += 4) {
                const u32 opcode = block[word] & 0xfff;
                threshold |= opcode == 0x434 && block[word + 1] == 0x292d292d;
                exponent |= opcode == 0x832 && block[word + 1] == 0x40cc40cc;
            }
        }
        known->second = threshold && exponent;
        LOG_INFO(HW_GPU, "Upscale fallback for program {:#x}: {}", program,
                 known->second ? "decodes sRGB like the program" : "plain copy");
    }
    const Fermi2D::Config config{
        .operation = rgb9e5_pair      ? Fermi2D::Operation::SrcCopySquare
                     : known->second ? Fermi2D::Operation::SrcCopySrgbToLinear
                                     : Fermi2D::Operation::SrcCopy,
        .filter = Fermi2D::Filter::Bilinear,
        .must_accelerate = true,
        .dst_x0 = 0,
        .dst_y0 = 0,
        .dst_x1 = static_cast<s32>(output->Width()),
        .dst_y1 = static_cast<s32>(output->Height()),
        .src_x0 = 0,
        .src_y0 = 0,
        .src_x1 = static_cast<s32>(input->Width()),
        .src_y1 = static_cast<s32>(input->Height()),
    };
    // Debug: does the input hold anything? Download it once and count non-zero words.
    static const u32 sample_at = [] {
        const char* value = std::getenv("EDEN_NX2_SAMPLE_AT");
        return value ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 20U;
    }();
    if (static u32 sampled{}; sampled++ == sample_at) {
        const auto sample = [&](const Texture::TICEntry& tic) {
            const u64 size = u64{tic.Width()} * tic.Height() * 4;
            if (const auto device = memory_manager.GpuToCpuAddress(tic.Address())) {
                rasterizer->FlushRegion(*device, size, VideoCommon::CacheType::All);
            }
            u32 nonzero{}, samples{};
            u64 sum{};
            for (u64 offset = 0; offset < size; offset += 4096 + 4) {
                const u32 word = memory_manager.Read<u32>(tic.Address() + offset);
                ++samples;
                nonzero += word != 0;
                sum += (word & 0x3ff) + ((word >> 10) & 0x3ff) + ((word >> 20) & 0x3ff);
            }
            LOG_INFO(HW_GPU, "Upscale fallback image {:#x}: {}/{} sampled words non-zero, mean channel {}",
                     tic.Address(), nonzero, samples, samples ? sum / (samples * 3) : 0);
        };
        sample(*input);
        sample(*output);
        // Every 2560x1440 target the in-game passes draw to (from EDEN_NX2_RT_TRACE).
        for (const GPUVAddr address : {0x8116a03000ULL, 0x8117ae5000ULL, 0x8114b62000ULL,
                                       0x8115a63000ULL, 0x8117904000ULL, 0x8114a02000ULL}) {
            Texture::TICEntry fake = *input;
            const u64 size = 2560ULL * 1440 * 4;
            if (const auto device = memory_manager.GpuToCpuAddress(address)) {
                rasterizer->FlushRegion(*device, size, VideoCommon::CacheType::All);
            }
            u32 nonzero{}, samples{}, distinct{};
            u32 last{};
            for (u64 offset = 0; offset < size; offset += 4096 + 4) {
                const u32 word = memory_manager.Read<u32>(address + offset);
                ++samples;
                nonzero += word != 0;
                distinct += word != last;
                last = word;
            }
            LOG_INFO(HW_GPU, "Upscale fallback target {:#x}: {}/{} non-zero, {} changes", address, nonzero,
                     samples, distinct);
            (void)fake;
        }
    }
    auto source = surface(*input);
    // EDEN_NX2_UPSCALE_SOURCE=<gpu address>: blit from another same-sized image (debug aid).
    if (static const u64 override_source = [] {
            const char* value = std::getenv("EDEN_NX2_UPSCALE_SOURCE");
            return value ? std::strtoull(value, nullptr, 16) : 0ULL;
        }();
        override_source != 0) {
        source.addr_upper = static_cast<u32>(override_source >> 32);
        source.addr_lower = static_cast<u32>(override_source);
        if (const char* value = std::getenv("EDEN_NX2_UPSCALE_SOURCE_FORMAT")) {
            source.format = static_cast<RTFormat>(std::strtoul(value, nullptr, 16));
        }
    }
    // Fortune's Weave: a temporal upscale along its motion vectors that undoes this frame's camera
    // jitter (both from the frame's first DLSS pass) and accumulates the frames as DLSS would.
    // EDEN_NX2_TEMPORAL_UPSCALE=0 blits instead.
    const auto upscale_temporally = [&] {
        static const bool enabled = [] {
            const char* value = std::getenv("EDEN_NX2_TEMPORAL_UPSCALE");
            return value == nullptr || std::string_view{value} != "0";
        }();
        if (!fortunes_weave || !enabled || !dlss_motion_vectors ||
            dlss_motion_color != input->Address())
            return false;
        Fermi2D::Surface motion = surface(*dlss_motion_vectors);
        motion.format = RTFormat::R16G16_FLOAT;
        return rasterizer->AccelerateTemporalUpscale(source, surface(*output), motion,
                                                     dlss_depth ? &*dlss_depth : nullptr,
                                                     dlss_jitter, {1.0f, 1.0f});
    };
    const bool done = upscale_temporally() ||
                      rasterizer->AccelerateSurfaceCopy(source, surface(*output), config);
    if (static u32 checked{}; checked++ == sample_at) {
        const u64 size = u64{output->Width()} * output->Height() * 4;
        if (const auto device = memory_manager.GpuToCpuAddress(output->Address())) {
            rasterizer->FlushRegion(*device, size, VideoCommon::CacheType::All);
        }
        u32 nonzero{}, samples{}, changes{}, last{};
        for (u64 offset = 0; offset < size; offset += 4096 + 4) {
            const u32 word = memory_manager.Read<u32>(output->Address() + offset);
            ++samples;
            nonzero += word != 0;
            changes += word != last;
            last = word;
        }
        LOG_INFO(HW_GPU, "Upscale fallback output after blit: {}/{} non-zero, {} changes", nonzero, samples,
                 changes);
    }
    // Debug: trace the draws that follow one upscale (EDEN_NX2_RT_TRACE_AFTER_UPSCALE).
    static const u32 trace_at = [] {
        const char* value = std::getenv("EDEN_NX2_TRACE_AFTER_UPSCALE");
        return value ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 30U;
    }();
    if (static u32 count{}; ++count == trace_at) g_nx2_trace_draws_after_upscale = 40;
    static u32 logged{};
    if (logged++ < 4) {
        LOG_INFO(HW_GPU, "Upscale fallback {:#x} {}x{} block {}/{}/{} -> {:#x} {}x{} block {}/{}/{} levels {}: {}",
                 input->Address(), input->Width(), input->Height(), input->block_width.Value(),
                 input->block_height.Value(), input->block_depth.Value(), output->Address(),
                 output->Width(), output->Height(), output->block_width.Value(),
                 output->block_height.Value(), output->block_depth.Value(), output->max_mip_level.Value(),
                 done ? "blitted" : "not accelerated");
    }
    return done;
}

// Logs the images a rejected program's handles (constant bank 0, bytes 0x80-0x11c) point to, so a
// substitute (e.g. an upscale blit for a tensor-core pass) can find its inputs and output.
void KeplerCompute::DescribeNativeResources(const NativeQmdScheduler::Descriptor& qmd) {
    static u32 described{};
    if (described++ >= 2) return;
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    LOG_INFO(HW_GPU, "Native resources: cbuf0 {:#x} size {:#x}, grid {}x{}x{}, block {}x{}x{}, tic pool {:#x}",
             cbuf_address, cbuf.size.Value(), qmd[12], qmd[13] & 0xffff, qmd[14] & 0xffff,
             launch_description.block_dim_x.Value(), launch_description.block_dim_y.Value(),
             launch_description.block_dim_z.Value(), regs.tic.Address());
    for (u32 offset = 0x80; offset < 0x120; offset += 4) {
        const u32 handle = memory_manager.Read<u32>(cbuf_address + offset);
        const u32 tic_index = handle & 0xfffff;
        if (handle == 0 || tic_index > regs.tic.limit) continue;
        const auto tic = GetTICEntry(tic_index);
        LOG_INFO(HW_GPU, "  handle @{:#x} = {:#x}: tic {} address {:#x} {}x{} format {:#x} types {}/{}/{}/{}",
                 offset, handle, tic_index, tic.Address(), tic.Width(), tic.Height(),
                 static_cast<u32>(tic.format.Value()), static_cast<u32>(tic.r_type.Value()),
                 static_cast<u32>(tic.g_type.Value()), static_cast<u32>(tic.b_type.Value()),
                 static_cast<u32>(tic.a_type.Value()));
    }
}

std::optional<Texture::TICEntry> KeplerCompute::ConstBuffer0Image(u32 offset) const {
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    if (!(launch_description.const_buffer_enable_mask & 1) || cbuf.size.Value() < offset + 4 ||
        !memory_manager.IsFullyMappedRange(cbuf_address + offset, 4)) {
        return std::nullopt;
    }
    const u32 tic_index = memory_manager.Read<u32>(cbuf_address + offset) & 0xfffff;
    if (tic_index > regs.tic.limit ||
        !memory_manager.IsFullyMappedRange(regs.tic.Address() +
                                               u64{tic_index} * sizeof(Texture::TICEntry),
                                           sizeof(Texture::TICEntry))) {
        return std::nullopt;
    }
    return GetTICEntry(tic_index);
}

/// Identify a known 1.0.0 output pass before shader translation can reject it.
/// The first word is a quick filter. The full native key must match before replacing the pass.
bool KeplerCompute::BypassOotBaseNetwork() {
    using namespace VideoCommon::OotNetwork;
    const u64 program_id = Settings::GetCurrentProgramID();
    if (!BypassEnabled(program_id)) {
        return false;
    }
    const GPUVAddr program = regs.code_loc.Address() + launch_description.program_start;
    if (!memory_manager.IsFullyMappedRange(program, sizeof(u32))) {
        return false;
    }
    const u32 first_word = memory_manager.Read<u32>(program);
    // Several output programs start with the same instruction.
    for (const auto& candidate : BaseOutputPrograms) {
        if (candidate.first_word != first_word ||
            !memory_manager.IsFullyMappedRange(program, candidate.size)) {
            continue;
        }
        std::vector<Shader::Ampere::Instruction> code(candidate.size /
                                                     sizeof(Shader::Ampere::Instruction));
        memory_manager.ReadBlock(program, code.data(), candidate.size);
        if (Shader::Ampere::NativeProgramKey(code) == candidate.key) {
            return BypassOotNetwork(program_id, candidate.key);
        }
    }
    return false;
}

/// Replace a known output pass with a copy of the latest tonemapped image, using scaling for the
/// base game. The update's network passes may be skipped after a successful replacement.
bool KeplerCompute::BypassOotNetwork(u64 program_id, u64 native_key) {
    using namespace VideoCommon::OotNetwork;
    if (!BypassEnabled(program_id)) {
        return false;
    }
    auto* const bypass = rasterizer->OotNetworkBypass();
    if (!bypass) {
        return false;
    }
    // The first passes are skipped only while the output pass is being replaced, so a failed
    // replacement brings the whole network back next frame. The game can also finish a frame with
    // an output program this does not replace (#1688), which would read the skipped network's
    // stale result every frame: a skip that no replacement followed brings the network back too.
    if (native_key == PrepassProgramKey) {
        if (bypass->output_pending.exchange(false, std::memory_order_relaxed) &&
            bypass->output_replaced.exchange(false, std::memory_order_relaxed)) {
            static bool logged = false;
            if (!std::exchange(logged, true)) {
                LOG_INFO(HW_GPU,
                         "Ocarina of Time: the network's output pass was not replaced; running "
                         "the network (first program after it: {:016x})",
                         bypass->after_network.load(std::memory_order_relaxed));
            }
        }
        const bool skip = bypass->output_replaced.load(std::memory_order_relaxed);
        bypass->output_pending.store(skip, std::memory_order_relaxed);
        return skip;
    }
    if (ShouldSkipUnusedDispatch(native_key,
                                 bypass->output_replaced.load(std::memory_order_relaxed),
                                 bypass->output_pending.load(std::memory_order_relaxed))) {
        static bool logged = false;
        if (!std::exchange(logged, true)) {
            LOG_INFO(HW_GPU, "Skipping unused AA dispatch {:016x} after output replacement",
                     native_key);
        }
        return true;
    }
    if (native_key == NetworkProgramKey) {
        bypass->after_network.store(0, std::memory_order_relaxed);
        return bypass->output_replaced.load(std::memory_order_relaxed);
    }
    const bool base_output = std::ranges::find(BaseOutputPrograms, native_key,
                                              &BaseOutputProgram::key) != BaseOutputPrograms.end();
    if (native_key != OutputProgramKey && !base_output) {
        u64 none = 0;
        bypass->after_network.compare_exchange_strong(none, native_key, std::memory_order_relaxed);
        return false;
    }
    // The update's output pass samples the HDR scene the tonemap pass reads (B10G11R11 memory
    // through an E5B9G9R9 descriptor, see TryOcarinaUpscale), so copying it would skip the
    // tonemap. The copy reads the latest draw of the input's size since the last output pass
    // instead: that is the tonemap, drawn after the scene, whichever shader draws it.
    const auto input = ConstBuffer0Image(InputImageHandleOffset);
    const auto output = ConstBuffer0Image(OutputImageHandleOffset);
    const auto valid = [](const std::optional<Texture::TICEntry>& image) {
        return image && image->Address() != 0 && image->IsBlockLinear() && image->Width() != 0 &&
               image->Height() != 0;
    };
    Maxwell3D::Regs::RenderTargetConfig tonemapped{};
    {
        std::scoped_lock lock{bypass->mutex};
        if (bypass->latest_address.exchange(0, std::memory_order_relaxed) != 0) {
            tonemapped = bypass->latest_draw;
        }
    }
    const Texture::TextureFormat input_format =
        input ? input->format.Value() : Texture::TextureFormat{};
    const bool images_valid = valid(input) && valid(output) &&
                              (input_format == Texture::TextureFormat::B10G11R11 ||
                               input_format == Texture::TextureFormat::E5B9G9R9) &&
                              output->format == Texture::TextureFormat::B10G11R11;
    // Draws are matched against the previous output pass's images, so the first one only learns
    // them.
    const bool learned = bypass->input_width.load(std::memory_order_relaxed) != 0;
    if (images_valid) {
        bypass->input_width.store(input->Width(), std::memory_order_relaxed);
        bypass->input_height.store(input->Height(), std::memory_order_relaxed);
        bypass->output_address.store(output->Address(), std::memory_order_relaxed);
    }
    if (!images_valid || tonemapped.Address() == 0 || tonemapped.Address() == output->Address() ||
        tonemapped.width > output->Width() || tonemapped.height > output->Height()) {
        bypass->output_replaced.store(false, std::memory_order_relaxed);
        static bool warned = false;
        if ((learned || !images_valid) && !std::exchange(warned, true)) {
            const auto size = [](const std::optional<Texture::TICEntry>& image) {
                return image ? fmt::format("{}x{} format {:#x}", image->Width(), image->Height(),
                                           static_cast<u32>(image->format.Value()))
                             : std::string{"unreadable"};
            };
            LOG_WARNING(HW_GPU,
                        "Ocarina of Time: unexpected network images; not replaced (tonemapped "
                        "{:#x} {}x{}, input {}, output {})",
                        tonemapped.Address(), tonemapped.width, tonemapped.height, size(input),
                        size(output));
        }
        return false;
    }
    Fermi2D::Surface destination{};
    destination.format = Tegra::RenderTargetFormat::B10G11R11_FLOAT;
    destination.linear = Fermi2D::MemoryLayout::BlockLinear;
    destination.block_width.Assign(output->block_width);
    destination.block_height.Assign(output->block_height);
    destination.block_depth.Assign(output->block_depth);
    destination.depth = 1;
    destination.width = output->Width();
    destination.height = output->Height();
    destination.addr_upper = static_cast<u32>(output->Address() >> 32);
    destination.addr_lower = static_cast<u32>(output->Address());
    Fermi2D::Surface source = destination;
    source.width = tonemapped.width;
    source.height = tonemapped.height;
    source.block_width.Assign(tonemapped.tile_mode.block_width);
    source.block_height.Assign(tonemapped.tile_mode.block_height);
    source.block_depth.Assign(tonemapped.tile_mode.block_depth);
    source.addr_upper = tonemapped.address_high;
    source.addr_lower = tonemapped.address_low;
    const s32 width = static_cast<s32>(output->Width());
    const s32 height = static_cast<s32>(output->Height());
    const bool scaled = source.width != destination.width || source.height != destination.height;
    const Fermi2D::Config config{
        .operation = Fermi2D::Operation::SrcCopy,
        .filter = (base_output || scaled) ? Fermi2D::Filter::Bilinear : Fermi2D::Filter::Point,
        .must_accelerate = true,
        .dst_x0 = 0,
        .dst_y0 = 0,
        .dst_x1 = width,
        .dst_y1 = height,
        .src_x0 = 0,
        .src_y0 = 0,
        .src_x1 = static_cast<s32>(source.width),
        .src_y1 = static_cast<s32>(source.height),
    };
    const bool copied = rasterizer->AccelerateSurfaceCopy(source, destination, config);
    bypass->output_replaced.store(copied, std::memory_order_relaxed);
    bypass->output_pending.store(false, std::memory_order_relaxed);
    static bool logged = false;
    if (!std::exchange(logged, true)) {
        LOG_INFO(HW_GPU,
                 "Ocarina of Time: anti-aliasing network bypassed ({}): "
                 "shader {:016x}, {:#x} {}x{} (input {:#x}) -> {:#x} {}x{}",
                 copied ? "copy of the tonemapped image" : "copy failed", native_key,
                 tonemapped.Address(), source.width, source.height, input->Address(),
                 output->Address(), width, height);
    }
    return copied;
}

std::atomic<u32> g_nx2_trace_draws_after_upscale{};

// The cbuf0 byte offsets of the texture handles a native program reads (TEX, TLD, TLD4, TXD) and
// the surface handles it stores to (SUST.P), from its code up to the first unconditional EXIT.
const std::pair<std::vector<u32>, std::vector<u32>>& KeplerCompute::NativeImageHandles(
    GPUVAddr program) {
    if (last_native_handles && program == last_native_handles_program) {
        return *last_native_handles;
    }
    if (const auto it = native_image_handles_cache.find(program);
        it != native_image_handles_cache.end()) {
        last_native_handles_program = program;
        last_native_handles = &it->second;
        return it->second;
    }
    std::pair<std::vector<u32>, std::vector<u32>> handles;
    const auto add = [](std::vector<u32>& list, u32 offset) {
        if (std::find(list.begin(), list.end(), offset) == list.end()) list.push_back(offset);
    };
    std::array<u32, 0x400> block{};
    bool exited = false;
    for (u64 offset = 0; offset < 0x40000 && !exited; offset += sizeof(block)) {
        if (!memory_manager.IsFullyMappedRange(program + offset, sizeof(block))) break;
        memory_manager.ReadBlock(program + offset, block.data(), sizeof(block));
        for (size_t word = 0; word < block.size() && !exited; word += 4) {
            const u32 opcode = block[word] & 0xfff;
            const u32 binding = (block[word + 1] >> 22) & 0x1f;
            const u32 handle = ((block[word + 1] >> 8) & 0x3fff) * 4;
            switch (opcode) {
            case 0xb60: case 0xb63: case 0xb66: case 0xb6d:
                if (binding == 0) add(handles.first, handle);
                break;
            case 0xb9b:
                if (binding == 0) add(handles.second, handle);
                break;
            case 0x94d: // EXIT, unconditional when guarded by PT
                exited = ((block[word] >> 12) & 0xf) == 7;
                break;
            default:
                break;
            }
        }
    }
    const auto& stored =
        native_image_handles_cache.emplace(program, std::move(handles)).first->second;
    last_native_handles_program = program;
    last_native_handles = &stored;
    return stored;
}

void KeplerCompute::RememberNativeUpscaleInput() {
    native_upscale_input.reset();
    const auto& [reads, stores] = NativeImageHandles(regs.code_loc.Address());
    // An image-fed matrix pass writes its intermediate results to buffers. Retain its colour
    // input: the final pass's sampled image is another intermediate that a skipped network never
    // produced (Ocarina's movie network reads its colour at +0x58).
    if (reads.size() != 1 || !stores.empty()) return;
    const auto& cbuf = launch_description.const_buffer_config[0];
    if (reads.front() + sizeof(u32) > cbuf.size.Value()) return;
    const GPUVAddr address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const u32 handle = memory_manager.Read<u32>(address + reads.front());
    if (handle == 0 || (handle & 0xfffff) > regs.tic.limit) return;
    const auto input = GetTICEntry(handle & 0xfffff);
    if (input.Address() != 0 && input.IsBlockLinear() && input.Width() >= 64 &&
        input.Height() >= 64) {
        native_upscale_input = input;
    }
}

// Fire Emblem: Fortune's Weave's first DLSS pass (rejected, before the network) has the input colour
// at cbuf0+0x278, its motion vectors (R16G16 float, the input's size) at +0x290, its depth (Z32, the
// input's size) at +0x298 and this frame's camera jitter (x, y; input pixels, Halton bases 2 and 3
// less 0.5) at +0x1b0.
void KeplerCompute::RememberDlssMotionVectors() {
    dlss_motion_vectors.reset();
    dlss_depth.reset();
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr cbuf_address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    if (!(launch_description.const_buffer_enable_mask & 1) || cbuf.size.Value() < 0x294 ||
        !memory_manager.IsFullyMappedRange(cbuf_address, cbuf.size.Value())) {
        return;
    }
    const auto entry = [&](u32 tic_index) -> std::optional<Texture::TICEntry> {
        if (tic_index > regs.tic.limit || !memory_manager.IsFullyMappedRange(
                regs.tic.Address() + u64{tic_index} * sizeof(Texture::TICEntry),
                sizeof(Texture::TICEntry))) {
            return std::nullopt;
        }
        return GetTICEntry(tic_index);
    };
    const auto image = [&](u32 offset) {
        return entry(memory_manager.Read<u32>(cbuf_address + offset) & 0xfffff);
    };
    const u32 color_index =
        memory_manager.Read<u32>(cbuf_address + (dlss_chain.adjacent_handles ? 0x328 : 0x278)) & 0xfffff;
    const auto color = entry(color_index);
    const auto motion = dlss_chain.adjacent_handles ? entry(color_index + 2) : image(0x290);
    // A game that renders a region of its targets (The Duskbloods) draws it on the same pixel grid
    // in targets of other sizes: in handheld mode its motion and depth are 1536x864 against a
    // 1920x1080 colour. The upscale checks the region fits them.
    const auto same_grid = [&](const Texture::TICEntry& other) {
        return dlss_chain.render_region ||
               (other.Width() == color->Width() && other.Height() == color->Height());
    };
    if (!color || !motion || color->format != Texture::TextureFormat::B10G11R11 ||
        motion->format != Texture::TextureFormat::R16G16 || motion->Address() == 0 ||
        !same_grid(*motion) || !motion->IsBlockLinear())
        return;
    dlss_motion_vectors = *motion;
    dlss_motion_color = color->Address();
    const u32 depth_offset = dlss_chain.render_region ? 0x288 : 0x298;
    const auto depth = dlss_chain.adjacent_handles     ? entry(color_index + 1)
                       : cbuf.size.Value() >= 0x29c ? image(depth_offset)
                                                    : std::nullopt;
    if (!depth || depth->Address() == 0 || !same_grid(*depth) || !depth->IsBlockLinear()) {
        return;
    }
    // The texture cache's mapping for this TIC, so both accept the same depths. The TIC comes from
    // the guest, so an unknown tuple is skipped instead of asserting.
    const auto depth_format = VideoCommon::TryPixelFormatFromTextureInfo(
        depth->format, depth->r_type, depth->g_type, depth->b_type, depth->a_type,
        depth->srgb_conversion != 0);
    if (depth_format && VideoCommon::DlssContract::IsUpscalerDepthFormat(*depth_format)) {
        dlss_depth = *depth;
    }
}

void KeplerCompute::CaptureFireEmblemJitter() {
    using namespace VideoCommon::FireEmblemUpscale;
    (void)fe_upscale_jitter.Take();
    dlss_motion_vectors.reset();
    dlss_depth.reset();
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const u32 color_offset = dlss_chain.adjacent_handles ? OutputColorInputOffset : PrepassColorOffset;
    const u32 jitter_offset = dlss_chain.adjacent_handles ? FastFusionJitterOffset : JitterOffset;
    const u32 needed = std::max(color_offset + 4, jitter_offset + 8);
    if (!(launch_description.const_buffer_enable_mask & 1) || cbuf.size.Value() < needed ||
        !memory_manager.IsFullyMappedRange(address, needed)) {
        return;
    }
    const u32 index = memory_manager.Read<u32>(address + color_offset) & 0xfffff;
    if (index > regs.tic.limit || !memory_manager.IsFullyMappedRange(
            regs.tic.Address() + u64{index} * sizeof(Texture::TICEntry), sizeof(Texture::TICEntry))) {
        return;
    }
    const auto color = GetTICEntry(index);
    if (!ValidInput(color, dlss_chain.spatial_only)) {
        return;
    }
    fe_upscale_jitter.Capture(color.Address(), color.Width(), color.Height(),
        {std::bit_cast<f32>(memory_manager.Read<u32>(address + jitter_offset)),
         std::bit_cast<f32>(memory_manager.Read<u32>(address + jitter_offset + sizeof(f32)))});
    if (!dlss_chain.spatial_only) {
        RememberDlssMotionVectors();
    }
}

void KeplerCompute::TraceDlssContract(u64 native_key, bool warn_unvalidated) {
    static bool reported{};
    if (warn_unvalidated && !reported) {
        reported = true;
        LOG_WARNING(HW_GPU, "Fast Fusion temporal replacement is not selected: motion, depth, jitter and reset contract is unvalidated; native dispatches retained. EDEN_NX2_DLSS_CONTRACT_TRACE enables bounded evidence capture");
    }
    static const bool enabled = std::getenv("EDEN_NX2_DLSS_CONTRACT_TRACE") != nullptr;
    static const u32 skip = [] {
        const char* value = std::getenv("EDEN_NX2_DLSS_CONTRACT_SKIP");
        return value ? static_cast<u32>(std::min<unsigned long>(std::strtoul(value, nullptr, 10), 1000000UL)) : 0U;
    }();
    if (!enabled) {
        return;
    }
    // After the first 24 dispatches, the first four of each new pass and grid size are still
    // logged, so a race's passes show up after a menu's.
    const std::array<u64, 2> shape{native_key,
                                   (u64{launch_description.grid_dim_x.Value()} << 32) |
                                       launch_description.grid_dim_y.Value()};
    auto it = std::ranges::find(dlss_contract_shapes, shape, &decltype(dlss_contract_shapes)::value_type::first);
    if (it == dlss_contract_shapes.end() && dlss_contract_shapes.size() < 32) {
        it = dlss_contract_shapes.insert(it, {shape, 0});
    }
    const bool new_shape = it != dlss_contract_shapes.end() && it->second < 4;
    if (dlss_contract_trace_count >= skip + 24 && !new_shape) {
        return;
    }
    if (dlss_contract_trace_count++ < skip) {
        return;
    }
    if (it != dlss_contract_shapes.end()) {
        ++it->second;
    }
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const u32 bytes = std::min<u32>(cbuf.size.Value(), 0x600U);
    if (!(launch_description.const_buffer_enable_mask & 1) || bytes < 0x100 ||
        !memory_manager.IsFullyMappedRange(address, bytes)) {
        return;
    }
    LOG_INFO(HW_GPU, "DLSS contract candidate {:016x}: cb0={:#x} bytes={:#x} of {:#x} grid={}x{}x{} block={}x{}x{} native dispatch retained",
             native_key, address, bytes, cbuf.size.Value(), launch_description.grid_dim_x.Value(),
             launch_description.grid_dim_y.Value(), launch_description.grid_dim_z.Value(),
             launch_description.block_dim_x.Value(), launch_description.block_dim_y.Value(),
             launch_description.block_dim_z.Value());
    for (u32 slot = 1; slot < launch_description.const_buffer_config.size(); ++slot) {
        if (!(launch_description.const_buffer_enable_mask & (1U << slot))) {
            continue;
        }
        const auto& other = launch_description.const_buffer_config[slot];
        LOG_INFO(HW_GPU, "DLSS contract cb{}={:#x} size={:#x}", slot,
                 (GPUVAddr{other.address_high} << 32) | other.address_low, other.size.Value());
    }
    for (u32 offset = 0; offset + 16 <= bytes; offset += 16) {
        std::array<u32, 4> words{};
        memory_manager.ReadBlock(address + offset, words.data(), sizeof(words));
        LOG_INFO(HW_GPU, "DLSS contract cb0+{:03x}: {:08x}", offset, fmt::join(words, " "));
    }
    for (u32 offset = 0x278; offset + 4 <= bytes; offset += 4) {
        const u32 handle = memory_manager.Read<u32>(address + offset);
        const u32 index = handle & 0xfffff;
        const GPUVAddr tic_address = regs.tic.Address() + u64{index} * sizeof(Texture::TICEntry);
        if (!handle || index > regs.tic.limit ||
            !memory_manager.IsFullyMappedRange(tic_address, sizeof(Texture::TICEntry))) {
            continue;
        }
        const auto tic = GetTICEntry(index);
        std::array<u32, sizeof(Texture::TICEntry) / sizeof(u32)> words{};
        std::memcpy(words.data(), &tic, sizeof(tic));
        LOG_INFO(HW_GPU, "DLSS contract handle+{:03x}={:08x}: tic={} addr={:#x} {}x{} raw={:08x}",
                 offset, handle, index, tic.Address(), tic.Width(), tic.Height(),
                 fmt::join(words, " "));
    }
}

// Scales the region the game rendered up to the output, in place of the network's output pass.
bool KeplerCompute::ScaleDlssRenderRegion(GPUVAddr constants,
                                          const std::optional<Texture::TICEntry>& input,
                                          const std::optional<Texture::TICEntry>& output,
                                          const std::optional<VideoCommon::FireEmblemUpscale::JitterSample>& jitter,
                                          const std::optional<Texture::TICEntry>& motion,
                                          const std::optional<Texture::TICEntry>& depth) {
    using namespace VideoCommon::FireEmblemUpscale;
    if (!input || !output || !PlainImage(*input) || !PlainImage(*output) ||
        input->format != Texture::TextureFormat::B10G11R11 ||
        output->format != Texture::TextureFormat::B10G11R11 ||
        input->Address() == output->Address() ||
        launch_description.const_buffer_config[0].size.Value() < RenderLastColumnOffset + 4 ||
        !memory_manager.IsFullyMappedRange(constants, RenderLastColumnOffset + 4)) {
        return false;
    }
    const u32 width = memory_manager.Read<u32>(constants + RenderLastColumnOffset) + 1;
    const u32 height = memory_manager.Read<u32>(constants + RenderLastRowOffset) + 1;
    if (width == 0 || height == 0 || width > input->Width() || height > input->Height()) {
        return false;
    }
    const auto surface = [](const Texture::TICEntry& tic) {
        Fermi2D::Surface result{};
        result.format = Tegra::RenderTargetFormat::B10G11R11_FLOAT;
        result.linear = Fermi2D::MemoryLayout::BlockLinear;
        result.block_width.Assign(tic.block_width);
        result.block_height.Assign(tic.block_height);
        result.block_depth.Assign(tic.block_depth);
        result.depth = 1;
        result.width = tic.Width();
        result.height = tic.Height();
        result.addr_upper = static_cast<u32>(tic.Address() >> 32);
        result.addr_lower = static_cast<u32>(tic.Address());
        return result;
    };
    // Without this evaluation's jitter or usable motion vectors (a rejected pass clears them), the
    // region is still scaled, without history, rather than leaving the network's output.
    const bool use_history = jitter && motion && width <= motion->Width() &&
                             height <= motion->Height();
    // A depth too small for the region is left out; history still runs (on the stand-in).
    const bool depth_fits = depth && width <= depth->Width() && height <= depth->Height();
    Fermi2D::Surface motion_surface{};
    if (use_history) {
        motion_surface = surface(*motion);
        motion_surface.format = Tegra::RenderTargetFormat::R16G16_FLOAT;
    }
    // Measured: the vectors at cb0+0x290 are in output pixels and point to the previous position
    // (prev = cur + mv); the raw cb0+0x284 buffer has the opposite sign (the prepass scales it by -1080).
    const std::array<f32, 2> motion_scale =
        use_history ? std::array{1.0f / static_cast<f32>(output->Width()),
                                 1.0f / static_cast<f32>(output->Height())}
                    : std::array{0.0f, 0.0f};
    const auto upscale = [&](bool history, const Texture::TICEntry* upscale_depth) {
        return rasterizer->AccelerateTemporalUpscale(
            surface(*input), surface(*output), history ? motion_surface : Fermi2D::Surface{},
            upscale_depth, jitter ? jitter->offset : std::array{0.0f, 0.0f},
            history ? motion_scale : std::array{0.0f, 0.0f}, history, std::array{width, height});
    };
    // Each refusal drops one input: the depth (it can be refused after it was prepared), then the
    // history, which leaves the spatial draw the region always had.
    bool done = use_history && depth_fits && upscale(true, &*depth);
    if (!done && use_history) {
        done = upscale(true, nullptr);
    }
    if (!done) {
        done = upscale(false, nullptr);
    }
    static u32 last_width{};
    if (width != last_width) {
        last_width = width;
        LOG_INFO(HW_GPU, "DLSS replacement: {} region {}x{} of {}x{} to {}x{}",
                 done ? "scaled" : "could not scale", width, height, input->Width(),
                 input->Height(), output->Width(), output->Height());
    }
    return done;
}

static Fermi2D::Surface UpscaleSurface(const Texture::TICEntry& tic, RenderTargetFormat format) {
    Fermi2D::Surface result{};
    result.format = format;
    result.linear = Fermi2D::MemoryLayout::BlockLinear;
    result.block_width.Assign(tic.block_width);
    result.block_height.Assign(tic.block_height);
    result.block_depth.Assign(tic.block_depth);
    result.depth = 1;
    result.width = tic.Width();
    result.height = tic.Height();
    result.addr_upper = static_cast<u32>(tic.Address() >> 32);
    result.addr_lower = static_cast<u32>(tic.Address());
    return result;
}

void KeplerCompute::CaptureLegendsZAInputs() {
    namespace ZA = VideoCommon::LegendsZA;
    using namespace VideoCommon::FireEmblemUpscale;
    (void)fe_upscale_jitter.Take();
    dlss_motion_vectors.reset();
    const auto& cb = launch_description.const_buffer_config[0];
    if (!ZA::UseTemporal(Settings::values.game_dlss_network.GetValue(),
                         std::getenv("EDEN_NX2_DLSS_REPLACEMENT")) ||
        !(launch_description.const_buffer_enable_mask & 1) || cb.size.Value() < 0x288 ||
        !memory_manager.IsFullyMappedRange(cb.Address(), 0x288)) {
        return;
    }
    const auto word = [&](u32 offset) { return memory_manager.Read<u32>(cb.Address() + offset); };
    const u32 width = word(0x188) + 1;
    const u32 height = word(0x18c) + 1;
    if (word(0x160) != ZA::OutputSize[0] || word(0x164) != ZA::OutputSize[1] ||
        !ZA::ValidRegion(width, height)) {
        return;
    }
    const auto color = ConstBuffer0Image(PrepassColorOffset);
    if (!color) {
        return;
    }
    fe_upscale_jitter.Capture(color->Address(), width, height,
                              {std::bit_cast<f32>(word(JitterOffset)),
                               std::bit_cast<f32>(word(JitterOffset + 4))});
    dlss_motion_vectors = ConstBuffer0Image(0x284);
}

void KeplerCompute::TryLegendsZAUpscale() {
    namespace ZA = VideoCommon::LegendsZA;
    using namespace VideoCommon::FireEmblemUpscale;
    using VideoCore::Surface::PixelFormat;
    const auto jitter = fe_upscale_jitter.Take();
    const auto motion = std::exchange(dlss_motion_vectors, std::nullopt);
    const auto& cb = launch_description.const_buffer_config[0];
    constexpr u32 needed = RenderLastColumnOffset + 4;
    if (!jitter || !motion || !(launch_description.const_buffer_enable_mask & 1) ||
        cb.size.Value() < needed || !memory_manager.IsFullyMappedRange(cb.Address(), needed)) {
        return;
    }
    const auto word = [&](u32 offset) { return memory_manager.Read<u32>(cb.Address() + offset); };
    const std::array region{jitter->width, jitter->height};
    if (!ZA::MatchesOutput(region, jitter->offset,
                           {word(RenderLastColumnOffset), word(RenderLastRowOffset)},
                           {word(0x35c), word(0x358)},
                           {std::bit_cast<f32>(word(0x388)), std::bit_cast<f32>(word(0x38c))})) {
        return;
    }
    const auto input = ConstBuffer0Image(OutputColorInputOffset);
    const auto output = ConstBuffer0Image(OutputColorOffset);
    const auto valid = [](const std::optional<Texture::TICEntry>& image, PixelFormat format) {
        return image && PlainImage(*image) && image->Width() == ZA::OutputSize[0] &&
               image->Height() == ZA::OutputSize[1] &&
               VideoCommon::TryPixelFormatFromTextureInfo(
                   image->format, image->r_type, image->g_type, image->b_type, image->a_type,
                   image->srgb_conversion != 0) == format;
    };
    if (!valid(input, PixelFormat::B10G11R11_FLOAT) ||
        !valid(output, PixelFormat::B10G11R11_FLOAT) || !valid(motion, PixelFormat::R16G16_FLOAT) ||
        input->Address() != jitter->color || input->Address() == output->Address() ||
        motion->Address() == output->Address() || motion->Address() == input->Address()) {
        return;
    }
    (void)rasterizer->AccelerateTemporalUpscale(
        UpscaleSurface(*input, RenderTargetFormat::B10G11R11_FLOAT),
        UpscaleSurface(*output, RenderTargetFormat::B10G11R11_FLOAT),
        UpscaleSurface(*motion, RenderTargetFormat::R16G16_FLOAT), nullptr, jitter->offset,
        ZA::MotionScale(jitter->width, jitter->height), true, region);
}

namespace {
bool OutputMotionReplacementEnabled() {
    namespace DC = VideoCommon::DlssContract;
    static const char* const mode = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
    return DC::HogwartsPreference(Settings::values.nvidia_dlss.GetValue(), mode ? mode : "") !=
           DC::HogwartsUpscaler::Native;
}
} // Anonymous namespace

std::optional<KeplerCompute::OutputMotionPass> KeplerCompute::DecodeOutputMotionPass() const {
    using VideoCore::Surface::PixelFormat;
    constexpr u32 output_offset = 0x26c;
    // The replacement pass is a full-viewport 16x16 dispatch with one z group.
    if (launch_description.block_dim_x != 16 || launch_description.block_dim_y != 16 ||
        launch_description.block_dim_z != 1 || launch_description.grid_dim_z != 1) {
        return std::nullopt;
    }
    const auto& cb = launch_description.const_buffer_config[0];
    if (!(launch_description.const_buffer_enable_mask & 1) || cb.size.Value() < output_offset + 4 ||
        !memory_manager.IsFullyMappedRange(cb.Address(), output_offset + 4)) {
        return std::nullopt;
    }
    const auto word = [&](u32 offset) { return memory_manager.Read<u32>(cb.Address() + offset); };
    // Require a full-frame 2x reconstruction with no viewport or crop offset.
    if (word(0x198) != 0x40000000 || word(0x19c) != 0x40000000 || word(0x1c0) ||
        word(0x1c4) || word(0x1d0) || word(0x1d4) || word(0x1e0) || word(0x1e4)) {
        return std::nullopt;
    }
    const u32 width = word(0x1e8);
    const u32 height = word(0x1ec);
    const auto params = VideoCommon::DlssContract::DecodeOutputMotion(
        {launch_description.grid_dim_x.Value(), launch_description.grid_dim_y.Value()},
        {word(0x1c8), word(0x1cc)}, {word(0x1d8), word(0x1dc)}, {width, height},
        {std::bit_cast<float>(word(0x170)), std::bit_cast<float>(word(0x174))});
    if (!params) {
        return std::nullopt;
    }
    const auto input = ConstBuffer0Image(0x220);
    const auto motion = ConstBuffer0Image(0x240);
    const auto depth = ConstBuffer0Image(0x244);
    const auto output = ConstBuffer0Image(output_offset);
    const auto valid = [](const std::optional<Texture::TICEntry>& image, PixelFormat format,
                          u32 w, u32 h) {
        return image && VideoCommon::FireEmblemUpscale::PlainImage(*image) &&
               image->Width() == w && image->Height() == h &&
               VideoCommon::TryPixelFormatFromTextureInfo(
                   image->format, image->r_type, image->g_type, image->b_type, image->a_type,
                   image->srgb_conversion != 0) == format;
    };
    if (!valid(input, PixelFormat::B10G11R11_FLOAT, width / 2, height / 2) ||
        !valid(depth, PixelFormat::D24_UNORM_S8_UINT, width / 2, height / 2) ||
        !valid(motion, PixelFormat::R16G16_FLOAT, width, height) ||
        !valid(output, PixelFormat::R16G16B16A16_FLOAT, width, height) ||
        output->Address() == input->Address() || output->Address() == motion->Address() ||
        output->Address() == depth->Address()) {
        return std::nullopt;
    }
    // The temporal blit reads the underlying surfaces without TIC swizzles.
    using Texture::SwizzleSource;
    if (input->x_source != SwizzleSource::R || input->y_source != SwizzleSource::G ||
        input->z_source != SwizzleSource::B || motion->x_source != SwizzleSource::R ||
        motion->y_source != SwizzleSource::G) {
        return std::nullopt;
    }
    return OutputMotionPass{
        .jitter = params->jitter,
        .scale = params->scale,
        .input = *input,
        .motion = *motion,
        .depth = *depth,
        .output = *output,
        .width = width,
        .height = height,
    };
}

bool KeplerCompute::TryOutputMotionUpscale(const OutputMotionPass& pass) {
    const bool done = rasterizer->AccelerateTemporalUpscale(
        UpscaleSurface(pass.input, RenderTargetFormat::B10G11R11_FLOAT),
        UpscaleSurface(pass.output, RenderTargetFormat::R16G16B16A16_FLOAT),
        UpscaleSurface(pass.motion, RenderTargetFormat::R16G16_FLOAT), &pass.depth, pass.jitter,
        pass.scale, true);
    static bool logged{};
    if (!logged) {
        LOG_INFO(HW_GPU, "Output-resolution motion upscale {}x{} to {}x{}: {}", pass.width / 2,
                 pass.height / 2, pass.width, pass.height,
                 done ? "applied" : "retained guest output");
        logged = true;
    }
    return done;
}

void KeplerCompute::LearnOutputMotionChain(const OutputMotionDispatch& output) {
    output_motion_program = output.program;
    output_motion_chain.clear();
    std::vector<OutputMotionDispatch> chain;
    bool bounded{};
    for (u32 i = 0; i < output_motion_recent_count && chain.size() < OutputMotionHistory; ++i) {
        const u32 index = static_cast<u32>(
            (output_motion_recent_head + OutputMotionHistory - 1 - i) % OutputMotionHistory);
        const auto& recent = output_motion_recent[index];
        if (recent.program == output.program && recent.grid == output.grid &&
            recent.block == output.block) {
            break;
        }
        if (recent.publishes_completion) {
            bounded = true;
            break;
        }
        const auto& handles = NativeImageHandles(recent.program);
        if (!handles.second.empty()) {
            bounded = true;
            break;
        }
        chain.push_back(recent);
    }
    // Only the observed feature extraction and twelve neural layers can be omitted.
    if (!bounded || chain.size() != 13 ||
        chain.back().grid != std::array<u32, 3>{64, 10, 1} ||
        chain.back().block != std::array<u32, 3>{16, 16, 1}) {
        static bool warned = false;
        if (!std::exchange(warned, true)) {
            LOG_WARNING(HW_GPU,
                        "Output-resolution motion upscale: unrecognized network, running guest passes");
        }
        return;
    }
    std::reverse(chain.begin(), chain.end());
    output_motion_chain = std::move(chain);
}

bool KeplerCompute::LaunchConstants::Capture(const LaunchParams& launch, MemoryManager& memory) {
    active = launch.const_buffer_enable_mask.Value();
    bytes.clear();
    for (u32 bits = active; bits; bits &= bits - 1) {
        const auto i = std::countr_zero(bits);
        const auto& cb = launch.const_buffer_config[i];
        const u32 size = cb.size.Value();
        if (!size) {
            active &= ~(1U << i);
            continue;
        }
        if (!memory.IsFullyMappedRange(cb.Address(), size)) {
            return false;
        }
        const auto offset = static_cast<u32>(bytes.size());
        ranges[i] = {cb.Address(), offset, size};
        bytes.resize(offset + size);
        memory.ReadBlockUnsafe(cb.Address(), bytes.data() + offset, size);
    }
    return true;
}

bool KeplerCompute::ProcessOutputMotionChain(const NativeQmdScheduler::Descriptor& qmd) {
    const OutputMotionDispatch current{
        .program = regs.code_loc.Address() + launch_description.program_start,
        .grid = {launch_description.grid_dim_x.Value(), launch_description.grid_dim_y.Value(),
                 launch_description.grid_dim_z.Value()},
        .block = {launch_description.block_dim_x.Value(), launch_description.block_dim_y.Value(),
                  launch_description.block_dim_z.Value()},
        .publishes_completion = NativeQmdScheduler::PublishesCompletion(qmd),
    };
    const auto record = [&] {
        output_motion_recent[output_motion_recent_head] = current;
        output_motion_recent_head = (output_motion_recent_head + 1) % OutputMotionHistory;
        output_motion_recent_count =
            (std::min)(output_motion_recent_count + 1, static_cast<u32>(OutputMotionHistory));
    };
    if (!OutputMotionReplacementEnabled() || indirect_compute || indirect_list_slot) {
        output_motion_recent_count = 0;
        return false;
    }
    const auto next = deferred_launches.size();
    if (const auto pass = DecodeOutputMotionPass()) {
        // A partial match must run natively even if the output could be replaced.
        if ((next == 0 || next == output_motion_chain.size()) && TryOutputMotionUpscale(*pass)) {
            if (next == 0) {
                LearnOutputMotionChain(current);
                output_motion_chain_ready = !output_motion_chain.empty();
                deferred_launches.reserve(output_motion_chain.size());
                launch_constants.resize(output_motion_chain.size());
            }
            if (next != 0) {
                static bool logged{};
                if (!std::exchange(logged, true)) {
                    LOG_INFO(HW_GPU, "Skipping the {}-pass Hogwarts reconstruction network", next);
                }
            }
            deferred_launches.clear();
            record();
            return true;
        }
        output_motion_chain_ready = false;
    } else if (output_motion_chain_ready && !current.publishes_completion &&
               next < output_motion_chain.size() && current == output_motion_chain[next]) {
        if (!launch_constants[next].Capture(launch_description, memory_manager)) {
            output_motion_chain_ready = false;
            record();
            return false;
        }
        deferred_launches.push_back(
            {launch_description, regs.code_loc, regs.tic, regs.tsc, regs.tex_cb_index});
        record();
        return true;
    }
    record();
    return false;
}

bool KeplerCompute::DependsOnOutputMotionChain() const {
    // A rejected replay must not suppress an unrelated launch. Check the program
    // even if changed constants or dimensions now prevent output decoding.
    const GPUVAddr program = regs.code_loc.Address() + launch_description.program_start;
    return program == output_motion_program || DecodeOutputMotionPass().has_value() ||
           std::any_of(output_motion_chain.begin(), output_motion_chain.end(),
                       [program](const auto& entry) { return entry.program == program; });
}

bool KeplerCompute::ReplayOutputMotionChain() {
    if (deferred_launches.empty()) {
        return true;
    }
    output_motion_chain_ready = false;
    const DeferredLaunch current{launch_description, regs.code_loc, regs.tic, regs.tsc,
                                 regs.tex_cb_index};
    const auto indirect = std::exchange(indirect_compute, std::nullopt);
    const auto slot = std::exchange(indirect_list_slot, std::nullopt);
    const auto restore = [&](const DeferredLaunch& saved) {
        launch_description = saved.launch;
        regs.code_loc = saved.code;
        regs.tic = saved.tic;
        regs.tsc = saved.tsc;
        regs.tex_cb_index = saved.tex_cb_index;
    };
    SCOPE_EXIT {
        replay_constants = nullptr;
        restore(current);
        indirect_compute = indirect;
        indirect_list_slot = slot;
        deferred_launches.clear();
    };
    bool success = true;
    for (size_t i = 0; i < deferred_launches.size(); ++i) {
        restore(deferred_launches[i]);
        replay_constants = &launch_constants[i];
        try {
            rasterizer->DispatchCompute();
        } catch (const VideoCommon::FireEmblemUpscale::DispatchReplaced&) {
            continue;
        } catch (const Shader::Exception& error) {
            LOG_ERROR(HW_GPU, "Output motion replay failed: {}", error.what());
            success = false;
        }
    }
    return success;
}

bool KeplerCompute::TryScarletUpscale() {
    namespace Scarlet = VideoCommon::ScarletUpscale;
    using VideoCore::Surface::PixelFormat;
    const auto& cb = launch_description.const_buffer_config[0];
    if (!(launch_description.const_buffer_enable_mask & 1) ||
        cb.size.Value() < Scarlet::OutputOffset + 4 ||
        !memory_manager.IsFullyMappedRange(cb.Address(), Scarlet::OutputOffset + 4)) {
        return false;
    }
    const auto word = [&](u32 offset) { return memory_manager.Read<u32>(cb.Address() + offset); };
    const auto jitter = Scarlet::DecodeJitter(
        word(Scarlet::LastColumnOffset), word(Scarlet::LastRowOffset),
        word(Scarlet::OutputWidthOffset), word(Scarlet::OutputHeightOffset),
        std::bit_cast<f32>(word(Scarlet::JitterOffset)),
        std::bit_cast<f32>(word(Scarlet::JitterOffset + 4)));
    if (!jitter) {
        return false;
    }
    const auto input = ConstBuffer0Image(Scarlet::ColorOffset);
    const auto output = ConstBuffer0Image(Scarlet::OutputOffset);
    const auto motion = ConstBuffer0Image(Scarlet::MotionOffset);
    const auto depth = ConstBuffer0Image(Scarlet::DepthOffset);
    const auto valid = [](const std::optional<Texture::TICEntry>& image, PixelFormat format) {
        return image && VideoCommon::FireEmblemUpscale::PlainImage(*image) &&
               image->Width() == Scarlet::OutputSize[0] && image->Height() == Scarlet::OutputSize[1] &&
               VideoCommon::TryPixelFormatFromTextureInfo(
                   image->format, image->r_type, image->g_type, image->b_type, image->a_type,
                   image->srgb_conversion != 0) == format;
    };
    if (!valid(input, PixelFormat::B10G11R11_FLOAT) ||
        !valid(output, PixelFormat::B10G11R11_FLOAT) || !valid(motion, PixelFormat::R16G16_FLOAT) ||
        !valid(depth, PixelFormat::D24_UNORM_S8_UINT) || input->Address() == output->Address() ||
        motion->Address() == output->Address() || depth->Address() == output->Address()) {
        return false;
    }
    const bool done = rasterizer->AccelerateTemporalUpscale(
        UpscaleSurface(*input, RenderTargetFormat::B10G11R11_FLOAT),
        UpscaleSurface(*output, RenderTargetFormat::B10G11R11_FLOAT),
        UpscaleSurface(*motion, RenderTargetFormat::R16G16_FLOAT), &*depth, *jitter,
        Scarlet::MotionScale, true, Scarlet::RenderSize);
    static bool logged{};
    if (!logged) {
        LOG_INFO(HW_GPU, "Scarlet temporal upscale: {} 1920x1080 to 2560x1440",
                 done ? "applied" : "retaining native output");
        logged = true;
    }
    return done;
}

bool KeplerCompute::TryFireEmblemUpscale(bool allow_history) {
    using namespace VideoCommon::FireEmblemUpscale;
    // Temporal by default: a spatial upscale of the jittered input crawls from frame to frame.
    // EDEN_NX2_DLSS_REPLACEMENT=spatial keeps the spatial de-jitter for comparisons.
    static const bool spatial_requested = [] {
        const char* const option = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
        return option && std::string_view{option} == "spatial";
    }();
    const size_t game_index = dlss_chain.spatial_only ? 1 : dlss_chain.adjacent_handles ? 2 : 0;
    const char* const game = dlss_chain.spatial_only ? "Star Fox"
                             : dlss_chain.adjacent_handles ? "Fast Fusion"
                                                      : "Fire Emblem";
    const auto jitter = fe_upscale_jitter.Take();
    const auto motion = std::exchange(dlss_motion_vectors, std::nullopt);
    const auto depth = std::exchange(dlss_depth, std::nullopt);
    if (!dlss_chain.render_region && !jitter) {
        static std::array<bool, 3> reported{};
        if (!reported[game_index]) {
            reported[game_index] = true;
            LOG_WARNING(HW_GPU, "{} replacement lacks this frame's jitter; retaining native dispatch",
                        game);
        }
        return false;
    }
    const auto& cbuf = launch_description.const_buffer_config[0];
    const GPUVAddr address = (GPUVAddr{cbuf.address_high} << 32) | cbuf.address_low;
    const u32 input_offset =
        dlss_chain.adjacent_handles ? FastFusionOutputInputOffset : OutputColorInputOffset;
    const u32 output_offset = dlss_chain.adjacent_handles ? FastFusionOutputOffset : OutputColorOffset;
    const u32 needed = std::max(input_offset, output_offset) + 4;
    if (!(launch_description.const_buffer_enable_mask & 1) || cbuf.size.Value() < needed ||
        !memory_manager.IsFullyMappedRange(address, needed)) {
        return false;
    }
    const auto image = [&](u32 offset) -> std::optional<Texture::TICEntry> {
        const u32 index = memory_manager.Read<u32>(address + offset) & 0xfffff;
        if (index > regs.tic.limit || !memory_manager.IsFullyMappedRange(
                regs.tic.Address() + u64{index} * sizeof(Texture::TICEntry), sizeof(Texture::TICEntry))) {
            return std::nullopt;
        }
        return GetTICEntry(index);
    };
    const auto input = image(input_offset);
    const auto output = image(output_offset);
    if (dlss_chain.render_region) {
        return ScaleDlssRenderRegion(address, input, output, jitter, motion, depth);
    }
    if (!input || !output || !ValidPair(*input, *output, dlss_chain.spatial_only) ||
        jitter->color != input->Address() || jitter->width != input->Width() ||
        jitter->height != input->Height()) {
        return false;
    }
    // A frame without matching motion vectors and depth is scaled spatially, as is one the
    // temporal upscale turns down; never left to the native pass.
    bool use_history = allow_history && !spatial_requested && motion && depth &&
                       dlss_motion_color == input->Address();
    const auto input_format =
        !dlss_chain.spatial_only || input->format == Texture::TextureFormat::B10G11R11
            ? Tegra::RenderTargetFormat::B10G11R11_FLOAT
            : Tegra::RenderTargetFormat::A8B8G8R8_SRGB;
    const auto output_format = dlss_chain.spatial_only ? Tegra::RenderTargetFormat::R16G16B16A16_FLOAT
                                                      : Tegra::RenderTargetFormat::B10G11R11_FLOAT;
    const auto upscale = [&](bool history) {
        return rasterizer->AccelerateTemporalUpscale(
            UpscaleSurface(*input, input_format), UpscaleSurface(*output, output_format),
            history ? UpscaleSurface(*motion, Tegra::RenderTargetFormat::R16G16_FLOAT) : Fermi2D::Surface{},
            history && depth ? &*depth : nullptr, jitter->offset,
            history ? std::array{1.0f, 1.0f} : std::array{0.0f, 0.0f}, history);
    };
    bool done = upscale(use_history);
    if (!done && use_history) {
        use_history = false;
        done = upscale(false);
    }
    static std::array<u32, 3> logged{};
    if (logged[game_index]++ < 8) {
        LOG_INFO(HW_GPU, "{} DLSS replacement: {} temporal={} input={:#x} {}x{} output={:#x} {}x{} jitter={},{}",
                 game, done ? "applied" : "unavailable; retaining native dispatch", use_history,
                 input->Address(), input->Width(), input->Height(), output->Address(),
                 output->Width(), output->Height(), jitter->offset[0], jitter->offset[1]);
    }
    return done;
}

void KeplerCompute::ProcessLaunch() {
    const GPUVAddr launch_desc_loc = regs.launch_desc_loc.Address();
    memory_manager.ReadBlockUnsafe(launch_desc_loc, &launch_description,
                                   LaunchParams::NUM_LAUNCH_PARAMETERS * sizeof(u32));
    try {
        rasterizer->DispatchCompute();
    } catch (const Shader::Exception& error) {
        LOG_ERROR(HW_GPU, "Legacy compute launch rejected at program {:#x} (QMD {:#x}): {}",
                  regs.code_loc.Address() + launch_description.program_start, launch_desc_loc,
                  error.what());
    }
}

Texture::TICEntry KeplerCompute::GetTICEntry(u32 tic_index) const {
    const GPUVAddr tic_address_gpu{regs.tic.Address() + tic_index * sizeof(Texture::TICEntry)};

    Texture::TICEntry tic_entry;
    memory_manager.ReadBlockUnsafe(tic_address_gpu, &tic_entry, sizeof(Texture::TICEntry));
    return tic_entry;
}

Texture::TSCEntry KeplerCompute::GetTSCEntry(u32 tsc_index) const {
    const GPUVAddr tsc_address_gpu{regs.tsc.Address() + tsc_index * sizeof(Texture::TSCEntry)};

    Texture::TSCEntry tsc_entry;
    memory_manager.ReadBlockUnsafe(tsc_address_gpu, &tsc_entry, sizeof(Texture::TSCEntry));
    return tsc_entry;
}

namespace {

// The QMD scheduling of every channel, run on the front as the back will run it.
VideoCommon::FrontQmdView& GetFrontQmd() {
    return VideoCommon::FrontQmdView::Get();
}

// An engine's GPU address space as its back reads QMDs and their release words (FrontQmdView).
struct FrontQmdMemory {
    const MemoryManager& memory;

    [[nodiscard]] bool IsMapped(GPUVAddr address, u64 size) const {
        return memory.IsFullyMappedRange(address, size);
    }
    void Read(GPUVAddr address, void* data, u64 size) const {
        memory.ReadBlockUnsafe(address, data, size);
    }
    [[nodiscard]] u32 ReadWord(GPUVAddr address) const {
        return memory.Read<u32>(address);
    }
    [[nodiscard]] bool InSyncpointShim(GPUVAddr address, u64 size) const {
        return memory.OverlapsSyncpointShim(address, size);
    }
    [[nodiscard]] std::optional<u64> Device(GPUVAddr address) const {
        return memory.GpuToCpuAddress(address);
    }
    [[nodiscard]] bool GpuWritten(u64 device, u64 size) const {
        return Tegra::Nx2MayBeGpuWritten(device, size);
    }
    [[nodiscard]] u64 WritesTarget(const VideoCommon::GpuSplit& split, GPUVAddr address,
                                   u64 size) const {
        return split.MemoryWritesTarget(memory, address, size);
    }
    void NoteWrite(VideoCommon::GpuSplit& split, GPUVAddr address, u64 size) const {
        split.NoteWrite(memory, address, size);
    }
    void NoteWriteAt(VideoCommon::GpuSplit& split, GPUVAddr address, u64 size, u64 position) const {
        split.NoteWriteAt(memory, address, size, position);
    }
    [[nodiscard]] u64 OtherWritesTarget(const VideoCommon::GpuSplit& split,
                                        GPUVAddr address) const {
        return split.OtherWritesTarget(memory, address);
    }
    void NoteSemaphoreRelease(VideoCommon::GpuSplit& split, GPUVAddr address,
                              u64 size = sizeof(u32)) const {
        split.NoteSemaphoreRelease(memory, address, size);
    }
    [[nodiscard]] const void* Id() const {
        return &memory;
    }
};

// The QMD methods: PCAS (0xae-0xb0) and the inline QMD's last word (0x107). The QMD view reads
// guest memory as the back finds it running them: the front holds them unpublished until it
// valued them (GpuSplit::PublishHold).
[[nodiscard]] bool IsQmdMethod(u32 method) {
    return method == 0xae || method == 0xaf || method == 0xb0 || method == 0x107;
}

// Whether a PCAS method signals the QMD scheduler, as ProcessNativeMethod filters them.
[[nodiscard]] bool SignalsQmd(u32 method, u32 argument) {
    if (method == 0xaf) {
        return (argument & 2) != 0;
    }
    return method == 0xb0 && (argument & 15) != 0 && (argument & 15) != 1;
}

// What the back writes to guest memory running `method` (GpuSplit::Writes), as
// ProcessNativeMethod runs it: below the macro methods, nothing for register writes, the macro
// code and bindings (the front's) and the methods EDEN_NATIVE_DRAW_DIAGNOSTICS traces, and what
// FrontNoteWrites notes for reports, inline QMDs, QMD launches and inline uploads.
[[nodiscard]] VideoCommon::GpuSplit::Writes FrontWrites(u32 method) {
    using Writes = VideoCommon::GpuSplit::Writes;
    return method < 0xe00 ? Writes::Noted : Writes::Unplaced;
}

// A compute macro call as Nx2ListIndirect::ComputeFront sees it (its Context).
template <typename EmitFunc>
struct ListCallContext {
    std::span<const u32> code;
    u64 generation;
    u32 start;
    std::vector<u32>& params;
    std::span<u32> data_ram;
    std::span<const u32> registers;
    Nx2ListIndirect::UploadState upload;
    VideoCommon::GpuSplit& split;
    const MemoryManager& memory;
    VideoCore::RasterizerInterface* rasterizer;
    EngineInterface* engine;
    std::array<u32, 0x1000>& front_registers;
    std::array<u32, 0x1000>& engine_registers; ///< Set directly once the split stopped
    const EmitFunc& emit;

    [[nodiscard]] std::optional<u64> DeviceWord(u64 gpu_address) const {
        if (!split.Ran(split.LastMappingChange())) {
            return std::nullopt; // An unmap queued before this call may change the device word
        }
        const auto first = memory.GpuToCpuAddress(gpu_address);
        const auto last = memory.GpuToCpuAddress(gpu_address + 3);
        if (!first || !last || *last != *first + 3) {
            return std::nullopt;
        }
        return u64{*first};
    }
    void Emit(u32 method, u32 value) const {
        emit(method, value);
    }
    void SendOwed(u64 device, u32 value) const {
        split.Defer(
            [rasterizer_ = rasterizer, device, value] {
                rasterizer_->Nx2NoteOwedListWord(device, value);
            },
            0, VideoCommon::GpuSplit::Writes::Noted);
    }
    void Release(u32 slot) const {
        Nx2ListIndirect::ReleaseSlot(split, rasterizer, slot);
    }
    void ReadSlots(std::span<const u32> slots, std::span<u32> words) const {
        const u64 read_start =
            Nx2ListIndirect::Stats::Enabled() ? Nx2ListIndirect::Stats::NowNs() : 0;
        Nx2ListIndirect::ReadSlots(split, rasterizer, slots, words);
        if (Nx2ListIndirect::Stats::Enabled()) {
            Nx2ListIndirect::Stats::NoteRead(slots.size(),
                                             Nx2ListIndirect::Stats::NowNs() - read_start);
        }
    }
    void SetRegister(u32 method, u32 value) const {
        front_registers[method] = value;
        if (method == Nx2ListIndirect::UploadData) {
            return; // The upload's data port: only macros read it back, from the front's copy
        }
        if (split.Active()) {
            split.MacroWrite(engine, method, value, VideoCommon::GpuSplit::Writes::Noted);
        } else {
            engine_registers[method] = value;
        }
    }
};

} // Anonymous namespace

// Split GPU thread with macros on its front half (gpu_split.h, EDEN_NX2_SPLIT=2): the front
// runs compute macros against its own copy of the native registers (which hold the last value
// written to each, on the back too) and loads and binds the compute macro code itself.
struct KeplerCompute::FrontState {
    std::array<u32, 0x1000> registers{};
    std::optional<u32> executing_macro;
    std::vector<u32> parameters;
    bool compute_uploaded{};
    bool compute_positions_bound{};
    u32 bind_pointer{};
    MacroEngine* macro{}; ///< Without a native context: the one macro engine
    /// The inline upload's words so far, while it is one the QMD view may read (FrontNoteUpload).
    std::vector<u32> upload_words;
    bool upload_kept{};
    Upload::WrittenRange upload_range;
    u64 upload_prior{}; ///< The last write sent over its range before it began
    u64 upload_last{};  ///< The last write sent over its range, its own methods' included
    /// The inline upload the back runs, where a word of it lands (Nx2ListIndirect).
    Nx2ListIndirect::UploadState upload;
};

KeplerCompute::FrontState& KeplerCompute::Front(VideoCommon::GpuSplit& split) {
    if (!front) [[unlikely]] {
        // Copy the back's state and take the macros over while it is idle.
        split.Drain(VideoCommon::DrainSite::FrontStart);
        front = std::make_unique<FrontState>();
        front->registers = native_registers;
        front->executing_macro = native_executing_macro;
        front->parameters = std::move(native_parameters);
        native_parameters.clear();
        native_executing_macro.reset();
        front->compute_uploaded = native_compute_uploaded;
        front->compute_positions_bound = native_compute_positions_bound;
        front->bind_pointer = native_bind_pointer;
        front->macro = native_macro;
        front_macros = true;
        // A new session's or a restarted split's: the QMDs the back scheduled meanwhile, in the
        // table the engines share. The back is idle, its table the current one.
        GetFrontQmd().TakeOver(native_qmd);
        if (VideoCommon::Nx2DrainCheck::g_enabled) {
            // What the back's scheduling ran before is not the front's to compare.
            split.DeferFunction([] { VideoCommon::Nx2DrainCheck::BackSignals().clear(); },
                                VideoCommon::GpuSplit::Writes::Noted);
        }
    }
    return *front;
}

// As Maxwell3D::ReleaseFront: the split stopped, the engine runs its macros again.
void KeplerCompute::ReleaseFront() {
    if (list_front && native_data_ram != nullptr) {
        // They run on the GPU-written list words themselves from now on (Nx2ListIndirect).
        const auto no_emit = [](u32, u32) {
            return false;
        };
        ListCallContext<decltype(no_emit)> context{{},
                                                   0,
                                                   0,
                                                   front->parameters,
                                                   std::span<u32>{*native_data_ram},
                                                   front->registers,
                                                   front->upload,
                                                   VideoCommon::GpuSplit::Get(),
                                                   memory_manager,
                                                   rasterizer,
                                                   this,
                                                   front->registers,
                                                   native_registers,
                                                   no_emit};
        auto& channel = Nx2ListIndirect::GetChannel(native_data_ram);
        if (!channel.words.empty() || !list_front->Registers().empty()) {
            Nx2ListIndirect::Stats::NoteConcretized(Nx2ListIndirect::Reason::Stop);
        }
        list_front->ConcretizeAll(context, channel);
    }
    native_executing_macro = front->executing_macro;
    native_parameters = std::move(front->parameters);
    native_compute_uploaded = front->compute_uploaded;
    native_compute_positions_bound = front->compute_positions_bound;
    native_bind_pointer = front->bind_pointer;
    native_macro = front->macro;
    front.reset();
    front_macros = false;
    // The engines schedule their QMDs on their own again.
    GetFrontQmd().Lose();
    LOG_INFO(HW_GPU, "GPU thread split stopped: compute macros back on the engine");
}

void KeplerCompute::FrontApply(FrontState& fs, u32 method, u32 argument, bool from_macro) {
    // As ProcessNativeMethod does with the macro code and bindings.
    if (method == 0x45) {
        fs.compute_uploaded = true;
    }
    if (method == 0x47) {
        fs.compute_positions_bound = true;
    }
    if (VideoCommon::MmeCapture::active && method - 0x45 < 4) {
        VideoCommon::MmeCapture::RecordWrite(
            memory_manager.GetID(), this, from_macro ? "compute macro" : "compute dma",
            !native_context ? "standalone" : fs.compute_uploaded ? "compute" : "3d",
            method, argument, FrontMacroEngine(fs).native_write_offset, fs.bind_pointer);
    }
    Nx2ListIndirect::NoteUploadMethod(fs.upload, method, argument, [&fs](u32 reg) {
        return fs.registers[reg];
    });
    fs.registers[method] = argument;
    switch (method) {
    case 0x45:
        FrontMacroEngine(fs).ClearCode(argument);
        break;
    case 0x46:
        FrontMacroEngine(fs).AddCode(0, argument);
        break;
    case 0x47:
        fs.bind_pointer = argument;
        break;
    case 0x48: {
        const auto positions = FrontMacroPositions(fs);
        if (fs.bind_pointer < positions.size()) {
            positions[fs.bind_pointer++] = argument;
        } else {
            LOG_ERROR(HW_GPU, "Native compute macro bind out of bounds");
        }
        break;
    }
    default:
        break;
    }
}

MacroEngine& KeplerCompute::FrontMacroEngine(FrontState& fs) {
    if (native_context) {
        return fs.compute_uploaded ? native_context->compute_engine : native_context->engine;
    }
    return *fs.macro;
}

std::span<u32> KeplerCompute::FrontMacroPositions(FrontState& fs) {
    if (native_context) {
        return fs.compute_positions_bound ? std::span<u32>{native_context->compute_positions}
                                          : std::span<u32>{native_context->positions};
    }
    return native_macro_positions;
}

void KeplerCompute::FrontCallMethod(Core::System& system, VideoCommon::GpuSplit& split,
                                    u32 method, u32 argument, bool is_last_call,
                                    const GPUVAddr* segment) {
    auto& fs = Front(split);
    if (method >= fs.registers.size()) {
        split.Method(this, method, argument, is_last_call, segment, FrontWrites(method));
        split.NoteWriter();
        return;
    }
    if (method >= 0xe00) {
        if (!fs.executing_macro) {
            if (method & 1) {
                LOG_ERROR(HW_GPU, "Native compute macro starts on argument method");
                return;
            }
            fs.executing_macro = method;
        }
        fs.parameters.push_back(argument);
        if (is_last_call) {
            FrontRunMacro(system, split, fs);
        }
        return;
    }
    FrontApply(fs, method, argument);
    if (IsQmdMethod(method)) {
        GetFrontQmd().MaybeTakeOver(split, native_qmd);
    }
    const VideoCommon::GpuSplit::PublishHold hold{split, IsQmdMethod(method)};
    split.Method(this, method, argument, is_last_call, segment, FrontWrites(method));
    FrontNoteWrites(split, fs, method, argument, is_last_call);
    FrontQmdCheck(split);
}

// EDEN_NX2_DRAIN_CHECK: the back compares what the front's QMD view valued for the entry just
// sent with what it ran (Nx2DrainCheck::Check).
void KeplerCompute::FrontQmdCheck(VideoCommon::GpuSplit& split) {
    if (!VideoCommon::Nx2DrainCheck::g_enabled) {
        return;
    }
    auto checks = GetFrontQmd().TakeChecks();
    if (!checks) {
        return;
    }
    split.DeferFunction(
        [signals = std::move(checks->signals), table = std::move(checks->table)] {
            VideoCommon::Nx2DrainCheck::Check(signals, table);
        },
        VideoCommon::GpuSplit::Writes::Noted);
}

// Places a native QMD's writable storage buffer ranges in GpuSplit::placed_writers so unrelated
// CPU command lists do not stall on it in WaitForSyncedListWrites. Returns false if the shader is
// cold/unplaceable or any SSBO descriptor cannot be read cleanly, in which case the caller falls
// back to GpuSplit::NoteWriter().
static bool PlaceNativeQmdWrites(VideoCommon::GpuSplit& split,
                                 const VideoCommon::FrontQmdView& qmd_view,
                                 const MemoryManager& memory_manager,
                                 const NativeQmdScheduler::Descriptor& qmd) {
    const GPUVAddr code_addr = (GPUVAddr{qmd[49] & 0x1ffff} << 32) | qmd[48];
    VideoCommon::Nx2ComputeWrites::Schema schema;
    if (!VideoCommon::Nx2ComputeWrites::Lookup(memory_manager.GetID(), code_addr, schema) ||
        !schema.placeable) {
        return false;
    }
    const u32 cbuf_mask = qmd[20] & 0xff;
    const FrontQmdMemory qmd_mem{memory_manager};
    for (u8 i = 0; i < schema.null_count; ++i) {
        const auto& ns = schema.null_slots[i];
        if (((cbuf_mask >> ns.cbuf_index) & 1U) == 0) {
            continue;
        }
        const u32 high = qmd[33 + ns.cbuf_index * 2];
        if ((high & 0x1ff00) != 0) {
            return false;
        }
        const GPUVAddr cbuf_addr = (GPUVAddr{high & 0xff} << 32) | qmd[32 + ns.cbuf_index * 2];
        u64 ptr_val{};
        if (!qmd_view.ReadPatchedBytes(split, qmd_mem, cbuf_addr + ns.cbuf_offset, &ptr_val,
                                       sizeof(ptr_val)) ||
            ptr_val != 0) {
            return false;
        }
    }
    if (schema.count == 0) {
        return true;
    }
    const bool listed = Nx2ListIndirect::IsPlaceholder(qmd[12]) ||
                        Nx2ListIndirect::IsPlaceholder(qmd[13]) ||
                        Nx2ListIndirect::IsPlaceholder(qmd[14]);
    const std::array<u32, 3> block{qmd[18] >> 16, qmd[19] & 0xffff, qmd[19] >> 16};
    const std::array<u32, 3> grid{qmd[12], qmd[13] & 0xffff, qmd[14] & 0xffff};
    const bool use_auto_mark = Settings::values.native_compute_write_mark.GetValue() ==
                               Settings::NativeComputeWriteMark::Auto;
    for (u8 i = 0; i < schema.count; ++i) {
        const auto& slot = schema.slots[i];
        if (((cbuf_mask >> slot.cbuf_index) & 1U) == 0) {
            continue;
        }
        const u32 high = qmd[33 + slot.cbuf_index * 2];
        if ((high & 0x1ff00) != 0) {
            return false;
        }
        const GPUVAddr cbuf_addr = (GPUVAddr{high & 0xff} << 32) | qmd[32 + slot.cbuf_index * 2];
        GPUVAddr ptr_addr = cbuf_addr + slot.cbuf_offset;
        if (slot.indirect_offset != ~0U) {
            u64 holder{};
            if (!qmd_view.ReadPatchedBytes(split, qmd_mem, ptr_addr, &holder, sizeof(holder))) {
                return false;
            }
            if (holder == 0) {
                continue;
            }
            ptr_addr = holder + slot.indirect_offset;
        }
        std::array<u64, 2> desc_words{};
        if (!qmd_view.ReadPatchedBytes(split, qmd_mem, ptr_addr, desc_words.data(),
                                       sizeof(desc_words))) {
            return false;
        }
        const GPUVAddr ssbo_addr = desc_words[0];
        if (ssbo_addr == 0) {
            continue;
        }
        const GPUVAddr aligned_gpu = ssbo_addr & ~GPUVAddr{0xff};
        const auto device_addr = memory_manager.GpuToCpuAddress(aligned_gpu);
        if (!device_addr) {
            continue;
        }
        const u32 layout_size = static_cast<u32>((std::min<u64>)(
            memory_manager.GetMemoryLayoutSize(aligned_gpu), (std::numeric_limits<u32>::max)()));
        const u64 next_qword = desc_words[1];
        const u32 packed_size = static_cast<u32>(next_qword);
        const bool next_is_size =
            static_cast<u32>(next_qword >> 32) == 0 && packed_size != 0 && packed_size <= layout_size;
        const u32 bare = (std::min<u32>)(layout_size, static_cast<u32>(8U << 20));
        u64 bind_size = bare;
        if (next_is_size && packed_size > bare) {
            bind_size = (std::min<u64>)(packed_size, (u64{1} << 30) - (u64{64} << 10));
        }
        bind_size = memory_manager.MaxContinuousRange(aligned_gpu, bind_size);
        u64 mark = bind_size;
        if (use_auto_mark && !listed && bind_size != 0) {
            if (const auto extent = Shader::ResolveStorageWriteExtent(slot.write_extent, block, grid)) {
                const u64 pad = ssbo_addr - aligned_gpu;
                mark = (std::min<u64>)(bind_size, pad + *extent);
            }
        }
        if (mark != 0) {
            split.NotePlacedWriter(*device_addr, mark);
        }
    }
    return true;
}

// What the back writes to guest memory running `method` with `argument`, just sent as
// FrontWrites tells: where reports, inline QMDs and inline uploads write, and what QMD launches
// release.
void KeplerCompute::FrontNoteWrites(VideoCommon::GpuSplit& split, FrontState& fs, u32 method,
                                    u32 argument, bool last_call) {
    switch (method) {
    case 0x6c3: {
        // ProcessNativeReportSemaphore: a payload with its timestamp at most.
        const GPUVAddr address =
            (GPUVAddr{fs.registers[0x6c0] & 0x1ffffff} << 32) | fs.registers[0x6c1];
        split.NoteSemaphoreRelease(memory_manager, address, 16);
        FrontNoteReport(split, fs, argument);
        break;
    }
    case 0x107:
        FrontInlineQmd(split, fs, argument);
        break;
    case KEPLER_COMPUTE_REG_INDEX(exec_upload):
    case KEPLER_COMPUTE_REG_INDEX(data_upload):
        FrontNoteUpload(split, fs, method, argument, last_call);
        break;
    case 0xae:
    case 0xaf:
    case 0xb0:
        if (SignalsQmd(method, argument)) {
            auto& view = GetFrontQmd();
            const bool placed = view.Signal(
                split, FrontQmdMemory{memory_manager}, GPUVAddr{fs.registers[0xad]} << 8, argument,
                nullptr, [&](const NativeQmdScheduler::Descriptor& qmd) {
                    return PlaceNativeQmdWrites(split, view, memory_manager, qmd);
                });
            if (!placed) {
                split.NoteWriter();
            }
        }
        break;
    default:
        break;
    }
}

// The inline upload (Upload::State, which ProcessNativeMethod leaves to CallMethod): exec_upload
// starts one, and each data method writes the whole of it at most. In native mode a linear upload
// of one line is written at each method's last word (the is_last_call the back runs it with: a
// multi-method's last word, every macro write): once all of it is sent, the QMD view may read a
// QMD it covers from its words while the back has yet to run them (FrontQmdView::NoteUpload), if
// no other write was sent over it meanwhile. Longer uploads and other layouts stay memory's.
void KeplerCompute::FrontNoteUpload(VideoCommon::GpuSplit& split, FrontState& fs, u32 method,
                                    u32 argument, bool last_call) {
    Upload::Registers upload;
    std::memcpy(&upload, fs.registers.data() + KEPLER_COMPUTE_REG_INDEX(upload), sizeof(upload));
    const bool linear = (fs.registers[KEPLER_COMPUTE_REG_INDEX(exec_upload)] & 1) != 0;
    const auto range = Upload::UploadedRange(upload, linear);
    if (method == KEPLER_COMPUTE_REG_INDEX(exec_upload)) {
        fs.upload_words.clear();
        fs.upload_kept = linear && upload.line_count == 1 && range.size != 0 &&
                         range.size <= VideoCommon::FrontQmdView::MaxUploadBytes;
        if (fs.upload_kept) {
            fs.upload_range = range;
            fs.upload_prior = split.MemoryWritesTarget(memory_manager, range.address, range.size);
            fs.upload_last = fs.upload_prior;
        }
        return;
    }
    if (fs.upload_kept &&
        (range.address != fs.upload_range.address || range.size != fs.upload_range.size ||
         split.MemoryWritesTarget(memory_manager, range.address, range.size) != fs.upload_last)) {
        fs.upload_kept = false; // Moved, or another write over it came between its methods
    }
    split.NoteWrite(memory_manager, range.address, range.size);
    split.NotePlacedWriter(memory_manager, range.address, range.size);
    if (!fs.upload_kept) {
        return;
    }
    fs.upload_last = split.MemoryWritesTarget(memory_manager, range.address, range.size);
    if (fs.upload_words.size() * sizeof(u32) < range.size) {
        fs.upload_words.push_back(argument); // Words past the size: ProcessData drops them
    }
    if (!last_call || fs.upload_words.size() * sizeof(u32) < range.size) {
        return;
    }
    GetFrontQmd().NoteUpload(
        &memory_manager, range.address,
        std::span<const u8>{reinterpret_cast<const u8*>(fs.upload_words.data()),
                            static_cast<size_t>(range.size)},
        split.Position(), fs.upload_prior);
    fs.upload_kept = false;
}

void KeplerCompute::FrontNoteUploadBatch(VideoCommon::GpuSplit& split, FrontState& fs,
                                         std::span<const u32> words, bool last_call) {
    if (words.empty()) {
        return;
    }
    Upload::Registers upload;
    std::memcpy(&upload, fs.registers.data() + KEPLER_COMPUTE_REG_INDEX(upload), sizeof(upload));
    const bool linear = (fs.registers[KEPLER_COMPUTE_REG_INDEX(exec_upload)] & 1) != 0;
    const auto range = Upload::UploadedRange(upload, linear);
    if (fs.upload_kept &&
        (range.address != fs.upload_range.address || range.size != fs.upload_range.size ||
         split.MemoryWritesTarget(memory_manager, range.address, range.size) != fs.upload_last)) {
        fs.upload_kept = false;
    }
    split.NoteWrite(memory_manager, range.address, range.size);
    split.NotePlacedWriter(memory_manager, range.address, range.size);
    if (!fs.upload_kept) {
        return;
    }
    fs.upload_last = split.MemoryWritesTarget(memory_manager, range.address, range.size);
    const size_t max_words = (static_cast<size_t>(range.size) + sizeof(u32) - 1) / sizeof(u32);
    if (fs.upload_words.size() < max_words) {
        const size_t take = (std::min)(words.size(), max_words - fs.upload_words.size());
        fs.upload_words.insert(fs.upload_words.end(), words.data(), words.data() + take);
    }
    if (!last_call || fs.upload_words.size() * sizeof(u32) < range.size) {
        return;
    }
    GetFrontQmd().NoteUpload(
        &memory_manager, range.address,
        std::span<const u8>{reinterpret_cast<const u8*>(fs.upload_words.data()),
                            static_cast<size_t>(range.size)},
        split.Position(), fs.upload_prior);
    fs.upload_kept = false;
}


bool KeplerCompute::FrontRunsMacroWord(u32 method) const {
    const auto& executing = front ? front->executing_macro : native_executing_macro;
    return method >= 0xe00 && method < native_registers.size() &&
           (executing || (method & 1) == 0);
}

void KeplerCompute::FrontNoteReport(VideoCommon::GpuSplit& split, const FrontState& fs,
                                    u32 control) {
    // SET_REPORT_SEMAPHORE_D was sent: what ProcessNativeReportSemaphore will write on the back.
    const u32 operation = control & 3;
    if (operation != 0 && operation != 2) {
        return;
    }
    const GPUVAddr address =
        (GPUVAddr{fs.registers[0x6c0] & 0x1ffffff} << 32) | fs.registers[0x6c1];
    const auto device = memory_manager.GpuToCpuAddress(address);
    if (!device) {
        return;
    }
    // A reduction combines the payload with the word's value then, in a SignalFence operation.
    // Else one word is a fence-flagged report.
    const bool reduction = ((control >> 3) & 1) != 0;
    const bool one_word = ((control >> 28) & 1) != 0;
    const auto landing = reduction ? VideoCommon::GpuSplit::FenceLanding()
                                   : VideoCommon::GpuSplit::ReportLanding(one_word);
    split.NoteSemaphoreWrite(*device, fs.registers[0x6c2], !reduction, false, landing);
    if (!reduction && !one_word) {
        // 64 bits (a timestamp follows).
        split.NoteSemaphoreWrite(*device + 4, 0, true, false, landing);
        split.NoteUnknownWrites(*device + 8, 8, landing);
    }
}

// LOAD_INLINE_QMD_DATA's last word (ProcessNativeMethod): the back writes the inline QMD to its
// address and launches it, unless the QMD waits for a PCAS to schedule it.
void KeplerCompute::FrontInlineQmd(VideoCommon::GpuSplit& split, const FrontState& fs,
                                   u32 last_word) {
    const GPUVAddr address = ((GPUVAddr{fs.registers[0xc6]} << 32) | fs.registers[0xc7]) << 8;
    if (!memory_manager.IsFullyMappedRange(address, 256)) {
        // The back writes nothing either, unless a change of the mappings still queued changes
        // that.
        if (!split.Ran(split.LastMappingChange())) {
            GetFrontQmd().Lose();
            split.NoteUnplacedWrite();
            split.NoteWriter();
        }
        return;
    }
    split.NoteWrite(memory_manager, address, 256);
    split.NotePlacedWriter(memory_manager, address, 256);
    // The words the back writes (registers 0xc8 to 0x107).
    NativeQmdScheduler::Descriptor qmd;
    std::memcpy(qmd.data(), fs.registers.data() + 0xc8, sizeof(qmd));
    qmd[63] = last_word;
    if (const auto device = memory_manager.GpuToCpuAddress(address)) {
        GetFrontQmd().NoteInlineWrite(split, *device, qmd);
    }
    if ((fs.registers[0xa7] & (1U << 24)) != 0 || (fs.registers[0xcc] & (1U << 12)) == 0) {
        auto& view = GetFrontQmd();
        const bool placed = view.Signal(
            split, FrontQmdMemory{memory_manager}, address, 3, &qmd,
            [&](const NativeQmdScheduler::Descriptor& launched) {
                return PlaceNativeQmdWrites(split, view, memory_manager, launched);
            });
        if (!placed) {
            split.NoteWriter();
        }
    }
}

void KeplerCompute::FrontCallMultiMethod(Core::System& system, VideoCommon::GpuSplit& split,
                                         u32 method, const u32* base_start, u32 amount,
                                         u32 methods_pending, const GPUVAddr* segment) {
    auto& fs = Front(split);
    if (method >= 0xe00 && method < fs.registers.size()) {
        if (!fs.executing_macro) {
            if (method & 1) {
                LOG_ERROR(HW_GPU, "Native compute macro starts on argument method");
                return;
            }
            fs.executing_macro = method;
        }
        fs.parameters.insert(fs.parameters.end(), base_start, base_start + amount);
        if (amount == methods_pending) {
            FrontRunMacro(system, split, fs);
        }
        return;
    }
    if (method >= fs.registers.size()) {
        split.MultiMethod(this, method, base_start, amount, methods_pending, segment,
                          FrontWrites(method));
        split.NoteWriter();
        return;
    }
    for (u32 i = 0; i < amount; ++i) {
        FrontApply(fs, method, base_start[i]);
    }
    if (IsQmdMethod(method)) {
        GetFrontQmd().MaybeTakeOver(split, native_qmd);
    }
    const VideoCommon::GpuSplit::PublishHold hold{split, IsQmdMethod(method)};
    split.MultiMethod(this, method, base_start, amount, methods_pending, segment,
                      FrontWrites(method));
    if (method == KEPLER_COMPUTE_REG_INDEX(data_upload)) {
        FrontNoteUploadBatch(split, fs, std::span<const u32>{base_start, amount},
                             methods_pending <= amount);
    } else {
        // The back runs them one by one; what they write is the back's once it ran them all.
        for (u32 i = 0; i < amount; ++i) {
            FrontNoteWrites(split, fs, method, base_start[i], methods_pending - i <= 1);
        }
    }
    FrontQmdCheck(split);
}

bool KeplerCompute::FrontTakeListWords(VideoCommon::GpuSplit& split, u32 method, u32 count,
                                       u32 slot) {
    if (!native_mode || native_data_ram == nullptr) {
        return false;
    }
    auto& fs = Front(split);
    if (fs.executing_macro || !fs.parameters.empty()) {
        return false; // Not a call's first parameter
    }
    if (!list_front) {
        list_front = std::make_unique<Nx2ListIndirect::ComputeFront>();
    }
    const auto positions = FrontMacroPositions(fs);
    const u32 start = positions[((method - 0xe00) / 2) % positions.size()];
    const auto& macro = FrontMacroEngine(fs);
    const auto no_emit = [](u32, u32) {
        return false;
    };
    std::vector<u32> no_params;
    ListCallContext<decltype(no_emit)> context{macro.native_code,
                                               macro.native_code_generation,
                                               start,
                                               no_params,
                                               std::span<u32>{*native_data_ram},
                                               fs.registers,
                                               fs.upload,
                                               split,
                                               memory_manager,
                                               rasterizer,
                                               this,
                                               fs.registers,
                                               native_registers,
                                               no_emit};
    return list_front->PrepareCall(context, Nx2ListIndirect::GetChannel(native_data_ram), slot,
                                   count);
}

void KeplerCompute::FrontRunMacro(Core::System& system, VideoCommon::GpuSplit& split,
                                  FrontState& fs) {
    const auto positions = FrontMacroPositions(fs);
    const u32 method = *fs.executing_macro;
    const u32 slot = static_cast<u32>(((method - 0xe00) / 2) % positions.size());
    const u32 start = positions[slot];
    fs.executing_macro.reset();
    auto& macro = FrontMacroEngine(fs);
    const bool use_compute_bank = fs.compute_uploaded;
    if (native_data_ram) {
        macro.native_interpreter.active_dram = native_data_ram;
    }
    VideoCommon::Nx2Profile::Scope profile_scope{VideoCommon::Nx2Profile::Zone::Macro};
    namespace ListTrace = VideoCommon::ListMacroTrace;
    ListTrace::Call* const trace =
        ListTrace::g_enabled
            ? ListTrace::BeginCall(ListTrace::Engine::Compute, static_cast<EngineInterface*>(this),
                                   method, macro.native_code, macro.native_code_generation, start,
                                   fs.parameters, *macro.native_interpreter.active_dram,
                                   fs.registers)
            : nullptr;
    const auto read = [&fs, trace](u32 address) {
        const u32 value = address < fs.registers.size() ? fs.registers[address] : 0U;
        ListTrace::NoteRead(trace, address, value);
        return value;
    };
    const auto emit = [&](u32 address, u32 value) {
        if (address >= 0xe00) {
            return false;
        }
        ListTrace::NoteWrite(trace, address, value);
        FrontApply(fs, address, value, true);
        if (IsQmdMethod(address)) {
            GetFrontQmd().MaybeTakeOver(split, native_qmd);
        }
        const VideoCommon::GpuSplit::PublishHold hold{split, IsQmdMethod(address)};
        split.MacroWrite(this, address, value, FrontWrites(address));
        FrontNoteWrites(split, fs, address, value, true);
        FrontQmdCheck(split);
        constexpr u32 MemAddressA = 0x154, MemAddressB = 0x155, DataRamAddress = 0x156;
        constexpr u32 DmaRead = 0x157, DmaReadFifoed = 0x158, DmaWrite = 0x159;
        constexpr u32 DmaReduction = 0x15a, DmaSync = 0x15c;
        if (address == DmaRead || address == DmaReadFifoed) [[unlikely]] {
            const GPUVAddr source =
                (GPUVAddr{fs.registers[MemAddressA] & 0x1ffffff} << 32) |
                fs.registers[MemAddressB];
            const u32 ram = fs.registers[DataRamAddress];
            const u32 words = std::min<u32>(value, 0x1000);
            const size_t read_bytes = size_t{words} * sizeof(u32);
            split.WaitForWrites(memory_manager, source, read_bytes);
            if (memory_manager.IsMemoryDirty(source, read_bytes,
                                             VideoCommon::CacheType::BufferCache) ||
                (rasterizer != nullptr &&
                 VideoCommon::QueryDma::HoldsReports(memory_manager, *rasterizer, source,
                                                     read_bytes))) {
                split.Drain(VideoCommon::DrainSite::MacroDmaRead);
                if (memory_manager.IsMemoryDirty(source, read_bytes,
                                                 VideoCommon::CacheType::BufferCache)) {
                    split.Run(
                        [memory = &memory_manager, source, read_bytes] {
                            memory->FlushRegion(source, read_bytes,
                                                VideoCommon::CacheType::BufferCache);
                        },
                        VideoCommon::DrainSite::MacroDmaFlush);
                }
                if (rasterizer != nullptr) {
                    split.Run(
                        [this, source, read_bytes] {
                            VideoCommon::QueryDma::FlushPending(memory_manager, *rasterizer, source,
                                                                read_bytes);
                        },
                        VideoCommon::DrainSite::MacroDmaFlush);
                }
            }
            auto& dram = *macro.native_interpreter.active_dram;
            for (u32 i = 0; i < words; ++i) {
                const u32 word = memory_manager.Read<u32>(source + u64{i} * sizeof(u32));
                if (address == DmaReadFifoed) {
                    fs.parameters.push_back(word);
                } else if (ram + i < dram.size()) {
                    dram[ram + i] = word;
                }
            }
        } else if (address == DmaWrite) [[unlikely]] {
            const GPUVAddr dest =
                (GPUVAddr{fs.registers[MemAddressA] & 0x1ffffff} << 32) |
                fs.registers[MemAddressB];
            const u32 ram = fs.registers[DataRamAddress];
            const u32 words = std::min<u32>(value, 0x1000);
            if (words > 0) {
                const size_t write_bytes = size_t{words} * sizeof(u32);
                split.WaitForWrites(memory_manager, dest, write_bytes);
                if (memory_manager.IsMemoryDirty(dest, write_bytes,
                                                 VideoCommon::CacheType::BufferCache)) {
                    split.Run(
                        [memory = &memory_manager, dest, write_bytes] {
                            memory->FlushRegion(dest, write_bytes,
                                                VideoCommon::CacheType::BufferCache);
                        },
                        VideoCommon::DrainSite::MacroDmaFlush);
                }
                const auto& dram = *macro.native_interpreter.active_dram;
                std::array<u32, 0x1000> dma_words;
                for (u32 i = 0; i < words; ++i) {
                    dma_words[i] = ram + i < dram.size() ? dram[ram + i] : 0U;
                }
                memory_manager.WriteBlockUnsafe(dest, dma_words.data(), write_bytes);
                split.Defer(
                    [memory = &memory_manager, dest, write_bytes] {
                        memory->InvalidateRegion(dest, write_bytes,
                                                 VideoCommon::CacheType::BufferCache);
                    },
                    VideoCommon::GpuSplit::FastDrawNeutral, VideoCommon::GpuSplit::Writes::Noted);
                split.NoteWrite(memory_manager, dest, write_bytes);
            }
        } else if (address == DmaReduction) [[unlikely]] {
            const GPUVAddr dest =
                (GPUVAddr{fs.registers[MemAddressA] & 0x1ffffff} << 32) |
                fs.registers[MemAddressB];
            const u32 ram = fs.registers[DataRamAddress];
            const bool is_64 = ((value >> 8) & 1) != 0;
            const size_t bytes = is_64 ? sizeof(u64) : sizeof(u32);
            split.WaitForWrites(memory_manager, dest, bytes);
            if (memory_manager.IsMemoryDirty(dest, bytes, VideoCommon::CacheType::BufferCache) ||
                (rasterizer != nullptr &&
                 VideoCommon::QueryDma::HoldsReports(memory_manager, *rasterizer, dest, bytes))) {
                split.Drain(VideoCommon::DrainSite::MacroDmaRead);
                if (memory_manager.IsMemoryDirty(dest, bytes,
                                                 VideoCommon::CacheType::BufferCache)) {
                    split.Run(
                        [memory = &memory_manager, dest, bytes] {
                            memory->FlushRegion(dest, bytes, VideoCommon::CacheType::BufferCache);
                        },
                        VideoCommon::DrainSite::MacroDmaFlush);
                }
                if (rasterizer != nullptr) {
                    split.Run(
                        [this, dest, bytes] {
                            VideoCommon::QueryDma::FlushPending(memory_manager, *rasterizer, dest,
                                                                bytes);
                        },
                        VideoCommon::DrainSite::MacroDmaFlush);
                }
            }
            const auto& dram = *macro.native_interpreter.active_dram;
            if (is_64) {
                const u64 lo = ram < dram.size() ? dram[ram] : 0U;
                const u64 hi = ram + 1 < dram.size() ? dram[ram + 1] : 0U;
                const u64 operand = lo | (hi << 32);
                const u64 current = memory_manager.Read<u64>(dest);
                const u64 updated =
                    TuringMacroInterpreter::ApplyDmaReduction<u64, s64>(value, current, operand);
                memory_manager.WriteBlockUnsafe(dest, &updated, sizeof(updated));
            } else {
                const u32 operand = ram < dram.size() ? dram[ram] : 0U;
                const u32 current = memory_manager.Read<u32>(dest);
                const u32 updated =
                    TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(value, current, operand);
                memory_manager.WriteBlockUnsafe(dest, &updated, sizeof(updated));
            }
            split.Defer(
                [memory = &memory_manager, dest, bytes] {
                    memory->InvalidateRegion(dest, bytes, VideoCommon::CacheType::BufferCache);
                },
                VideoCommon::GpuSplit::FastDrawNeutral, VideoCommon::GpuSplit::Writes::Noted);
            split.NoteWrite(memory_manager, dest, bytes);
        } else if (address == DmaSync) [[unlikely]] {
            const u32 ram = fs.registers[DataRamAddress];
            auto& dram = *macro.native_interpreter.active_dram;
            if (ram < dram.size()) {
                dram[ram] = value;
            }
        }
        return true;
    };
    if (list_front && native_data_ram != nullptr) {
        // GPU-written list words among the call's parameters or within its reach: a tagged run
        // that leaves them to the back, or the words themselves first (Nx2ListIndirect).
        ListCallContext<decltype(emit)> context{macro.native_code,
                                                macro.native_code_generation,
                                                start,
                                                fs.parameters,
                                                std::span<u32>{*native_data_ram},
                                                fs.registers,
                                                fs.upload,
                                                split,
                                                memory_manager,
                                                rasterizer,
                                                this,
                                                fs.registers,
                                                native_registers,
                                                emit};
        bool concretized{};
        Nx2ListIndirect::Reason reason{};
        if (list_front->Run(context, Nx2ListIndirect::GetChannel(native_data_ram), concretized,
                            reason)) {
            if (trace != nullptr) {
                ListTrace::EndCall(*trace, true); // The words are the back's, as on the back
            }
            fs.parameters.clear();
            return;
        }
        if (concretized) {
            Nx2ListIndirect::Stats::NoteConcretized(reason);
        }
    }
    u32 last_pc = ~0U;
    boost::container::small_vector<u32, 64> upload_batch;
    const auto flush_upload_batch = [&] {
        if (upload_batch.empty()) {
            return;
        }
        constexpr u32 data_method = KEPLER_COMPUTE_REG_INDEX(data_upload);
        const u32 count = static_cast<u32>(upload_batch.size());
        split.MultiMethod(this, data_method, upload_batch.data(), count, count, nullptr,
                          FrontWrites(data_method));
        FrontNoteUploadBatch(split, fs, upload_batch, true);
        upload_batch.clear();
    };
    const auto batched_emit = [&](u32 address, u32 value) {
        if (address == KEPLER_COMPUTE_REG_INDEX(data_upload)) {
            ListTrace::NoteWrite(trace, address, value);
            ++fs.upload.words;
            fs.registers[address] = value;
            upload_batch.push_back(value);
            return true;
        }
        flush_upload_batch();
        return emit(address, value);
    };
#ifdef ARCHITECTURE_x86_64
    if (!macro.native_jit) {
        macro.native_jit = std::make_shared<TuringMacroJit>();
    }
    const bool capture_pc = VideoCommon::MmeCapture::active;
    macro.native_jit->Prepare(macro.native_code, macro.native_code_generation, capture_pc);
    const auto result =
        trace != nullptr && trace->data_ram
            ? macro.native_interpreter.Execute(macro.native_code, start, fs.parameters, read,
                                               batched_emit)
            : macro.native_jit->Execute(start, fs.parameters,
                                        std::span<u32>{*macro.native_interpreter.active_dram}, read,
                                        batched_emit, capture_pc ? &last_pc : nullptr);
#else
    const auto result = macro.native_interpreter.Execute(macro.native_code, start, fs.parameters,
                                                         read, batched_emit);
#endif
    flush_upload_batch();
    if (!result.success) {
        macro.native_execution_failed = true;
        LOG_ERROR(HW_GPU, "Native MME (split front) failed: compute start={:#x}, consumed={}, error={}",
                  start, result.consumed, result.error);
        if (VideoCommon::MmeCapture::active) {
            VideoCommon::MmeCapture::Fail(
                memory_manager.GetID(), this,
                !native_context ? "standalone" : use_compute_bank ? "compute" : "3d",
                method, slot, start, result, last_pc, macro.native_code, fs.parameters);
        }
    }
    if (trace != nullptr) {
        ListTrace::EndCall(*trace, false, macro.native_interpreter.data_ram_reads,
                           macro.native_interpreter.data_ram_writes);
    }
    fs.parameters.clear();
}

} // namespace Tegra::Engines
