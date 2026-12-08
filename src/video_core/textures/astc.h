// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>

namespace Tegra::Texture::ASTC {

void Decompress(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                uint32_t block_width, uint32_t block_height, std::span<uint8_t> output);

/// True if no 16-byte block in `data` decodes to alpha below 1.
bool IsOpaque(std::span<const uint8_t> data);

/// True if no 16-byte block across all 16-byte-aligned `spans` decodes to alpha below 1.
bool IsOpaque(std::span<const std::span<const uint8_t>> spans);

} // namespace Tegra::Texture::ASTC
