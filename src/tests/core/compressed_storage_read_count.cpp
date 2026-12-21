// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// A compressed section's reads count only the bytes they wrote:
// - An uncompressed entry is checked against its data storage only where it starts, so a table
//   could map an entry's range past the end of that storage. Its data was read from the storage
//   without looking at the count the read returned, and the read was counted in full with the
//   bytes past the storage's end never written. A reader in steps (ReadDeliveredBytes, as
//   ExtractRomFS reads a RomFS's tables) then went on to the size the table claims.
// - A read longer than what is left of the section was counted at the length asked for, though
//   only what was left was written.
// Valid sections read as before: zero, uncompressed and compressed entries, and reads that cross
// from one entry into the next. The tables are written by hand; the decompressor is a stand-in
// that fills the block with its first compressed byte.

#include <cstring>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "core/file_sys/fssystem/fssystem_bucket_tree.h"
#include "core/file_sys/fssystem/fssystem_compressed_storage.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_vector.h"

namespace {

using FileSys::BucketTree;
using FileSys::CompressedStorage;
using FileSys::CompressionType;

// The sizes a compressed NCA section is opened with (CreateCompressedStorage).
constexpr s64 BlockSize = 0x10000;
constexpr size_t BlockSizeMax = 0x10000;
constexpr size_t ContinuousReadingSizeMax = 0xA0000;

Result FillWithFirstByte(void* dst, size_t dst_size, const void* src, size_t src_size) {
    std::memset(dst, src_size != 0 ? *static_cast<const u8*>(src) : 0, dst_size);
    return ResultSuccess;
}

FileSys::DecompressorFunction GetDecompressor(CompressionType type) {
    return type == CompressionType::Lz4 ? &FillWithFirstByte : nullptr;
}

// A section of `entries` over `data`, `end` bytes long once decompressed.
std::shared_ptr<CompressedStorage> MakeSection(const std::vector<CompressedStorage::Entry>& entries,
                                               std::vector<u8> data, s64 end) {
    const s32 count = static_cast<s32>(entries.size());
    std::vector<u8> node(CompressedStorage::QueryNodeStorageSize(count));
    std::vector<u8> table(CompressedStorage::QueryEntryStorageSize(count));
    const BucketTree::NodeHeader offset_node{0, 1, end};
    std::memcpy(node.data(), &offset_node, sizeof(offset_node));
    const s64 first_set = 0;
    std::memcpy(node.data() + sizeof(offset_node), &first_set, sizeof(first_set));
    const BucketTree::NodeHeader entry_node{0, count, end};
    std::memcpy(table.data(), &entry_node, sizeof(entry_node));
    std::memcpy(table.data() + sizeof(entry_node), entries.data(),
                entries.size() * sizeof(CompressedStorage::Entry));
    auto storage = std::make_shared<CompressedStorage>();
    const Result initialized = storage->Initialize(
        std::make_shared<FileSys::VectorVfsFile>(std::move(data)),
        std::make_shared<FileSys::VectorVfsFile>(std::move(node)),
        std::make_shared<FileSys::VectorVfsFile>(std::move(table)), count, BlockSizeMax,
        ContinuousReadingSizeMax, &GetDecompressor, 0x4000, 0x4000, 32);
    REQUIRE(initialized.IsSuccess());
    return storage;
}

// `size` bytes, each a function of its offset, so a misplaced copy shows.
std::vector<u8> Pattern(size_t size) {
    std::vector<u8> data(size);
    for (size_t i = 0; i < size; ++i) {
        data[i] = static_cast<u8>(i * 7 + 1);
    }
    return data;
}

} // Anonymous namespace

