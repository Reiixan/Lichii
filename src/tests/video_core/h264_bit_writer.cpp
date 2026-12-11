// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/host1x/codecs/h264.h"

namespace {

std::vector<u8> WriteUe(u32 value) {
    Tegra::Decoders::H264BitWriter writer;
    writer.WriteUe(value);
    writer.End();
    return writer.GetByteArray();
}

} // namespace

TEST_CASE("H264 Exp-Golomb codes cover every u32", "[video_core][h264]") {
    // 00100, then the stop bit.
    CHECK(WriteUe(3) == std::vector<u8>{0x24});
    // 31 zeros, 1, the 31 bits of 0x7fffffff, then the stop bit.
    CHECK(WriteUe(0xfffffffe) ==
          std::vector<u8>{0x00, 0x00, 0x00, 0x01, 0xff, 0xff, 0xff, 0xff});
    // 32 zeros, 1, 32 zeros, then the stop bit: a guest field of 0 minus 1.
    CHECK(WriteUe(0xffffffff) ==
          std::vector<u8>{0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x40});
}
