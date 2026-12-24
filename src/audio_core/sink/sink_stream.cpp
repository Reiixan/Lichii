// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <span>
#include <vector>

#include "audio_core/audio_core.h"
#include "audio_core/common/common.h"
#include "audio_core/sink/input_processing.h"
#include "audio_core/sink/sink_stream.h"
#include "common/common_types.h"
#include "common/fixed_point.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"

namespace AudioCore::Sink {

void SinkStream::AppendBuffer(SinkBuffer& buffer, std::span<s16> samples) {
    if (type == StreamType::In)
        return;

    constexpr s32 min = (std::numeric_limits<s16>::min)();
    constexpr s32 max = (std::numeric_limits<s16>::max)();

    auto lichii_volume = Settings::Volume();
    if (lichii_volume > 1.0f)
        lichii_volume = 0.6f + 20.0f * std::log10(lichii_volume);
    auto const volume = system_volume * device_volume * lichii_volume;
    std::size_t pushed{};
    const auto device_samples = samples.size() / system_channels * device_channels;

    if (system_channels > device_channels) {
        static constexpr std::array<f32, 4> tcoeff{1.0f, 0.596f, 0.354f, 0.707f};
        for (u32 r_offs = 0, w_offs = 0; r_offs < samples.size(); r_offs += system_channels, w_offs += device_channels) {
            std::array<f32, 6> ccoeff{0.f};
            for (u32 i = 0; i < system_channels; ++i)
                ccoeff[i] = f32(samples[r_offs + i]);

            std::array<f32, 6> rcoeff{
                ccoeff[u32(Channels::FrontLeft)],
                ccoeff[u32(Channels::BackLeft)],
                ccoeff[u32(Channels::Center)],
                ccoeff[u32(Channels::LFE)],
                ccoeff[u32(Channels::BackRight)],
                ccoeff[u32(Channels::FrontRight)],
            };

            const f32 left  = rcoeff[0] * tcoeff[0] + rcoeff[2] * tcoeff[1] + rcoeff[3] * tcoeff[2] + rcoeff[1] * tcoeff[3];
            const f32 right = rcoeff[5] * tcoeff[0] + rcoeff[2] * tcoeff[1] + rcoeff[3] * tcoeff[2] + rcoeff[4] * tcoeff[3];

            samples[w_offs + 0] = s16(std::clamp(s32(left * volume),  min, max));
            samples[w_offs + 1] = s16(std::clamp(s32(right * volume), min, max));
        }

        pushed = samples_buffer.Push(samples.subspan(0, device_samples));
    } else if (system_channels < device_channels) {
        std::vector<s16> new_samples(samples.size() / system_channels * device_channels);
        for (u32 r_offs = 0, w_offs = 0; r_offs < samples.size(); r_offs += system_channels, w_offs += device_channels)
            for (u32 channel = 0; channel < system_channels; ++channel)
                new_samples[w_offs + channel] = s16(std::clamp(s32(f32(samples[r_offs + channel]) * volume), min, max));

        pushed = samples_buffer.Push(new_samples);
    } else {
        if (volume != 1.0f) {
            for (u32 i = 0; i < samples.size(); ++i)
                samples[i] = s16(std::clamp(s32(f32(samples[i]) * volume), min, max));
        }

        pushed = samples_buffer.Push(samples);
    }

    if (type == StreamType::Sysmix) {
        ASSERT(pushed == device_samples);
    }
    ++queued_buffers;
    if (type == StreamType::Sysmix) {
        const bool queued = queue.TryEmplace(buffer);
        ASSERT(queued);
    } else {
        queue.EmplaceWait(buffer);
    }
}

/// Leave headroom for the observed host demand, the block already playing, and any timed
/// wait overfill. Both sysmix and the renderer produce blocks of TargetSampleCount frames.
u32 SinkStream::PlaybackQueueLimit(u32 minimum_blocks, u32 extra_blocks) const {
    const u64 ring_blocks =
        SampleRingCapacity / (u64{TargetSampleCount} * device_channels) - 1 - extra_blocks;
    const u64 request = largest_request_frames.load(std::memory_order_relaxed);
    const u64 blocks = (request + TargetSampleCount - 1) / TargetSampleCount + 1;
    return static_cast<u32>(
        (std::min)({(std::max<u64>)(blocks, minimum_blocks), ring_blocks, u64{64}}));
}

u32 SinkStream::SysmixQueueLimit() const {
    return PlaybackQueueLimit(3, 0);
}

bool SinkStream::TryAppendOutputBlock(SinkBuffer& buffer, std::span<s16> samples) {
    if (type != StreamType::Sysmix || !IsReady() || buffer.frames != TargetSampleCount ||
        buffer.frames_played != 0 || buffer.consumed ||
        (system_channels != 2 && system_channels != 6) ||
        (device_channels != 2 && device_channels != 6) ||
        samples.size() != TargetSampleCount * system_channels ||
        queued_buffers.load() >= SysmixQueueLimit()) {
        return false;
    }
    AppendBuffer(buffer, samples);
    return true;
}

/// Return a guest-sized capture buffer with gain, channel conversion, and underrun padding.
std::vector<s16> SinkStream::ReleaseBuffer(u64 num_samples) {
    const auto frames = num_samples / system_channels;
    const auto captured = samples_buffer.Pop(frames * device_channels);
    const auto volume{system_volume * device_volume};
    return ConvertInputSamples(captured, num_samples, device_channels, system_channels, volume);
}

/// Consume fresh input without inventing frames during capture underruns.
std::vector<s16> SinkStream::DrainInputSamples(u64 max_frames) {
    const auto captured = samples_buffer.Pop(max_frames * device_channels);
    const auto frames = captured.size() / device_channels;
    const auto volume = system_volume * device_volume;
    return ConvertInputSamples(captured, frames * system_channels, device_channels, system_channels,
                               volume);
}

void SinkStream::ClearQueue() {
    std::scoped_lock lk{release_mutex};

    samples_buffer.Pop();
    SinkBuffer tmp;
    while (queue.TryPop(tmp));

    queued_buffers = 0;
    playing_buffer = {};
    playing_buffer.consumed = true;
}

/// Update a preview peak or queue guest capture; previews also run while emulation is paused.
void SinkStream::ProcessAudioIn(std::span<const s16> input_buffer, std::size_t num_frames) {
    if (input_preview) {
        const auto peak = InputPeak(input_buffer, input_preview_gain.load());
        auto previous = input_peak.load();
        while (previous < peak && !input_peak.compare_exchange_weak(previous, peak)) {
        }
        return;
    }
    const std::size_t num_channels = GetDeviceChannels();
    const std::size_t frame_size = num_channels;
    const std::size_t frame_size_bytes = frame_size * sizeof(s16);
    size_t frames_written{0};

    // If we're paused or going to shut down, we don't want to consume buffers as coretiming is
    // paused and we'll desync, so just return.
    if (system.IsPaused() || system.IsShuttingDown())
        return;

    while (frames_written < num_frames) {
        // If the playing buffer has been consumed or has no frames, we need a new one
        if (playing_buffer.consumed || playing_buffer.frames == 0) {
            if (!queue.TryPop(playing_buffer)) {
                // If no buffer was available we've underrun, just push the samples and
                // continue.
                samples_buffer.Push(&input_buffer[frames_written * frame_size], (num_frames - frames_written) * frame_size);
                frames_written = num_frames;
                continue;
            }
            // Successfully dequeued a new buffer.
            queued_buffers--;
        }

        // Get the minimum frames available between the currently playing buffer, and the
        // amount we have left to fill
        size_t frames_available{std::min<u64>(playing_buffer.frames - playing_buffer.frames_played, num_frames - frames_written)};

        samples_buffer.Push(&input_buffer[frames_written * frame_size], frames_available * frame_size);

        frames_written += frames_available;
        playing_buffer.frames_played += frames_available;

        // If that's all the frames in the current buffer, add its samples and mark it as
        // consumed
        if (playing_buffer.frames_played >= playing_buffer.frames)
            playing_buffer.consumed = true;
    }

    if (frames_written > 0) {
        std::memcpy(&last_frame[0], &input_buffer[(frames_written - 1) * frame_size], frame_size_bytes);
    }

    // update sample counts fuer audio-ins
    {
        std::scoped_lock lk{sample_count_lock};
        last_sample_count_update_time = system.CoreTiming().GetGlobalTimeNs();
        min_played_sample_count = max_played_sample_count;
        max_played_sample_count += frames_written;
    }
}

/// Render queued PCM with the stream's underrun policy and optional two-second diagnostics.
void SinkStream::ProcessAudioOutAndRender(std::span<s16> output_buffer, std::size_t num_frames) {
    if (num_frames == 0) {
        return;
    }
    const std::size_t num_channels = GetDeviceChannels();
    const std::size_t frame_size = num_channels;
    const std::size_t frame_size_bytes = frame_size * sizeof(s16);
    size_t frames_written{0};
    size_t actual_frames_written{0};

    if (system.IsPaused() || system.IsShuttingDown() ||
        (type == StreamType::Sysmix && !IsReady())) {
        if (system.IsShuttingDown()) {
            std::scoped_lock lk{release_mutex};
            queued_buffers.store(0);
            release_cv.notify_one();
        }
        for (size_t i = 0; i < num_frames; i++)
            std::memset(&output_buffer[i * frame_size], 0, frame_size_bytes);
        return;
    }

    if (type == StreamType::Render) {
        constexpr u32 WindowCallbacks = 512;
        request_window_max = (std::max<u64>)(request_window_max, num_frames);
        if (++request_window_callbacks == WindowCallbacks) {
            request_previous_max = request_window_max;
            request_window_max = 0;
            request_window_callbacks = 0;
        }
        const u64 request = (std::max)(request_window_max, request_previous_max);
        if (request != largest_request_frames.load(std::memory_order_relaxed)) {
            largest_request_frames.store(request, std::memory_order_relaxed);
        }
    } else if (type == StreamType::Sysmix &&
               num_frames > largest_request_frames.load(std::memory_order_relaxed)) {
        largest_request_frames.store(num_frames, std::memory_order_relaxed);
        LOG_INFO(Audio, "sysmix {}: host asks for {} frames per callback, queue limit {} blocks",
                 name, num_frames, SysmixQueueLimit());
    }

    while (frames_written < num_frames) {
        if (playing_buffer.consumed || playing_buffer.frames == 0) {
            std::unique_lock lk{release_mutex};

            if (!queue.TryPop(playing_buffer)) {
                lk.unlock();
                for (size_t i = frames_written; i < num_frames; i++) {
                    if (type == StreamType::Sysmix) {
                        std::memset(&output_buffer[i * frame_size], 0, frame_size_bytes);
                    } else {
                        std::memcpy(&output_buffer[i * frame_size], last_frame.data(), frame_size_bytes);
                    }
                }
                frames_written = num_frames;
                continue;
            }

            --queued_buffers;
            lk.unlock();
            release_cv.notify_one();
        }

        const size_t frames_available = std::min<u64>(playing_buffer.frames - playing_buffer.frames_played, num_frames - frames_written);

        samples_buffer.Pop(&output_buffer[frames_written * frame_size], frames_available * frame_size);

        frames_written += frames_available;
        actual_frames_written += frames_available;
        playing_buffer.frames_played += frames_available;

        if (playing_buffer.frames_played >= playing_buffer.frames)
            playing_buffer.consumed = true;
    }

    std::memcpy(last_frame.data(), &output_buffer[(frames_written - 1) * frame_size], frame_size_bytes);
    activity.Add(Callbacks);
    activity.Add(Frames, num_frames);
    activity.Add(MissingFrames, num_frames - actual_frames_written);
    activity.Set(Queued, queued_buffers.load(std::memory_order_relaxed));
    activity.Touch();

    // EDEN_NX2_AUDIO_LEVEL: log the output peak about every two seconds (is a game audible?).
    if (static const bool meter = std::getenv("EDEN_NX2_AUDIO_LEVEL") != nullptr;
        meter || type == StreamType::Sysmix) {
        for (size_t i = 0; i < num_frames * frame_size; ++i) {
            level_peak = std::max<s32>(level_peak, std::abs(static_cast<s32>(output_buffer[i])));
        }
        level_frames += num_frames;
        if (meter) {
            const u64 missing = num_frames - actual_frames_written;
            level_rendered_frames += actual_frames_written;
            ++level_callbacks;
            level_underrun_callbacks += missing != 0;
            level_max_missing_frames = std::max(level_max_missing_frames, missing);
        }
        if (level_frames >= TargetSampleRate * 2) {
            LOG_INFO(Audio, "Audio output peak over {} frames: {} of 32767", level_frames, level_peak);
            if (meter) {
                LOG_INFO(Audio,
                         "Audio sink {}: callbacks={} requested_frames={} rendered_frames={} "
                         "missing_frames={} underrun_callbacks={} max_missing_frames={}",
                         name, level_callbacks, level_frames, level_rendered_frames,
                         level_frames - level_rendered_frames, level_underrun_callbacks,
                         level_max_missing_frames);
                level_rendered_frames = 0;
                level_callbacks = 0;
                level_underrun_callbacks = 0;
                level_max_missing_frames = 0;
            }
            level_frames = 0;
            level_peak = 0;
        }
    }

    {
        std::scoped_lock lk{sample_count_lock};
        last_sample_count_update_time = system.CoreTiming().GetGlobalTimeNs();
        min_played_sample_count = max_played_sample_count;
        max_played_sample_count += actual_frames_written;
    }
}

u64 SinkStream::GetExpectedPlayedSampleCount() {
    std::scoped_lock lk{sample_count_lock};
    auto cur_time{system.CoreTiming().GetGlobalTimeNs()};
    auto time_delta{cur_time - last_sample_count_update_time};
    auto exp_played_sample_count{min_played_sample_count + (TargetSampleRate * time_delta) / std::chrono::seconds{1}};

    // Add 25ms of latency in sample reporting to allow for some leeway in scheduler timings
    return std::min<u64>(exp_played_sample_count, max_played_sample_count) + TargetSampleCount * 5;
}

void SinkStream::WaitFreeSpace(std::stop_token stop_token, bool pace_bursts) {
    constexpr u32 extra_blocks = 4;
    const u32 limit = PlaybackQueueLimit(max_queue_size, extra_blocks);
    std::unique_lock lk{release_mutex};

    auto can_continue = [this, limit]() {
        return paused || queued_buffers < limit;
    };

    release_cv.wait_for(lk, std::chrono::milliseconds(7), can_continue);

    if (queued_buffers >= limit + extra_blocks) {
        release_cv.wait(lk, stop_token, can_continue);
    }

    if (!pace_bursts || paused ||
        largest_request_frames.load(std::memory_order_relaxed) <= TargetSampleCount) {
        return;
    }

    using Clock = std::chrono::steady_clock;
    constexpr auto render_spacing = std::chrono::microseconds{4500};
    const auto now = Clock::now();
    if (now >= next_render || queued_buffers == 0) {
        next_render = now;
    } else if (release_cv.wait_until(lk, stop_token, next_render,
                                     [this] { return paused || queued_buffers == 0; })) {
        next_render = Clock::now();
    }
    next_render += render_spacing;
}

void SinkStream::SignalPause() {
    {
        std::scoped_lock lk{release_mutex};
        paused = true;
    }
    release_cv.notify_one();
}

} // namespace AudioCore::Sink
