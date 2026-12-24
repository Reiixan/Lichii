// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <vector>
#include "shader_recompiler/frontend/ampere/instruction.h"

namespace Shader::Ampere {
struct RegisterPressure {
    Instruction instruction;
    std::vector<u64> prefix, suffix;
    bool valid = true;
};
inline u64 NativeRegisterCopy(u32 destination_bank, u32 destination, u32 source_bank, u32 source) {
    return 0x5c98000000070000ULL | (u64{10} << 44) | destination | (u64{destination_bank} << 8) |
           (u64{source_bank} << 10) | (u64{source} << 20);
}
// Preserve high guest registers in SSA while borrowing aligned low quartets
// for one native instruction. The expanded instruction owns its temporary bank.
inline RegisterPressure PrepareRegisterPressure(const Instruction& input, u32 reserved) {
    RegisterPressure result{input};
    if (reserved < 4 || reserved > 246 || (reserved & 3)) {
        result.valid = false;
        return result;
    }
    struct Operand {
        u32 bit, count;
    };
    std::vector<Operand> operands;
    const auto operand = [&](u32 bit, u32 count = 1) { operands.push_back({bit, count}); };
    const u32 opcode = input.Bits(0, 12);
    switch (opcode) {
    case 0xa02:
    case 0xc3e:
    case 0x802:
    case 0xb08:
    case 0xd08:
    case 0x908:
    case 0x919:
    case 0xa13:
    case 0xc13:
    case 0xd00:
    case 0xd06:
    case 0xd09:
    case 0xa45:
    case 0xc45:
        operand(16);
        break;
    case 0xa0c:
    case 0x804:
    case 0x80b:
    case 0x80c:
    case 0x434:
    case 0x634:
    case 0xa0b:
    case 0xc0b:
    case 0xc0c:
        operand(24);
        break;
    case 0x20c:
    case 0x20b:
    case 0x234:
        operand(24);
        operand(32);
        break;
    case 0x807:
    case 0xa07:
    case 0xc07:
    case 0x808:
    case 0x920:
    case 0xa08:
    case 0xc08:
    case 0x923:
    case 0x820:
    case 0xa20:
    case 0x421:
    case 0x832:
    case 0xa32:
    case 0x430:
    case 0x630:
    case 0x840:
    case 0x821:
    case 0xa21:
    case 0xe21:
    case 0x809:
    case 0xa09:
    case 0xc09:
    case 0x80a:
    case 0xa0a:
    case 0xc0a:
        operand(16);
        operand(24);
        break;
    case 0x207:
    case 0x208:
    case 0x220:
    case 0x221:
    case 0x209:
    case 0x232:
    case 0x240:
    case 0x20a:
    case 0x217:
        operand(16);
        operand(24);
        operand(32);
        break;
    case 0x805:
        operand(16, 2);
        break;
    case 0xc17:
    case 0x817:
    case 0xa17:
        operand(16);
        operand(24);
        break;
    case 0xa24:
    case 0xc24: // IMAD with a uniform multiplier: Rd, Ra and the addend Rc are registers
    case 0xa23:
    case 0x623:
    case 0x423:
        operand(16);
        operand(24);
        operand(64);
        break;
    case 0x621:
        operand(16);
        operand(24);
        break;
    case 0x321:
        operand(16, input.Bits(74, 2) + 1);
        operand(24);
        operand(32);
        break;
    case 0x322:
        operand(24);
        operand(32, input.Bits(74, 2) + 1);
        break;
    case 0x927:
        operand(24);
        operand(32);
        break;
    case 0x9a8: // ATOMG: result in Rd, data operand at bit 32.
        operand(16);
        operand(32);
        break;
    case 0x38d: // ATOMS.CAS: result in Rd, address in Ra, compare in Rb, new value in Rc.
        operand(16);
        operand(24);
        operand(32);
        operand(64);
        break;
    case 0xf60: { // TEX with a uniform handle. Shadow the complete packed register tuples.
        constexpr std::array<u32, 8> coordinates{1, 2, 3, 3, 2, 3, 0, 4};
        const u32 coords = coordinates[input.Bits(61, 3)];
        const u32 lod = input.Bits(87, 3);
        const bool has_lod = lod == 2 || lod == 3 || lod == 6 || lod == 7;
        const u32 count = coords + has_lod + input.Bits(76, 1) + input.Bits(78, 1);
        const u32 in_a = count <= 4 ? (count + 1) / 2 : coords;
        const u32 channels = static_cast<u32>(std::popcount(input.Bits(72, 4)));
        const bool half = input.Bits(79, 1) != 0;
        const u32 width = half ? 1 : 2;
        const u32 results = half ? (channels + 1) / 2 : channels;
        const bool split = input.Bits(64, 8) != 255;
        if (channels == 0 || coords == 0) {
            result.valid = false;
            return result;
        }
        operand(16, split ? (std::min)(results, width) : results);
        operand(24, in_a);
        if (count > in_a) operand(32, count - in_a);
        if (split && results > width) operand(64, results - width);
        break;
    }
    case 0x36d: // TXD.B prefixes the coordinates with a GPR handle.
    case 0xb6c:
    case 0xf6c: // TXD: results in Rd/Rd+1 and the second pair, coordinates in Ra (Ra+2 is the layer
                // of ARRAY_2D), gradients in Rb..Rb+3.
        operand(16, 2);
        operand(24, (input.Bits(61, 3) == 5 ? 3 : 2) + (opcode == 0x36d));
        operand(32, 4);
        operand(64, 2);
        break;
    case 0x224:
    case 0x223:
        operand(16);
        operand(24);
        operand(32);
        operand(64);
        break;
    case 0x81a:
        operand(16);
        operand(24);
        break;
    case 0x308:
    case 0x202:
    case 0x243:
    case 0x245:
    case 0x305:
    case 0x306:
    case 0x307:
    case 0x213:
    case 0x300:
    case 0x301:
    case 0x304:
    case 0x309:
        operand(16);
        operand(32);
        break;
    case 0x23e:
        operand(16);
        operand(input.Bits(78, 1) ? 64 : 24);
        operand(32);
        break;
    case 0xa3e:
        operand(16);
        operand(input.Bits(78, 1) ? 64 : 24);
        break;
    case 0xb05:
    case 0xd05:
        operand(16);
        break;
    case 0x59f:
        operand(24, input.Bits(61, 3) == 1 ? 1 : input.Bits(61, 3) >= 4 ? 3 : 2);
        operand(32);
        break;
    case 0x98e:
        operand(24, input.Bits(72, 1) ? 2 : 1);
        operand(32, input.Bits(73, 3) == 2 || input.Bits(73, 3) == 5 ? 2 : 1);
        break;
    case 0x310:
        operand(16, input.Bits(75, 2) == 3 ? 2 : 1);
        operand(32, input.Bits(84, 2) == 3 ? 2 : 1);
        break;
    case 0xa28:
    case 0x629:
        operand(16, 2);
        operand(24, 2);
        break;
    case 0x228:
        operand(16, 2);
        operand(24, 2);
        operand(32, 2);
        break;
    case 0x22b:
        operand(16, 2);
        operand(24, 2);
        operand(32, 2);
        operand(64, 2);
        break;
    case 0xa2b:
    case 0x62b:
    case 0x229:
        operand(16, 2);
        operand(24, 2);
        operand(64, 2);
        break;
    case 0x21a:
        operand(16);
        operand(24);
        operand(32);
        break;
    case 0x433:
    case 0x633:
        operand(16);
        operand(24);
        break;
    case 0x233:
        operand(16);
        operand(24);
        operand(32);
        break;
    case 0x810:
    case 0xa10:
    case 0xc10:
    case 0x812:
    case 0xa12: // LOP3.LUT, constant buffer and uniform B: no register in B's field
    case 0xc12:
    case 0x824:
    case 0x823:
    case 0x831:
    case 0x424:
    case 0x624:
    case 0x431:
    case 0x631:
    case 0xa31:
    case 0xc23:
    case 0xe23:
    case 0x822:
    case 0x816:
        operand(16);
        operand(24);
        operand(64);
        break;
    case 0x230:
    case 0x231:
    case 0x226:
        operand(16);
        operand(24);
        operand(32);
        operand(64);
        break;
    case 0x419:
    case 0x819:
    case 0xc19: // SHF with a uniform shift amount: Rd and the low and high words are registers
        operand(16);
        operand(24);
        operand(64);
        break;
    case 0x210:
    case 0x211:
    case 0x212:
    case 0x219: // SHF, register form: Rd, low word, shift amount, high word
        operand(16);
        operand(24);
        operand(32);
        operand(64);
        break;
    case 0xa11:
    case 0x811:
    case 0xc11:
        operand(16);
        operand(24);
        operand(64);
        break;
    case 0x225:
    case 0x227:
    case 0x625:
    case 0x825:
        operand(16, opcode == 0x227 ? 1 : 2);
        operand(24);
        if (opcode == 0x225 || opcode == 0x227) {
            operand(32);
            operand(64, 2);
        }
        if (opcode == 0x625)
            operand(64);
        if (opcode == 0x825)
            operand(64, 2);
        break;
    case 0x83b:
        operand(16, 1U << input.Bits(72, 2));
        operand(24);
        break;
    case 0x23c:
        operand(16, 2);
        operand(24, input.Bits(75, 1) ? 4 : 2);
        operand(32, input.Bits(75, 1) ? 2 : 1);
        operand(64, 2);
        break;
    case 0x388:
    case 0x984:
    case 0x988: {
        const u32 width = input.Bits(73, 3), count = width == 6 ? 4 : width == 5 ? 2 : 1;
        operand(opcode == 0x984 ? 16 : 32, count);
        operand(24);
        break;
    }
    case 0x387:
    case 0x983:
    case 0x987: {
        const u32 width = input.Bits(73, 3), count = width == 6 ? 4 : width == 5 ? 2 : 1;
        operand(opcode == 0x983 ? 16 : 32, count);
        operand(24);
        break;
    }
    case 0x381:
    case 0x386:
    case 0x981:
    case 0x986: {
        const u32 width = input.Bits(73, 3), count = width == 6 ? 4 : width == 5 ? 2 : 1;
        operand(opcode == 0x386 || opcode == 0x986 ? 32 : 16, count);
        operand(24, opcode == 0x381 || opcode == 0x386 || input.Bits(90, 1) ? 2 : 1);
        break;
    }
    default:
        result.valid = false;
        return result;
    }
    std::array<bool, 256> used{};
    std::array<bool, 64> groups{};
    for (const auto [bit, count] : operands) {
        const u32 reg = input.Bits(bit, 8);
        if (reg == 255)
            continue;
        if (reg + count > 255 ||
            (reg < reserved && reg + count > reserved) ||
            (reg >= reserved && reg / 4 != (reg + count - 1) / 4)) {
            result.valid = false;
            return result;
        }
        for (u32 component = 0; component < count; ++component) {
            used[reg + component] = true;
            if (reg + component >= reserved)
                groups[(reg + component) / 4] = true;
        }
    }
    std::array<u32, 64> mapped{};
    for (u32 group = 0; group < groups.size(); ++group) {
        if (!groups[group])
            continue;
        u32 borrow = reserved;
        while (borrow >= 4) {
            borrow -= 4;
            if (!used[borrow] && !used[borrow + 1] && !used[borrow + 2] && !used[borrow + 3])
                break;
        }
        if (used[borrow] || used[borrow + 1] || used[borrow + 2] || used[borrow + 3]) {
            result.valid = false;
            return result;
        }
        mapped[group] = borrow;
        for (u32 component = 0; component < 4; ++component) {
            const u32 low = borrow + component, high = group * 4 + component;
            used[low] = true;
            result.prefix.push_back(NativeRegisterCopy(2, low, 0, low));
            result.prefix.push_back(NativeRegisterCopy(0, low, 1, high));
            result.suffix.push_back(NativeRegisterCopy(1, high, 0, low));
            result.suffix.push_back(NativeRegisterCopy(0, low, 2, low));
        }
    }
    for (const auto [bit, count] : operands) {
        const u32 reg = input.Bits(bit, 8);
        if (reg == 255 || !groups[reg / 4])
            continue;
        const u32 replacement = mapped[reg / 4] + reg % 4;
        const u32 word = bit / 32, shift = bit % 32;
        result.instruction.words[word] =
            (result.instruction.words[word] & ~(255U << shift)) | (replacement << shift);
    }
    return result;
}
} // namespace Shader::Ampere
