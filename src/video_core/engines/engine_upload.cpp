// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <limits>

#include "common/algorithm.h"
#include "common/assert.h"
#include "video_core/engines/engine_upload.h"
#include "video_core/guest_memory.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/textures/decoders.h"

namespace Tegra::Engines::Upload {

namespace {

/// The power of two bytes a swizzled upload moves per element (ProcessData).
u32 SwizzleBppShift(const Registers& regs) {
    return Common::FoldRight(
        4U, [](u32 x, u32 y) { return (std::min)(x, static_cast<u32>(std::countr_zero(y))); },
        regs.dest.width, regs.line_length_in, regs.dest.x, static_cast<u32>(regs.dest.Address()));
}

} // Anonymous namespace

WrittenRange UploadedRange(const Registers& regs, bool is_linear) {
    const GPUVAddr address = regs.dest.Address();
    if (is_linear) {
        if (regs.line_count == 0 || regs.line_length_in == 0) {
            return {};
        }
        // The last line ends last, whatever the pitch.
        return {address, u64{regs.dest.pitch} * (regs.line_count - 1) + regs.line_length_in};
    }
    const u32 bpp_shift = SwizzleBppShift(regs);
    return {address, Tegra::Texture::CalculateSize(
                         true, 1U << bpp_shift, regs.dest.width >> bpp_shift, regs.dest.height,
                         regs.dest.depth, regs.dest.BlockHeight(), regs.dest.BlockDepth())};
}

State::State(MemoryManager& memory_manager_, Registers& regs_)
    : regs{regs_}, memory_manager{memory_manager_} {}

State::~State() = default;

void State::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
}

void State::ProcessExec(const bool is_linear_) {
    write_offset = 0;
    flushed_offset = 0;
    // The product of two u32 registers can wrap; an upload that large cannot be buffered.
    const u64 size = u64{regs.line_length_in} * regs.line_count;
    copy_size = size > (std::numeric_limits<u32>::max)() ? 0 : static_cast<u32>(size);
    inner_buffer.resize_destructive(copy_size);
    is_linear = is_linear_;
}

void State::ProcessData(const u32 data, const bool is_last_call) {
    const u32 sub_copy_size = (std::min)(4U, copy_size - write_offset);
    if (sub_copy_size != 0) {
        std::memcpy(inner_buffer.data() + write_offset, &data, sub_copy_size);
    }
    write_offset += sub_copy_size;
    if (!is_last_call) {
        return;
    }
    if (sub_copy_size == 0 && flushed_offset == write_offset) {
        // Nothing arrived since every received word was written: writing again changes nothing.
        return;
    }
    if (native_partial && is_linear && regs.line_count == 1) {
        const u32 count = write_offset - flushed_offset;
        if (count) {
            rasterizer->AccelerateInlineToMemory(regs.dest.Address() + flushed_offset, count,
                std::span<const u8>{inner_buffer.data() + flushed_offset, count});
            flushed_offset = write_offset;
        }
        return;
    }
    // Only what was received: an upload cut short leaves the rest of its destination alone.
    flushed_offset = write_offset;
    ProcessData(std::span<const u8>{inner_buffer.data(), write_offset});
}

