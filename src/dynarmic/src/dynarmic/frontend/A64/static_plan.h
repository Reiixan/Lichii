// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Dynarmic::A64 {

std::vector<std::uint32_t> PlanStaticBlocks(std::span<const std::uint32_t> text,
                                            std::size_t max_blocks);

}  // namespace Dynarmic::A64
