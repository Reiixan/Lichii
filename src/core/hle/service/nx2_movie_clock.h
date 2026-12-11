// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <optional>

#include "common/common_types.h"

namespace Service {

// The clock a video decoder session (nx2:vdecsvc) drops late frames by: the pts the movie's
// audio has reached. Times are host microseconds; pause_end is when emulation last resumed.
class Nx2MovieClock {
public:
    // A longer gap between acquires is a pause, a longer lag a jump in the stream; both restart
    // the clock.
    static constexpr s64 PauseGap = 1'000'000;
    static constexpr s64 MaxCatchUp = 3'000'000;

    void Reset() {
        offset.reset();
        last_acquire_interval = 0;
    }

    // A client that holds the frame it acquired last through this many of its own presents before
    // it gives an older image back shows frames at its own time.
    static constexpr u64 PacedPresents = 2;

    // The client acquired the frame at pts, at present count presents. The clock starts from the
    // first acquire and runs in real time from there. A frame acquired ahead of the clock doesn't
    // move it: Kirby Air Riders takes a frame before it shows it and holds it until its own clock
    // reaches it, and following those acquires ran the clock ahead of the picture, so 563 of 588
    // frames came out late.
    void Acquired(s64 now, u64 pts, s64 pause_end, u64 presents, s64 frame_interval = 0) {
        const s64 acquired_offset = now - static_cast<s64>(pts);
        if (!offset || now - last_acquire > PauseGap || pause_end > last_acquire ||
            pts < last_acquired_pts || acquired_offset - *offset > MaxCatchUp) {
            offset = acquired_offset;
        }
        last_acquire = now;
        last_acquired_pts = pts;
        last_acquire_presents = presents;
        last_acquire_interval = frame_interval > 0 ? frame_interval : 0;
    }

    // Records the acquired frame's interval when the following frame is decoded while the client
    // still holds it, without overwriting an interval already known for that frame.
    void SetFrameInterval(u64 pts, s64 frame_interval) {
        if (offset && last_acquire_interval == 0 && last_acquired_pts == pts &&
            frame_interval > 0) {
            last_acquire_interval = frame_interval;
        }
    }

    // The client gave an image back while it still held the frame it acquired last: an older one,
    // or (own_image) that frame's own. If it held that frame through PacedPresents presents, it
    // waited for its own clock to reach it and shows it now, so the clock moves to it. Kirby Air
    // Riders can start its clock well after its first acquire; a clock started at that acquire
    // stayed that far ahead for the whole movie, and every frame between the ones it held was
    // dropped. A client that shows frames as it gets them (Ocarina of Time) gives the older image
    // back within a present and isn't followed.
    // A client with one image gives back that frame's own image. Xenoblade Chronicles 3's movie
    // player (nn::movie) starts its audio clock ~0.4 s after its first acquire and holds each frame
    // until that clock reaches it. One that shows frames as it gets them holds each for about a
    // frame interval, or through PacedPresents presents (60 fps game, 30 fps movie; a slow game
    // makes those longer than a frame interval), so its own image is followed only once held
    // through more presents and for 1.5 frame intervals: following it would move the clock back
    // by its own delay on every frame, and late frames would never be dropped. A clock two frame
    // intervals ahead hands each frame two intervals early, so a longer threshold would keep it.
    // shortcut: a one-image client that shows frames as it gets them and holds each through more
    // than PacedPresents presents and 1.5 intervals is still followed; tell it apart by more than
    // its hold if a title does that. The reverse case: below ~45 game fps, two frame intervals span
    // at most PacedPresents presents, so a one-image client the clock leads by two intervals or
    // more (audio stalls too short to follow) is not followed again and every other frame drops.
    // A hold caused by a stall of the client rather than its clock also moves the clock back.
    // Whether the client giving back released still holds the frame it acquired last (its image
    // is registered, not free and not finished again), and if so whether released is that frame's
    // own image. Nothing when Released must not be told.
    template <typename Registered, typename Free, typename Outputs>
    static std::optional<bool> HeldRelease(std::optional<u32> acquired, u32 released,
                                           const Registered& registered, const Free& free,
                                           const Outputs& outputs) {
        if (!acquired || !registered.contains(*acquired) ||
            std::ranges::find(free, *acquired) != std::ranges::end(free) ||
            std::ranges::any_of(outputs,
                                [&](const auto& output) { return output.image == *acquired; })) {
            return std::nullopt;
        }
        return *acquired == released;
    }

    void Released(s64 now, u64 presents, bool own_image, s64 frame_interval) {
        const u64 held = presents - last_acquire_presents;
        const s64 interval = last_acquire_interval > 0 ? last_acquire_interval : frame_interval;
        const bool paced = own_image ? held > PacedPresents && interval > 0 &&
                                           now - last_acquire >= interval * 3 / 2
                                     : held >= PacedPresents;
        if (offset && paced) {
            offset = now - static_cast<s64>(last_acquired_pts);
        }
    }

    // The pts the movie's audio has reached, unless the client hasn't acquired a frame yet or for
    // a while (paused; the next acquire restarts the clock).
    std::optional<u64> Due(s64 now, s64 pause_end) const {
        if (!offset) {
            return std::nullopt;
        }
        const s64 due = now - *offset;
        if (due < 0 || now - last_acquire > PauseGap || pause_end > last_acquire) {
            return std::nullopt;
        }
        return static_cast<u64>(due);
    }

    // The pts of the frame the client acquired last.
    u64 LastAcquiredPts() const {
        return last_acquired_pts;
    }

private:
    std::optional<s64> offset; ///< Host time minus pts of the frame the clock started from
    s64 last_acquire{};
    u64 last_acquired_pts{};
    u64 last_acquire_presents{};
    s64 last_acquire_interval{};
};

} // namespace Service