// inner_buffer holds every word received so far that a later write may read (native bulk writes
// copy theirs in; a whole upload written straight from the command list is never read back), and
// writes from it cover only [0, write_offset): a later call that writes from it (a switch of mode
// between calls, or a final single word) never writes bytes that were not received.
void State::ProcessData(const u32* data, size_t num_data) {
    if (native_partial && is_linear && regs.line_count == 1) {
        // Words that earlier single-word calls left in inner_buffer go first, so a bulk call never
        // moves flushed_offset past bytes that were not written.
        if (write_offset > flushed_offset) {
            const u32 pending = write_offset - flushed_offset;
            rasterizer->AccelerateInlineToMemory(
                regs.dest.Address() + flushed_offset, pending,
                std::span<const u8>{inner_buffer.data() + flushed_offset, pending});
            flushed_offset = write_offset;
        }
        const auto count = std::min<size_t>(num_data * sizeof(u32), copy_size - write_offset);
        if (count) {
            std::memcpy(inner_buffer.data() + write_offset, data, count);
            rasterizer->AccelerateInlineToMemory(regs.dest.Address() + write_offset, count,
                std::span<const u8>{reinterpret_cast<const u8*>(data), count});
            write_offset += static_cast<u32>(count);
            flushed_offset = write_offset;
        }
        return;
    }
    std::span<const u8> read_buffer(reinterpret_cast<const u8*>(data), num_data * sizeof(u32));
    if (write_offset == 0 && read_buffer.size() >= copy_size) {
        // The whole upload in one call: write it straight from the command list. inner_buffer is
        // not read again before the next exec (write_offset and flushed_offset are at the end).
        write_offset = copy_size;
        flushed_offset = copy_size;
        ProcessData(read_buffer.first(copy_size));
        return;
    }
    // Part of the upload: a call may stop at the end of a command list, and single-word calls may
    // come before or after it. Collect the words, and write the upload once they are all here.
    const size_t count = (std::min)(read_buffer.size(), size_t{copy_size - write_offset});
    if (count != 0) {
        std::memcpy(inner_buffer.data() + write_offset, read_buffer.data(), count);
        write_offset += static_cast<u32>(count);
    }
    // Complete and not written yet: also when single words that were not a last call completed it,
    // and this call brings nothing more it can use.
    if (write_offset == copy_size && flushed_offset != copy_size) {
        flushed_offset = copy_size;
        ProcessData(inner_buffer);
    }
}

void State::ProcessData(std::span<const u8> read_buffer) {
    if (read_buffer.empty()) {
        return;
    }
    const GPUVAddr address{regs.dest.Address()};
    // The registers are read live, and the buffer was sized at exec: never read past it.
    const u64 needed = u64{regs.line_length_in} * regs.line_count;
    if (is_linear) {
        // Each line, as far as the buffer holds it: a partial last line writes its received bytes.
        const u64 line_length = regs.line_length_in;
        for (u64 line = 0; line_length != 0 && line < regs.line_count; ++line) {
            const u64 start = line * line_length;
            if (start >= read_buffer.size()) {
                break;
            }
            const u64 length = (std::min<u64>)(line_length, read_buffer.size() - start);
            const GPUVAddr dest_line = address + line * regs.dest.pitch;
            rasterizer->AccelerateInlineToMemory(
                dest_line, length, read_buffer.subspan(static_cast<size_t>(start), length));
        }
    } else {
        if (read_buffer.size() < needed) {
            return;
        }
        // As UploadedRange places it.
        const u32 bpp_shift = SwizzleBppShift(regs);
        const u32 width = regs.dest.width >> bpp_shift;
        const u32 x_elements = regs.line_length_in >> bpp_shift;
        const u32 x_offset = regs.dest.x >> bpp_shift;
        const u32 bytes_per_pixel = 1U << bpp_shift;
        const std::size_t dst_size = Tegra::Texture::CalculateSize(
            true, bytes_per_pixel, width, regs.dest.height, regs.dest.depth,
            regs.dest.BlockHeight(), regs.dest.BlockDepth());

        Tegra::Memory::GpuGuestMemoryScoped<u8,
                                            Tegra::Memory::GuestMemoryFlags::SafeReadCachedWrite>
            tmp(memory_manager, address, dst_size, &tmp_buffer);

        Tegra::Texture::SwizzleSubrect(tmp, read_buffer, bytes_per_pixel, width, regs.dest.height,
                                       regs.dest.depth, x_offset, regs.dest.y, x_elements,
                                       regs.line_count, regs.dest.BlockHeight(),
                                       regs.dest.BlockDepth(), regs.line_length_in,
                                       memory_manager.UsesNativeTiling());
    }
}

} // namespace Tegra::Engines::Upload
