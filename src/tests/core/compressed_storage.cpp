// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// A compressed section's entry table comes from the file, and CompressedStorage now refuses
// tables that made its reads go wrong, while reading valid tables as before:
// - An entry's physical size is a signed field: a negative one passed the block size check and
//   left the pending read's size negative, which the pooled buffer's allocation took as a size
//   past vector::max_size and threw std::length_error out of the read.
// - The core keeps an entry's virtual size in a u32: an entry longer than that gave the cache
//   manager a smaller block than its range, and the copy from the block read past it.
// The tables are written by hand; the decompressor is a stand-in that fills the block with its
// first compressed byte.

#include <cstring>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "core/file_sys/fssystem/fssystem_bucket_tree.h"
#include "core/file_sys/fssystem/fssystem_compressed_storage.h"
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

struct Section {
    std::shared_ptr<CompressedStorage> storage;
    Result initialized;
};

// A section of `entries` over `data`, `end` bytes long once decompressed.
Section MakeSection(const std::vector<CompressedStorage::Entry>& entries, std::vector<u8> data,
                    s64 end) {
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
    Section section{std::make_shared<CompressedStorage>(), ResultSuccess};
    section.initialized = section.storage->Initialize(
        std::make_shared<FileSys::VectorVfsFile>(std::move(data)),
        std::make_shared<FileSys::VectorVfsFile>(std::move(node)),
        std::make_shared<FileSys::VectorVfsFile>(std::move(table)), count, BlockSizeMax,
        ContinuousReadingSizeMax, &GetDecompressor, 0x4000, 0x4000, 32);
    return section;
}

// One LZ4 entry at virtual 0 whose compressed data is 0x100 bytes at 0 of a data storage starting
// with 0x5A, in a section `end` bytes long: the entry is that long too.
Section MakeOneBlockSection(s64 end) {
    return MakeSection({{0, 0, CompressionType::Lz4, 0x100}}, std::vector<u8>(0x1000, 0x5A), end);
}

// LZ4 blocks of BlockSize bytes each: block i's compressed data is `phys_sizes[i]` bytes at
// `phys_offsets[i]` of a data storage whose byte at each such offset is 0x10 + i.
Section MakeLz4Section(const std::vector<s64>& phys_offsets, const std::vector<s32>& phys_sizes) {
    std::vector<CompressedStorage::Entry> entries;
    std::vector<u8> data(0x1000);
    for (size_t i = 0; i < phys_offsets.size(); ++i) {
        entries.push_back({BlockSize * static_cast<s64>(i), phys_offsets[i], CompressionType::Lz4,
                           phys_sizes[i]});
        data[phys_offsets[i]] = static_cast<u8>(0x10 + i);
    }
    return MakeSection(entries, std::move(data), BlockSize * static_cast<s64>(entries.size()));
}

} // Anonymous namespace

TEST_CASE("A compressed section reads its blocks", "[core][file_sys][compressed_storage]") {
    const Section section = MakeLz4Section({0x000, 0x100, 0x200}, {0x100, 0x100, 0x100});
    REQUIRE(section.initialized.IsSuccess());
    std::vector<u8> out(BlockSize * 3, 0xEE);
    CHECK(section.storage->Read(out.data(), out.size(), 0) == out.size());
    CHECK(out[0] == 0x10);
    CHECK(out[BlockSize - 1] == 0x10);
    CHECK(out[BlockSize] == 0x11);
    CHECK(out[BlockSize * 3 - 1] == 0x12);
}

TEST_CASE("A compressed section reads a long uncompressed entry after a zero one in full",
          "[core][file_sys][compressed_storage]") {
    // The zero entry is read with nothing pending and becomes the previous entry; its physical
    // step differs from its virtual one, so the uncompressed entry after it is read through the
    // pooled buffer whole, longer than the continuous reading size. That read is valid.
    constexpr s64 ZeroSize = 0x10000;
    constexpr s64 DataSize = 0xB0000;
    static_assert(DataSize > static_cast<s64>(ContinuousReadingSizeMax));
    std::vector<u8> data(DataSize);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<u8>(i * 7 + 1);
    }
    const Section section =
        MakeSection({{0, 0, CompressionType::Zeros, 0},
                     {ZeroSize, 0, CompressionType::None, static_cast<s32>(DataSize)}},
                    data, ZeroSize + DataSize);
    REQUIRE(section.initialized.IsSuccess());
    std::vector<u8> out(ZeroSize + DataSize, 0xEE);
    CHECK(section.storage->Read(out.data(), out.size(), 0) == out.size());
    CHECK(out[0] == 0);
    CHECK(out[ZeroSize - 1] == 0);
    CHECK(std::memcmp(out.data() + ZeroSize, data.data(), data.size()) == 0);
}

TEST_CASE("A compressed section whose entry has a negative physical size is refused",
          "[core][file_sys][compressed_storage]") {
    // The second block's size makes the pending read's size negative: the read used to throw
    // std::length_error from the pooled buffer's allocation.
    const Section section = MakeLz4Section({0x000, 0x100, 0x200}, {0x100, -0x1000, 0x100});
    REQUIRE(section.initialized.IsSuccess());
    std::vector<u8> out(BlockSize * 3);
    size_t read = ~size_t{0};
    CHECK_NOTHROW(read = section.storage->Read(out.data(), out.size(), 0));
    CHECK(read == 0);
}

TEST_CASE("A compressed section's valid blocks still read after a refused one",
          "[core][file_sys][compressed_storage]") {
    // Only the read that reaches the bad entry is refused: the first block alone is still read.
    const Section section = MakeLz4Section({0x000, 0x100}, {0x100, -0x1000});
    REQUIRE(section.initialized.IsSuccess());
    std::vector<u8> out(BlockSize, 0xEE);
    CHECK(section.storage->Read(out.data(), out.size(), 0) == out.size());
    CHECK(out[0] == 0x10);
    std::vector<u8> second(BlockSize);
    size_t read = ~size_t{0};
    CHECK_NOTHROW(read = section.storage->Read(second.data(), second.size(), BlockSize));
    CHECK(read == 0);
}

TEST_CASE("A compressed block read in part is copied from the whole block",
          "[core][file_sys][compressed_storage]") {
    // A read inside one block (not at its start) goes through the cache manager's pooled buffer.
    const Section section = MakeOneBlockSection(0x800);
    REQUIRE(section.initialized.IsSuccess());
    std::vector<u8> out(0x100, 0xEE);
    CHECK(section.storage->Read(out.data(), out.size(), 0x10) == out.size());
    CHECK(out.front() == 0x5A);
    CHECK(out.back() == 0x5A);
}

TEST_CASE("A compressed block longer than the core's u32 size is refused, not over-read",
          "[core][file_sys][compressed_storage]") {
    // The entry is 4 GiB + 0x800 long: the core kept 0x800 of it and sized the block so, while
    // the range copied the 0x2000 bytes wanted from it, past the block.
    const Section section = MakeOneBlockSection((s64{1} << 32) + 0x800);
    REQUIRE(section.initialized.IsSuccess());
    std::vector<u8> out(0x2000, 0xEE);
    size_t read = ~size_t{0};
    CHECK_NOTHROW(read = section.storage->Read(out.data(), out.size(), 0x10));
    CHECK(read == 0);
}
