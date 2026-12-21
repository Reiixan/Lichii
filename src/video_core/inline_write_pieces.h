// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <span>

#include "common/common_types.h"
#include "video_core/memory_manager.h"

namespace VideoCommon {

/// The caches see an inline write through the device address of its start, as if the rest
/// followed it in device memory. A write that crosses into a GPU page mapped elsewhere must reach
/// them as separate pieces.
///
/// Returns false, calling nothing, when the caller should handle [address, address + size) whole:
/// it is one device-contiguous range, lies inside one 4 KiB page, or wraps past the top of the
/// 64-bit address space. Otherwise calls piece(gpu_address, piece_bytes) once for each part of the
/// range in address order, covering all of it, and returns true. The parts are each mapped,
/// device-contiguous run, and each unmapped or reserved gap between them, so the caller's handling
/// of a write without a device address (WriteBlock, with its sparse and guard hooks) still sees
/// those bytes. A range that runs past the GPU address space gives no runs, so it is one part,
/// handled as it was before any split.
template <typename Piece>
bool SplitInlineWrite(const Tegra::MemoryManager& memory, GPUVAddr address, std::size_t size,
                      const u8* data, Piece&& piece) {
    // GPU and device pages are at least 4 KiB: a write inside one such page stays in one page.
    constexpr u64 MinPageSize = u64{1} << 12;
    if (size == 0 || (address & (MinPageSize - 1)) + size <= MinPageSize) {
        return false;
    }
    if (size > ~GPUVAddr{0} - address) {
        return false;
    }
    if (memory.IsContinuousRange(address, size)) {
        return false;
    }
    const GPUVAddr end = address + size;
    GPUVAddr cursor = address;
    const auto emit = [&](GPUVAddr from, GPUVAddr to) {
        const auto length = static_cast<std::size_t>(to - from);
        piece(from, std::span<const u8>{data + (from - address), length});
    };
    for (const auto& [run_address, run_size] : memory.GetSubmappedRange(address, size)) {
        // The runs come in address order inside the range; skip anything that does not.
        if (run_address < cursor || run_address >= end) {
            continue;
        }
        const GPUVAddr run_end = run_address + (std::min<u64>)(run_size, end - run_address);
        if (run_address > cursor) {
            emit(cursor, run_address);
        }
        emit(run_address, run_end);
        cursor = run_end;
    }
    if (cursor < end) {
        emit(cursor, end);
    }
    return true;
}

} // namespace VideoCommon
