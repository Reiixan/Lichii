// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Native stores of zeros wider than one register (data RZ, 64 or 128 bits). A global store
// zeroes scratch registers to store from; with an address built from a uniform and a register,
// the address went into the same scratch registers, so the store wrote the address instead of
// zeros. A shared store passed RZ through, and Maxwell's STS takes wider data only from an
// even register, so the whole program was refused at translation. The
// instructions are written by hand from their encodings.

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"

namespace {

using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0}};

// STG.E.64/.128 [R2.64+UR4], data: opcode 0x986, guard PT, address R2 (bits 24-31), data (bits
// 32-39), UR4 (bits 64-69), extended (bit 72), size 5 or 6 (bits 73-75), 64-bit register (bit 90).
constexpr Instruction GlobalStore(u32 data, u32 size) {
    return Instruction{{0x02007986, data, 0x0c10a104 | (size << 9), 0}};
}
// STS.64/.128 [R2+0x10], data (0x388), and STS.64 [UR9+0x130], data (0x988, uniform base in bits
// 64-71 with bit 91).
constexpr Instruction SharedStore(u32 data, u32 width) {
    return Instruction{{0x02007388, 0x1000 | data, width << 9, 0}};
}
constexpr Instruction SharedStoreUniform(u32 data, u32 width) {
    return Instruction{{0xff007988, 0x13000 | data, 0x08000009 | (width << 9), 0}};
}

u32 Opcode(u64 insn) {
    return static_cast<u32>(insn >> 52);
}
u32 Rd(u64 insn) {
    return static_cast<u32>(insn & 0xff);
}
u32 Ra(u64 insn) {
    return static_cast<u32>((insn >> 8) & 0xff);
}
u32 Rb(u64 insn) {
    return static_cast<u32>((insn >> 20) & 0xff);
}
bool IsMovImmediate(u64 insn) {
    return (insn >> 52) == 0x010;
}
bool IsIadd(u64 insn) {
    return (insn >> 52) == 0x5c1;
}

// A lowered program and its (last) store of the given Maxwell opcode.
struct Lowered {
    std::vector<u64> code;
    u64 store{};
    size_t store_index{};
};

Lowered Lower(const Instruction& instruction, u32 store_opcode) {
    const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
    INFO(std::string{lowered.error});
    REQUIRE(lowered);
    Lowered result{lowered.instructions, 0, 0};
    for (size_t i = 0; i < result.code.size(); ++i) {
        if (Opcode(result.code[i]) == store_opcode) {
            result.store = result.code[i];
            result.store_index = i;
        }
    }
    REQUIRE(result.store != 0);
    return result;
}

// Whether the `count` registers from `first` hold zero at the store: each is set by a MOV of 0
// and nothing after that MOV and before the store writes it.
bool ZeroAtStore(const Lowered& lowered, u32 first, u32 count) {
    for (u32 reg = first; reg < first + count; ++reg) {
        std::optional<size_t> zeroed;
        for (size_t i = 0; i < lowered.store_index; ++i) {
            const u64 insn = lowered.code[i];
            if (Rd(insn) != reg) {
                continue;
            }
            zeroed = IsMovImmediate(insn) && ((insn >> 20) & 0xffffffff) == 0
                         ? std::optional<size_t>{i}
                         : std::nullopt;
        }
        if (!zeroed) {
            return false;
        }
    }
    return true;
}

class LoweredEnvironment final : public Shader::Environment {
public:
    explicit LoweredEnvironment(const std::vector<u64>& instructions) {
        stage = Shader::Stage::Compute;
        start_address = 0;
        // A scheduling word wherever the decoder expects one.
        constexpr u64 Sched = 0x001F8000FC0007E0ULL;
        u32 address = 0;
        size_t next = 0;
        while (next < instructions.size()) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
            address += sizeof(u64);
        }
    }

    u64 ReadInstruction(u32 address) override {
        const size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0x1000;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
};

// The refusal translating the lowered program throws, or empty.
std::string TranslationRefusal(const std::vector<u64>& code) {
    LoweredEnvironment env{code};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    try {
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
        (void)Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                Shader::HostTranslateInfo{});
    } catch (const Shader::Exception& exception) {
        return exception.what();
    }
    return {};
}

} // Anonymous namespace

TEST_CASE("Ampere wide global stores of zeros keep their zeros past a uniform address",
          "[video_core][ampere]") {
    for (const u32 size : {5U, 6U}) {
        INFO("size " << size);
        const Lowered lowered = Lower(GlobalStore(255, size), 0xeed);
        const u32 data = Rd(lowered.store);
        const u32 words = size == 6 ? 4U : 2U;
        CHECK(data != 255);
        CHECK(data % words == 0);
        // The address the store reads is built away from the zeroed registers, and is still
        // UR4 (R220-R221) plus R2-R3: the two adds write the store's address pair from them.
        const u32 address = Ra(lowered.store);
        CHECK((address + 1 < data || address >= data + words));
        std::vector<u64> adds;
        for (size_t i = 0; i < lowered.store_index; ++i) {
            if (IsIadd(lowered.code[i])) {
                adds.push_back(lowered.code[i]);
            }
        }
        REQUIRE(adds.size() == 2);
        CHECK((Rd(adds[0]) == address && Ra(adds[0]) == 220 && Rb(adds[0]) == 2));
        CHECK((Rd(adds[1]) == address + 1 && Ra(adds[1]) == 221 && Rb(adds[1]) == 3));
        CHECK(ZeroAtStore(lowered, data, words));
        CHECK(TranslationRefusal(lowered.code).empty());
    }
}

TEST_CASE("Ampere wide global stores of a register are unchanged", "[video_core][ampere]") {
    // STG.E.64 [R2.64+UR4], R4: the address still goes to R250-R251, the data stays R4.
    const Lowered lowered = Lower(GlobalStore(4, 5), 0xeed);
    CHECK(Rd(lowered.store) == 4);
    CHECK(Ra(lowered.store) == 250);
}

TEST_CASE("Ampere wide shared stores of zeros translate", "[video_core][ampere]") {
    for (const u32 width : {5U, 6U}) {
        INFO("width " << width);
        const u32 words = width == 6 ? 4U : 2U;
        for (const bool uniform : {false, true}) {
            const Instruction store =
                uniform ? SharedStoreUniform(255, width) : SharedStore(255, width);
            const Lowered lowered = Lower(store, 0xef5);
            const u32 data = Rd(lowered.store);
            CHECK(data != 255);
            CHECK(data % 2 == 0);
            const u32 address = Ra(lowered.store);
            CHECK((address < data || address >= data + words));
            // The address is unchanged: R2 itself, or UR9 (R225) added to RZ into the scratch.
            if (uniform) {
                const u64 add = lowered.code[lowered.store_index - 1];
                REQUIRE(IsIadd(add));
                CHECK((Rd(add) == address && Ra(add) == 255 && Rb(add) == 225));
            } else {
                CHECK(address == 2);
            }
            CHECK(ZeroAtStore(lowered, data, words));
            // Before, STS.64/.128 RZ was refused: "Unaligned source register".
            CHECK(TranslationRefusal(lowered.code).empty());
        }
    }
}

TEST_CASE("Ampere wide shared stores of a register are unchanged", "[video_core][ampere]") {
    // STS.64 [R2+0x10], R4: no scratch, the store reads R4 and R2 as before.
    const Lowered lowered = Lower(SharedStore(4, 5), 0xef5);
    CHECK(lowered.code.size() == 2);
    CHECK(Rd(lowered.store) == 4);
    CHECK(Ra(lowered.store) == 2);
}