TEST_CASE("A compressed section does not count an uncompressed read past its data",
          "[core][file_sys][compressed_storage_read_count]") {
    // One uncompressed entry over 0x1000 bytes of data, in a section whose table says 1 MiB.
    constexpr size_t DataSize = 0x1000;
    const auto data = Pattern(DataSize);
    const auto section =
        MakeSection({{0, 0, CompressionType::None, static_cast<s32>(DataSize)}}, data, 0x100000);
    REQUIRE(section->GetSize() == 0x100000);

    std::vector<u8> out(0x10000, 0xEE);
    SECTION("a read inside the data is counted and written") {
        REQUIRE(section->Read(out.data(), 0x800, 0x400) == 0x800);
        CHECK(std::memcmp(out.data(), data.data() + 0x400, 0x800) == 0);
    }
    SECTION("a read that runs past the data is refused") {
        CHECK(section->Read(out.data(), out.size(), 0) == 0);
    }
    SECTION("a read wholly past the data is refused") {
        CHECK(section->Read(out.data(), 0x1000, 0x8000) == 0);
    }
}

TEST_CASE("A compressed section does not count a pooled read past its data",
          "[core][file_sys][compressed_storage_read_count]") {
    // An LZ4 block, then an uncompressed entry whose data follows the block's at 0x100 and whose
    // range runs past the 0x800 bytes of data. A read that starts in the block holds both entries
    // in one pooled read; one that starts in the uncompressed entry reads it directly.
    std::vector<u8> data = Pattern(0x800);
    data[0] = 0x31;
    const auto section = MakeSection(
        {{0, 0, CompressionType::Lz4, 0x100}, {BlockSize, 0x100, CompressionType::None, 0x10000}},
        data, BlockSize + 0x10000);
    std::vector<u8> out(BlockSize * 2, 0xEE);
    SECTION("the LZ4 block still reads") {
        REQUIRE(section->Read(out.data(), BlockSize, 0) == BlockSize);
        CHECK(out[0] == 0x31);
        CHECK(out[BlockSize - 1] == 0x31);
    }
    SECTION("the uncompressed entry's part inside the data still reads") {
        REQUIRE(section->Read(out.data(), 0x400, BlockSize) == 0x400);
        CHECK(std::memcmp(out.data(), data.data() + 0x100, 0x400) == 0);
    }
    SECTION("a pooled read of both entries inside the data still reads") {
        REQUIRE(section->Read(out.data(), BlockSize + 0x400, 0) == BlockSize + 0x400);
        CHECK(out[BlockSize - 1] == 0x31);
        CHECK(std::memcmp(out.data() + BlockSize, data.data() + 0x100, 0x400) == 0);
    }
    SECTION("a pooled read of both entries past the data is refused") {
        CHECK(section->Read(out.data(), out.size(), 0) == 0);
    }
}

TEST_CASE("A compressed section counts only what is left of it",
          "[core][file_sys][compressed_storage_read_count]") {
    constexpr size_t DataSize = 0x1000;
    const auto data = Pattern(DataSize);
    const auto section =
        MakeSection({{0, 0, CompressionType::None, static_cast<s32>(DataSize)}}, data, DataSize);
    std::vector<u8> out(0x2000, 0xEE);
    REQUIRE(section->Read(out.data(), out.size(), 0x800) == 0x800);
    CHECK(std::memcmp(out.data(), data.data() + 0x800, 0x800) == 0);
    CHECK(out[0x800] == 0xEE);
    CHECK(section->Read(out.data(), out.size(), DataSize) == 0);
    CHECK(section->Read(out.data(), out.size(), DataSize + 1) == 0);
}

TEST_CASE("A reader in steps stops where a compressed section's data stops",
          "[core][file_sys][compressed_storage_read_count]") {
    // ExtractRomFS reads a RomFS's tables this way: a claim the table makes past the data must
    // not be counted as read, nor allocated.
    constexpr size_t DataSize = 0x30000;
    constexpr s64 Claim = 64 << 20;
    const auto data = Pattern(DataSize);
    const auto section =
        MakeSection({{0, 0, CompressionType::None, static_cast<s32>(DataSize)}}, data, Claim);
    const auto read = FileSys::ReadDeliveredBytes(*section, Claim, 0);
    REQUIRE(read.size() <= DataSize);
    CHECK(std::memcmp(read.data(), data.data(), read.size()) == 0);
}

