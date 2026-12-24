// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <random>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stb_dxt.h>

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "video_core/textures/bcn.h"

namespace {

// One 4x4 block of one of six patterns.
std::array<u8, 64> MakeBlock(std::mt19937& rng, u32 kind) {
    std::array<u8, 64> pixels;
    const u32 first = static_cast<u32>(rng());
    const u32 second = static_cast<u32>(rng());
    for (u32 i = 0; i < 16; ++i) {
        const u32 noise = static_cast<u32>(rng());
        for (u32 c = 0; c < 4; ++c) {
            const u32 a = (first >> (8 * c)) & 0xFF;
            const u32 b = (second >> (8 * c)) & 0xFF;
            const u32 n = (noise >> (8 * c)) & 0xFF;
            u32 value = n;
            switch (kind) {
            case 1: // One color
                value = a;
                break;
            case 2: // Two colors
                value = (noise & 1) != 0 ? a : b;
                break;
            case 3: // A gradient between two colors
                value = (a * (15 - i) + b * i) / 15;
                break;
            case 4: // Nearly flat
                value = (std::min)(a + n % 4, 255U);
                break;
            case 5: // Only the extremes
                value = (n & 1) != 0 ? 255 : 0;
                break;
            default: // Noise
                break;
            }
            pixels[i * 4 + c] = static_cast<u8>(value);
        }
        if ((first & 0x10000) != 0) {
            pixels[i * 4 + 3] = 255;
        }
    }
    return pixels;
}

// The same image through stb_dxt, block by block. Pixels past the edge are zero, and BC1 drops
// pixels with alpha below 128.
std::vector<u8> Expected(const std::vector<u8>& image, u32 width, u32 height, u32 depth, bool bc1) {
    const size_t bytes = bc1 ? 8 : 16;
    std::vector<u8> output(size_t{Common::DivCeil(width, 4U)} * Common::DivCeil(height, 4U) *
                           depth * bytes);
    u8* dest = output.data();
    for (u32 z = 0; z < depth; ++z) {
        for (u32 y = 0; y < height; y += 4) {
            for (u32 x = 0; x < width; x += 4, dest += bytes) {
                std::array<u8, 64> block{};
                bool any_alpha = false;
                for (u32 j = 0; j < (std::min)(4U, height - y); ++j) {
                    for (u32 i = 0; i < (std::min)(4U, width - x); ++i) {
                        const u8* const pixel =
                            &image[((size_t{z} * height + y + j) * width + x + i) * 4];
                        if (bc1 && pixel[3] < 128) {
                            any_alpha = true;
                            continue;
                        }
                        std::memcpy(&block[(j * 4 + i) * 4], pixel, 4);
                        if (bc1) {
                            block[(j * 4 + i) * 4 + 3] = 255;
                        }
                    }
                }
                if (bc1) {
                    stb_compress_bc1_block(dest, block.data(), any_alpha, STB_DXT_NORMAL);
                } else {
                    stb_compress_bc3_block(dest, block.data(), STB_DXT_NORMAL);
                }
            }
        }
    }
    return output;
}

} // Anonymous namespace

// With FMA the compiler may round stb_dxt and the SSE4.1 encoder differently.
#ifndef __FMA__
TEST_CASE("BC1 and BC3 compression matches stb_dxt", "[bcn_compress]") {
    std::mt19937 rng{1};
    const std::array<std::array<u32, 3>, 6> sizes{
        {{256, 256, 1}, {253, 126, 3}, {4, 4, 1}, {3, 3, 2}, {1, 9, 1}, {130, 5, 1}}};
    for (const auto& [width, height, depth] : sizes) {
        CAPTURE(width, height, depth);
        std::vector<u8> image(size_t{width} * height * depth * 4);
        for (u32 z = 0; z < depth; ++z) {
            for (u32 y = 0; y < height; y += 4) {
                for (u32 x = 0; x < width; x += 4) {
                    const std::array<u8, 64> block = MakeBlock(rng, (x / 4 + y / 4) % 6);
                    for (u32 j = 0; j < (std::min)(4U, height - y); ++j) {
                        std::memcpy(&image[((size_t{z} * height + y + j) * width + x) * 4],
                                    &block[j * 16], (std::min)(4U, width - x) * 4);
                    }
                }
            }
        }
        std::vector<u8> output = Expected(image, width, height, depth, true);
        const std::vector<u8> bc1 = output;
        std::fill(output.begin(), output.end(), u8{0});
        Tegra::Texture::BCN::CompressBC1(image, width, height, depth, output);
        CHECK(std::ranges::equal(output, bc1));

        output = Expected(image, width, height, depth, false);
        const std::vector<u8> bc3 = output;
        std::fill(output.begin(), output.end(), u8{0});
        Tegra::Texture::BCN::CompressBC3(image, width, height, depth, output);
        CHECK(std::ranges::equal(output, bc3));
    }
}
#endif
