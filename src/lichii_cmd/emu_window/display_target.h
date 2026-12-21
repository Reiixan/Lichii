// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <climits>
#include <optional>
#include <string_view>

namespace EmuWindow {

// Whether a --display <index> launch option names a connected display. When it does, that
// display is the target; when it does not, the caller falls back to the primary display and
// logs the fallback. A negative index means the option was not given, and the caller skips
// window placement entirely.
inline bool DisplayTargetInRange(int requested, int display_count) {
    return requested >= 0 && requested < display_count;
}

// Parses the value of --display. Digits only: anything else (empty, signed, text) is malformed
// and gives nullopt, so the option stays unset. A numeric value of any size is a valid index;
// one too large for an int saturates, so it later names no connected display and takes the
// primary-display fallback like any other out-of-range index.
inline std::optional<int> ParseDisplayIndex(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    long long value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + (c - '0');
        if (value > INT_MAX) {
            value = INT_MAX;
        }
    }
    return static_cast<int>(value);
}

struct WindowSize {
    int width;
    int height;
};

// Fits a window of the given size inside an area (a display's usable bounds) without changing
// its aspect ratio. A window that already fits, and an area with no usable size, come back
// unchanged. The result is never smaller than 1x1.
inline WindowSize FitWindowToArea(int width, int height, int area_width, int area_height) {
    if (width <= 0 || height <= 0 || area_width <= 0 || area_height <= 0) {
        return {width, height};
    }
    if (width <= area_width && height <= area_height) {
        return {width, height};
    }
    // Compare area_width / width against area_height / height without floating point.
    if (static_cast<long long>(area_width) * height <=
        static_cast<long long>(area_height) * width) {
        const int fitted = static_cast<int>(static_cast<long long>(height) * area_width / width);
        return {area_width, fitted < 1 ? 1 : fitted};
    }
    const int fitted = static_cast<int>(static_cast<long long>(width) * area_height / height);
    return {fitted < 1 ? 1 : fitted, area_height};
}

struct WindowOrigin {
    int x;
    int y;
};

// Client-area origin that centres the decorated frame (client plus title bar and borders) inside
// an area. SDL_WINDOWPOS_CENTERED_DISPLAY centres the client rect alone, which leaves the title
// bar above the area when the borders are uneven.
inline WindowOrigin CenterFrameInArea(int area_x, int area_y, int area_width, int area_height,
                                      int client_width, int client_height, int top, int left,
                                      int bottom, int right) {
    const int frame_width = client_width + left + right;
    const int frame_height = client_height + top + bottom;
    return {area_x + (area_width - frame_width) / 2 + left,
            area_y + (area_height - frame_height) / 2 + top};
}

// True when the decorated frame (client at x,y plus the borders) lies fully inside the area.
inline bool FrameInsideArea(int area_x, int area_y, int area_width, int area_height, int client_x,
                            int client_y, int client_width, int client_height, int top, int left,
                            int bottom, int right) {
    return client_x - left >= area_x && client_y - top >= area_y &&
           client_x + client_width + right <= area_x + area_width &&
           client_y + client_height + bottom <= area_y + area_height;
}

} // namespace EmuWindow