TEST_CASE("A compressed section reads valid entries as before",
          "[core][file_sys][compressed_storage_read_count]") {
    // Two LZ4 blocks, a zero block, then uncompressed data: block 0's compressed byte is 0x31 at
    // 0, block 1's is 0x32 at 0x100, the uncompressed data is at 0x200 of the data storage.
    constexpr s64 UncompressedSize = 0x4000;
    std::vector<u8> data = Pattern(0x200 + UncompressedSize);
    data[0x000] = 0x31;
    data[0x100] = 0x32;
    const auto section = MakeSection(
        {{0, 0x000, CompressionType::Lz4, 0x100},
         {BlockSize, 0x100, CompressionType::Lz4, 0x100},
         {BlockSize * 2, 0, CompressionType::Zeros, 0},
         {BlockSize * 3, 0x200, CompressionType::None, static_cast<s32>(UncompressedSize)}},
        data, BlockSize * 3 + UncompressedSize);
    const size_t total = static_cast<size_t>(BlockSize * 3 + UncompressedSize);
    REQUIRE(section->GetSize() == total);

    SECTION("the whole section") {
        std::vector<u8> out(total, 0xEE);
        REQUIRE(section->Read(out.data(), out.size(), 0) == out.size());
        CHECK(out[0] == 0x31);
        CHECK(out[BlockSize - 1] == 0x31);
        CHECK(out[BlockSize] == 0x32);
        CHECK(out[BlockSize * 2 - 1] == 0x32);
        CHECK(out[BlockSize * 2] == 0);
        CHECK(out[BlockSize * 3 - 1] == 0);
        CHECK(std::memcmp(out.data() + BlockSize * 3, data.data() + 0x200, UncompressedSize) == 0);
    }
    SECTION("a read across two compressed blocks, starting and ending inside them") {
        std::vector<u8> out(0x200, 0xEE);
        REQUIRE(section->Read(out.data(), out.size(), BlockSize - 0x100) == out.size());
        CHECK(out[0] == 0x31);
        CHECK(out[0xFF] == 0x31);
        CHECK(out[0x100] == 0x32);
        CHECK(out[0x1FF] == 0x32);
    }
    SECTION("a read from a compressed block into the zero block") {
        std::vector<u8> out(0x200, 0xEE);
        REQUIRE(section->Read(out.data(), out.size(), BlockSize * 2 - 0x100) == out.size());
        CHECK(out[0xFF] == 0x32);
        CHECK(out[0x100] == 0);
        CHECK(out[0x1FF] == 0);
    }
    SECTION("a read from the zero block into the uncompressed data") {
        std::vector<u8> out(0x200, 0xEE);
        REQUIRE(section->Read(out.data(), out.size(), BlockSize * 3 - 0x100) == out.size());
        CHECK(out[0xFF] == 0);
        CHECK(std::memcmp(out.data() + 0x100, data.data() + 0x200, 0x100) == 0);
    }
    SECTION("a read inside the uncompressed data") {
        std::vector<u8> out(0x1000, 0xEE);
        REQUIRE(section->Read(out.data(), out.size(), BlockSize * 3 + 0x800) == out.size());
        CHECK(std::memcmp(out.data(), data.data() + 0x200 + 0x800, out.size()) == 0);
    }
    SECTION("a read that ends at the section's end") {
        std::vector<u8> out(0x100, 0xEE);
        REQUIRE(section->Read(out.data(), out.size(), total - out.size()) == out.size());
        CHECK(std::memcmp(out.data(), data.data() + 0x200 + UncompressedSize - 0x100, 0x100) == 0);
    }
    SECTION("a zero block alone, with no data behind it") {
        std::vector<u8> out(BlockSize, 0xEE);
        REQUIRE(section->Read(out.data(), out.size(), BlockSize * 2) == out.size());
        CHECK(out[0] == 0);
        CHECK(out[BlockSize - 1] == 0);
    }
}
