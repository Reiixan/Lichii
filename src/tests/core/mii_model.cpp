// SPDX-FileCopyrightText: Copyright 2026 the ScarletNX contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <zlib.h>

#include "common/swap.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/system_archive/mii_model.h"
#include "core/file_sys/system_archive/system_archive.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_vector.h"

namespace {

u32 Read32(std::span<const u8> bytes, std::size_t offset) {
    REQUIRE(offset + sizeof(u32_le) <= bytes.size());
    u32_le value;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

std::vector<u8> InflatePart(std::span<const u8> file, std::size_t entry) {
    const auto offset = Read32(file, entry);
    const auto size = Read32(file, entry + 4);
    const auto compressed_size = Read32(file, entry + 8);
    REQUIRE(size > 0);
    REQUIRE(size <= 0x10000);
    REQUIRE(offset <= file.size());
    REQUIRE(compressed_size <= file.size() - offset);
    std::vector<u8> output(size);
    uLongf written = output.size();
    REQUIRE(uncompress(output.data(), &written, file.data() + offset, compressed_size) == Z_OK);
    REQUIRE(written == size);
    return output;
}

void CheckHeader(std::span<const u8> file, const char* magic, std::size_t kinds) {
    REQUIRE(file.size() >= 0xc + kinds * 8);
    REQUIRE(std::memcmp(file.data(), magic, 4) == 0);
    REQUIRE(Read32(file, 4) == 1);
    for (std::size_t kind = 0; kind < kinds; ++kind) {
        REQUIRE(Read32(file, 0xc + kind * 4) > 0);
        const auto alignment = Read32(file, 0xc + (kinds + kind) * 4);
        REQUIRE(alignment > 0);
        REQUIRE((alignment & (alignment - 1)) == 0);
    }
}

} // Anonymous namespace

TEST_CASE("MiiModel fallback provides every texture part without firmware", "[core][mii_model]") {
    const auto archive = FileSys::SystemArchive::MiiModel();
    REQUIRE(archive->GetFiles().size() == 12);
    // SDK part-kind ordering; eyes (1), eyebrows (2), and mouths (8) carry 64x64 RGBA8 stand-ins.
    constexpr std::array<u16, 11> counts{132, 62, 24, 2, 12, 12, 20, 2, 37, 6, 18};
    for (const char* name : {"NXTextureLowLinear.dat", "NXTextureLowSRGB.dat",
                             "NXTextureMidLinear.dat", "NXTextureMidSRGB.dat",
                             "OunceTextureLowLinear.dat", "OunceTextureLowSRGB.dat",
                             "OunceTextureMidLinear.dat", "OunceTextureMidSRGB.dat",
                             "OunceTextureHighLinear.dat", "OunceTextureHighSRGB.dat"}) {
        INFO(name);
        const auto file = archive->GetFile(name);
        REQUIRE(file != nullptr);
        const auto data = file->ReadAllBytes();
        CheckHeader(data, "NFTR", counts.size());
        REQUIRE(data.size() < 0x18000);
        std::size_t entry = 0x64;
        for (std::size_t kind = 0; kind < counts.size(); ++kind) {
            const bool has_face_part = kind == 1 || kind == 2 || kind == 8;
            for (u16 part = 0; part < counts[kind]; ++part, entry += 0x1c) {
                CAPTURE(kind, part);
                REQUIRE(Read32(data, entry) >= 0x64 + 327 * 0x1c);
                const auto pixels = InflatePart(data, entry);
                REQUIRE(Read32(data, entry + 4) <= Read32(data, 0xc + kind * 4));
                REQUIRE(Read32(data, entry + 0x10) == 0x200);
                REQUIRE(data.at(entry + 0x19) == 1);
                REQUIRE(data.at(entry + 0x1a) == 0);
                if (has_face_part) {
                    REQUIRE(Read32(data, entry + 0x14) == 0x00400040);
                    REQUIRE(data.at(entry + 0x18) == 2);
                    REQUIRE(pixels.size() == 64 * 64 * 4);
                    REQUIRE(std::ranges::any_of(pixels, [](u8 byte) { return byte != 0; }));
                } else {
                    REQUIRE(Read32(data, entry + 0x14) == 0x00080008);
                    REQUIRE(data.at(entry + 0x18) == 2);
                    REQUIRE(std::ranges::all_of(pixels, [](u8 byte) { return byte == 0; }));
                }
            }
        }
    }
}

TEST_CASE("MiiModel fallback shapes have stand-in head and valid fallback geometry",
          "[core][mii_model]") {
    const auto archive = FileSys::SystemArchive::MiiModel();
    for (const char* name : {"ShapeMid.dat", "ShapeHigh.dat"}) {
        INFO(name);
        const auto file = archive->GetFile(name);
        REQUIRE(file != nullptr);
        const auto data = file->ReadAllBytes();
        CheckHeader(data, "NFSR", 12);
        REQUIRE(data.size() < 0x30000);
        for (std::size_t part = 0; part < 857; ++part) {
            CAPTURE(part);
            const auto entry = 0x6c + part * 0x58;
            REQUIRE(Read32(data, entry) >= 0x6c + 857 * 0x58 + 132 * 0x48 + 12 * 0x24);
            const auto mesh = InflatePart(data, entry);
            const auto vertex_offset = Read32(data, entry + 16);
            const auto vertex_bytes = Read32(data, entry + 36);
            const auto index_offset = Read32(data, entry + 56);
            const auto index_bytes = Read32(data, entry + 60);
            REQUIRE(vertex_offset + vertex_bytes <= mesh.size());
            REQUIRE(index_offset + index_bytes <= mesh.size());
            const bool is_head_or_mask = part >= 4 && part <= 27;
            if (is_head_or_mask) {
                REQUIRE(vertex_bytes == 21 * 15 * 8);
                REQUIRE(Read32(data, entry + 40) == 21 * 15 * 4);
                REQUIRE(Read32(data, entry + 44) == 21 * 15 * 4);
                REQUIRE(index_bytes == 20 * 14 * 6 * 2);
                REQUIRE(std::ranges::any_of(mesh, [](u8 byte) { return byte != 0; }));
            } else {
                REQUIRE(vertex_bytes == 8);
                REQUIRE(index_bytes == 6);
                REQUIRE(std::ranges::all_of(mesh, [](u8 byte) { return byte == 0; }));
            }
        }
    }
}

TEST_CASE("Switch 2 MiiModel IDs synthesize and adapt Switch 1 firmware archives",
          "[core][mii_model]") {
    using namespace FileSys::SystemArchive;
    CHECK(IsSwitch2MiiModelId(Switch2MiiModelId));
    CHECK(IsSwitch2MiiModelId(Switch2MiiResourceId));
    CHECK_FALSE(IsSwitch2MiiModelId(Switch1MiiModelId));

    for (const u64 id : {Switch2MiiModelId, Switch2MiiResourceId}) {
        const auto romfs = SynthesizeSystemArchive(id);
        REQUIRE(romfs != nullptr);
        const auto extracted = FileSys::ExtractRomFS(romfs);
        REQUIRE(extracted != nullptr);
        CHECK(extracted->GetFile("OunceTextureMidSRGB.dat") != nullptr);
        CHECK(extracted->GetFile("OunceTextureHighSRGB.dat") != nullptr);
        CHECK(extracted->GetFile("ShapeMid.dat") != nullptr);
        CHECK(extracted->GetFile("ShapeHigh.dat") != nullptr);
    }

    auto sw1 = std::make_shared<FileSys::VectorVfsDirectory>(
        std::vector<FileSys::VirtualFile>{
            std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{1, 2},
                                                     "NXTextureLowLinear.dat"),
            std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{3, 4},
                                                     "NXTextureLowSRGB.dat"),
            std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{5, 6},
                                                     "NXTextureMidLinear.dat"),
            std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{7, 8},
                                                     "NXTextureMidSRGB.dat"),
            std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{9, 10}, "ShapeMid.dat"),
        },
        std::vector<FileSys::VirtualDir>{}, "data");
    const auto adapted = AdaptSwitch1MiiModelForSwitch2(sw1);
    REQUIRE(adapted != nullptr);
    CHECK(adapted->GetFile("NXTextureMidSRGB.dat")->ReadAllBytes() == std::vector<u8>{7, 8});
    CHECK(adapted->GetFile("OunceTextureLowLinear.dat")->ReadAllBytes() == std::vector<u8>{1, 2});
    CHECK(adapted->GetFile("OunceTextureLowSRGB.dat")->ReadAllBytes() == std::vector<u8>{3, 4});
    CHECK(adapted->GetFile("OunceTextureMidLinear.dat")->ReadAllBytes() == std::vector<u8>{5, 6});
    CHECK(adapted->GetFile("OunceTextureMidSRGB.dat")->ReadAllBytes() == std::vector<u8>{7, 8});
    CHECK(adapted->GetFile("OunceTextureHighLinear.dat")->ReadAllBytes() == std::vector<u8>{5, 6});
    CHECK(adapted->GetFile("OunceTextureHighSRGB.dat")->ReadAllBytes() == std::vector<u8>{7, 8});
    CHECK(adapted->GetFile("ShapeMid.dat")->ReadAllBytes() == std::vector<u8>{9, 10});
}
