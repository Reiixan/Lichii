// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "common/common_types.h"
#include "common/fs/file.h"
#include "common/fs/fs_util.h"

namespace {
// U+2019 is in Windows-1252, so reading its UTF-8 bytes in the ANSI code page gives mojibake
// rather than an error; the CJK characters are in no single-byte code page.
struct NonAsciiDir {
    std::filesystem::path root;
    NonAsciiDir() {
        std::u8string name = u8"lichii-fs-utf8-Yoshi\u2019s Wooly World Amiibo-\u65e5\u672c-";
        name += Common::FS::ToU8String(std::to_string(std::random_device{}()));
        root = std::filesystem::temp_directory_path() / name;
        std::filesystem::create_directories(root);
    }
    ~NonAsciiDir() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};
} // namespace

TEST_CASE("IOFile treats std::string paths as UTF-8", "[fs]") {
    using Common::FS::FileAccessMode;
    const NonAsciiDir dir;
    const auto native = dir.root / u8"amiibo.bin";
    const std::string utf8 = Common::FS::PathToUTF8String(native);
    constexpr std::array<u8, 4> data{0x04, 0x01, 0x02, 0x03};

    {
        Common::FS::IOFile file{utf8, FileAccessMode::Write};
        REQUIRE(file.IsOpen());
        CHECK(file.GetPath() == native);
        CHECK(file.Write(data) == data.size());
    }
    REQUIRE(std::filesystem::is_regular_file(native));
    CHECK(std::filesystem::file_size(native) == data.size());

    {
        const Common::FS::IOFile file{std::string_view{utf8}, FileAccessMode::Read};
        REQUIRE(file.IsOpen());
        std::array<u8, 4> read{};
        CHECK(file.Read(read) == read.size());
        CHECK(read == data);
    }

    Common::FS::IOFile file;
    file.Open(utf8, FileAccessMode::Read);
    CHECK(file.IsOpen());
    file.Open(std::string_view{utf8}, FileAccessMode::Read);
    CHECK(file.IsOpen());
}

TEST_CASE("IOFile::ReadAt supports concurrent reads and EOF", "[fs]") {
    using Common::FS::FileAccessMode;
    using Common::FS::FileShareFlag;
    using Common::FS::FileType;
    const NonAsciiDir dir;
    const auto path = dir.root / "concurrent.bin";
    constexpr size_t TotalBytes = 2 * 1024 * 1024 + 137;
    std::vector<u8> payload(TotalBytes);
    for (size_t i = 0; i < TotalBytes; ++i) {
        payload[i] = static_cast<u8>((i * 131 + (i >> 8) * 17) & 0xFF);
    }
    {
        Common::FS::IOFile writer{path, FileAccessMode::Write, FileType::BinaryFile};
        REQUIRE(writer.IsOpen());
        REQUIRE(writer.WriteSpan<u8>(payload) == TotalBytes);
    }

    Common::FS::IOFile moved_src{path, FileAccessMode::Read, FileType::BinaryFile,
                                 FileShareFlag::ShareReadOnly};
    REQUIRE(moved_src.IsOpen());
    Common::FS::IOFile reader{std::move(moved_src)};
    REQUIRE(reader.IsOpen());
    REQUIRE_FALSE(moved_src.IsOpen());

    std::atomic<bool> ok{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 rng{static_cast<u32>(0xC0FFEE + t)};
            std::vector<u8> buf(65536);
            for (int iter = 0; iter < 120; ++iter) {
                const size_t offset = rng() % TotalBytes;
                const size_t len = 1 + (rng() % buf.size());
                const size_t expected = (std::min)(len, TotalBytes - offset);
                const size_t got = reader.ReadAt(offset, std::span<u8>{buf.data(), len});
                if (got != expected ||
                    std::memcmp(buf.data(), payload.data() + offset, expected) != 0) {
                    ok.store(false, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    REQUIRE(ok.load());

    std::array<u8, 16> past_eof{};
    CHECK(reader.ReadAt(TotalBytes + 64, past_eof) == 0);
}
